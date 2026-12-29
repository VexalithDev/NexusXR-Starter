#version 450
layout(location = 0) in vec2 inUV;
layout(location = 0) out vec4 outColor;

layout(push_constant) uniform PushConstants {
    mat4 invViewProj;
    vec4 eyePos;       // xyz = eye position, w = time
    vec4 baseChunkMin; // xyz = min corner of active 7x7x7 chunk neighborhood, w = voxelSize (0.024)
    int chunkDim;      // 64
    int handJointCount;
} pc;

// 7x7x7 active neighborhood of 64^3 chunks (10.75m x 10.75m x 10.75m around you!)
layout(std430, binding = 0) readonly buffer WorldBuffer {
    vec4 handJoints[64];
    int chunkSlotMap[343]; // 7 * 7 * 7 = 343 neighborhood slots (-1 = empty air)
    float chunkPool[];     // Up to 64 active non-empty 64^3 chunks
};

float sampleInfiniteChunks(vec3 p) {
    float chunkWorldSize = float(pc.chunkDim) * pc.baseChunkMin.w;
    vec3 rel = (p - pc.baseChunkMin.xyz) / chunkWorldSize;
    ivec3 cIdx = ivec3(floor(rel));

    if (any(lessThan(cIdx, ivec3(0))) || any(greaterThanEqual(cIdx, ivec3(7)))) {
        return 0.5;
    }

    int slot = cIdx.z * 49 + cIdx.y * 7 + cIdx.x;
    int poolIdx = chunkSlotMap[slot];
    if (poolIdx < 0) {
        return 0.18;
    }

    vec3 localPos = fract(rel) * float(pc.chunkDim);
    vec3 f = clamp(localPos, vec3(0.0), vec3(float(pc.chunkDim) - 1.001));
    ivec3 i0 = ivec3(f);
    ivec3 i1 = min(i0 + ivec3(1), ivec3(pc.chunkDim - 1));
    vec3 t = fract(f);

    int strideY = pc.chunkDim;
    int strideZ = pc.chunkDim * pc.chunkDim;
    int baseOffset = poolIdx * (strideZ * pc.chunkDim);

    float c000 = chunkPool[baseOffset + i0.z * strideZ + i0.y * strideY + i0.x];
    float c100 = chunkPool[baseOffset + i0.z * strideZ + i0.y * strideY + i1.x];
    float c010 = chunkPool[baseOffset + i0.z * strideZ + i1.y * strideY + i0.x];
    float c110 = chunkPool[baseOffset + i0.z * strideZ + i1.y * strideY + i1.x];
    float c001 = chunkPool[baseOffset + i1.z * strideZ + i0.y * strideY + i0.x];
    float c101 = chunkPool[baseOffset + i1.z * strideZ + i0.y * strideY + i1.x];
    float c011 = chunkPool[baseOffset + i1.z * strideZ + i1.y * strideY + i0.x];
    float c111 = chunkPool[baseOffset + i1.z * strideZ + i1.y * strideY + i1.x];

    float c00 = mix(c000, c100, t.x);
    float c10 = mix(c010, c110, t.x);
    float c01 = mix(c001, c101, t.x);
    float c11 = mix(c011, c111, t.x);
    return mix(mix(c00, c10, t.y), mix(c01, c11, t.y), t.z);
}

float mapWorld(vec3 p, out int matID) {
    // Only test ground plane if ray is below y = 50m so high flight never drags
    float d = p.y;
    matID = 1;

    float dHands = 1e5;
    for (int j = 0; j < pc.handJointCount; ++j) {
        vec4 joint = handJoints[j];
        if (joint.w > 0.0) {
            dHands = min(dHands, length(p - joint.xyz) - joint.w);
        }
    }
    if (dHands < d) { d = dHands; matID = 3; }

    float dVol = sampleInfiniteChunks(p);
    if (dVol < d) { d = dVol; matID = 5; }

    return d;
}

vec3 calcNormal(vec3 p) {
    int dummy;
    vec2 e = vec2(0.003, 0.0);
    return normalize(vec3(
        mapWorld(p + e.xyy, dummy) - mapWorld(p - e.xyy, dummy),
        mapWorld(p + e.yxy, dummy) - mapWorld(p - e.yxy, dummy),
        mapWorld(p + e.yyx, dummy) - mapWorld(p - e.yyx, dummy)
    ));
}

void main() {
    vec4 ndcNear = vec4(inUV * 2.0 - 1.0, 0.0, 1.0);
    vec4 ndcFar  = vec4(inUV * 2.0 - 1.0, 1.0, 1.0);
    vec4 worldNear = pc.invViewProj * ndcNear; worldNear /= worldNear.w;
    vec4 worldFar  = pc.invViewProj * ndcFar;  worldFar  /= worldFar.w;

    vec3 ro = pc.eyePos.xyz;
    vec3 rd = normalize(worldFar.xyz - worldNear.xyz);

    // Crisp deep-space gradient (zero gray fog)
    vec3 skyCol = mix(vec3(0.005, 0.01, 0.025), vec3(0.015, 0.035, 0.08), clamp(rd.y * 0.5 + 0.5, 0.0, 1.0));
    vec3 col = skyCol;

    float t = 0.0;
    int matID = 0;
    bool hit = false;

    for (int i = 0; i < 120; ++i) {
        vec3 p = ro + rd * t;
        float d = mapWorld(p, matID);
        if (d < 0.0012) { hit = true; break; }
        t += max(d * 0.9, 0.0012);
        if (t > 60.0) break;
    }

    if (hit) {
        vec3 p = ro + rd * t;
        vec3 n = calcNormal(p);
        vec3 lightDir = normalize(vec3(0.4, 0.8, 0.3));
        float diff = max(dot(n, lightDir), 0.25);

        if (matID == 1) {
            vec2 grid = abs(fract(p.xz * 2.0 - 0.5) - 0.5) / fwidth(p.xz * 2.0);
            float line = min(grid.x, grid.y);
            float gridMask = 1.0 - min(line, 1.0);
            float fade = exp(-t * 0.06);
            vec3 floorCol = mix(vec3(0.008, 0.015, 0.03), vec3(0.0, 0.85, 1.0), gridMask * 0.65);
            col = mix(skyCol, floorCol, fade);
        } else if (matID == 3) {
            col = vec3(0.1, 1.0, 0.85) * diff + vec3(0.0, 0.25, 0.2);
        } else if (matID == 5) {
            col = vec3(0.95, 0.65, 0.25) * diff + vec3(0.18, 0.10, 0.03);
        }
    }

    outColor = vec4(pow(col, vec3(1.0 / 2.2)), 1.0);
}
