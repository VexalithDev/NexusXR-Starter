#version 450
layout(location = 0) in vec3 inPos;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec3 inColor;

layout(location = 0) out vec3 outWorldPos;
layout(location = 1) out vec3 outNormal;
layout(location = 2) out vec3 outColor;

layout(push_constant) uniform PushConstants {
    mat4 viewProj;
    vec4 eyePos;
} pc;

void main() {
    outWorldPos = inPos;
    outNormal = inNormal;
    outColor = inColor;
    gl_Position = pc.viewProj * vec4(inPos, 1.0);
}
