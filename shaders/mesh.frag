#version 450
layout(location = 0) in vec3 inWorldPos;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec3 inColor;

layout(location = 0) out vec4 outColor;

layout(push_constant) uniform PushConstants {
    mat4 viewProj;
    vec4 eyePos;      // xyz = eye, w = skyBrightness
    vec4 pointLight;  // xyz = light pos, w = time
} pc;

float hash21(vec2 p) {
    p = fract(p * vec2(123.34, 456.21));
    p += dot(p, p + 45.32);
    return fract(p.x * p.y);
}

float noise2D(vec2 p) {
    vec2 i = floor(p);
    vec2 f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    return mix(
        mix(hash21(i), hash21(i + vec2(1.0, 0.0)), f.x),
        mix(hash21(i + vec2(0.0, 1.0)), hash21(i + vec2(1.0, 1.0)), f.x),
        f.y
    );
}

void main() {
    vec3 viewVec = inWorldPos - pc.eyePos.xyz;
    float dist = length(viewVec);
    vec3 viewDir = -normalize(viewVec);

    float sunAmt = mix(0.18, 1.0, pc.eyePos.w);
    vec3 zenithCol  = mix(vec3(0.01, 0.02, 0.06), vec3(0.14, 0.36, 0.72), pc.eyePos.w);
    vec3 horizonCol = mix(vec3(0.04, 0.07, 0.14), vec3(0.55, 0.74, 0.92), pc.eyePos.w);
    vec3 skyCol     = mix(horizonCol, zenithCol, clamp(abs(viewDir.y) * 1.4, 0.0, 1.0));

    vec3 sunDir = normalize(vec3(0.45, 0.75, 0.35));
    float sunGlow = pow(max(dot(-viewDir, sunDir), 0.0), 32.0) * sunAmt;
    skyCol += vec3(1.0, 0.85, 0.6) * sunGlow * 0.45;

    // 3D Terrain & Sky Island Natural Material Shader (triggered by terrain marker green/cyan tint)
    if (inColor.r < 0.02 && inColor.g > 0.78 && inColor.g < 0.88 && inColor.b > 0.35 && inColor.b < 0.45) {
        vec3 n = normalize(inNormal);
        float detail = noise2D(inWorldPos.xz * 1.6);
        float slope = 1.0 - max(n.y, 0.0);

        vec3 baseMat;
        float specPower = 16.0;
        float specStrength = 0.08;

        if (inWorldPos.y <= -0.35) {
            // Shimmering Valley Water Pool
            float wave = noise2D(inWorldPos.xz * 3.5 + vec2(pc.pointLight.w * 0.35));
            n = normalize(vec3((wave - 0.5) * 0.14, 1.0, (detail - 0.5) * 0.14));
            vec3 reflDir = reflect(viewDir, n);
            vec3 reflSky = mix(horizonCol, zenithCol, clamp(reflDir.y * 1.5, 0.0, 1.0));
            float fresnel = pow(1.0 - max(dot(n, viewDir), 0.0), 3.0);
            baseMat = mix(vec3(0.02, 0.16, 0.25) * sunAmt, reflSky, clamp(0.25 + fresnel * 0.65, 0.0, 0.9));
            specPower = 96.0;
            specStrength = 0.85 * sunAmt;
        } else {
            // Lush Meadow Grass on flat tops -> Rugged Cliff Stone on steep slopes
            vec3 grass = mix(vec3(0.06, 0.24, 0.07), vec3(0.15, 0.36, 0.10), detail);
            vec3 cliff = mix(vec3(0.24, 0.22, 0.20), vec3(0.36, 0.33, 0.29), detail);
            baseMat = mix(grass, cliff, smoothstep(0.18, 0.45, slope)) * sunAmt;
        }

        float diff = max(dot(n, sunDir), 0.22) * sunAmt;
        vec3 halfDir = normalize(sunDir + viewDir);
        float spec = pow(max(dot(n, halfDir), 0.0), specPower) * specStrength;

        vec3 litTerrain = baseMat * (diff + 0.24) + vec3(1.0, 0.95, 0.85) * spec;
        float aerialFade = exp(-dist * 0.006);
        vec3 col = mix(skyCol, litTerrain, aerialFade);
        outColor = vec4(pow(col, vec3(1.0 / 2.2)), 1.0);
        return;
    }

    // Plasma Magenta = Self-Illuminating Neon
    if (inColor.r > 0.90 && inColor.g < 0.25 && inColor.b > 0.60) {
        outColor = vec4(pow(inColor * 1.45, vec3(1.0 / 2.2)), 1.0);
        return;
    }

    vec3 n = normalize(inNormal);
    float sunDiff = max(dot(n, sunDir), 0.20) * sunAmt;

    vec3 toLight = pc.pointLight.xyz - inWorldPos;
    float lightDist = length(toLight);
    vec3 lightDir = toLight / max(lightDist, 0.001);
    float atten = 2.5 / (1.0 + 0.18 * lightDist * lightDist);
    float pointDiff = max(dot(n, lightDir), 0.0) * atten;

    vec3 halfDir = normalize(lightDir + viewDir);
    float spec = pow(max(dot(n, halfDir), 0.0), 48.0) * 0.45 * atten;

    // Electric Cyan = Translucent Architectural Glass
    float alpha = 1.0;
    if (inColor.r > 0.04 && inColor.r < 0.06 && inColor.b > 0.98) {
        float fresnel = pow(1.0 - max(dot(n, viewDir), 0.0), 2.5);
        alpha = clamp(0.26 + fresnel * 0.45, 0.26, 0.75);
        spec += fresnel * 0.5;
    }

    vec3 lit = inColor * (sunDiff + pointDiff + 0.18 * sunAmt) + vec3(1.0, 0.95, 0.85) * spec;
    float fog = exp(-dist * 0.005);
    vec3 col = mix(skyCol, lit, fog);
    outColor = vec4(pow(col, vec3(1.0 / 2.2)), alpha);
}
