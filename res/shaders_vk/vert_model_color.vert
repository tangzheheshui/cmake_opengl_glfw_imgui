#version 450
// Vulkan 变体：纯色模型顶点着色器（实例化矩阵 + FrameData UBO 可选）。
// 与 GL 版 res/shaders/vert_model_color 语义一致。
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec3 aNormal;
layout(location = 2) in vec2 aTexCoord;   // 纯色 VB 仍带 uv 槽（填 0），声明但不用
layout(location = 3) in vec4 iRow0;
layout(location = 4) in vec4 iRow1;
layout(location = 5) in vec4 iRow2;
layout(location = 6) in vec4 iRow3;

layout(push_constant) uniform PC {
    mat4 uViewProj;
    vec4 uClipPlane;   // D7：xyz 法线，w 距离；offset 64
} pc;

layout(location = 0) out vec3 pFragPos;
layout(location = 1) out vec3 pNormal;
layout(location = 2) out float vClipDistance;

void main()
{
    mat4 aInstanceMatrix = mat4(iRow0, iRow1, iRow2, iRow3);
    pFragPos = (aInstanceMatrix * vec4(aPos, 1.0)).xyz;
    vClipDistance = dot(vec4(pFragPos, 1.0), pc.uClipPlane);
    pNormal = mat3(transpose(inverse(aInstanceMatrix))) * aNormal;
    gl_Position = pc.uViewProj * aInstanceMatrix * vec4(aPos, 1.0);
}
