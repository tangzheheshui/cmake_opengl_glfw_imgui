#version 450
// Vulkan 变体：RHI 拾取 顶点着色器（D2）。
// E7 逐实例拾取：gl_InstanceIndex+1 经插值传片元 → alpha 通道（alpha 不做
// sRGB 编码，回读精确还原；实例 0 → alpha=1/255 ≠ 0 清屏）。
layout(location = 0) in vec3 aPos;
layout(location = 3) in vec4 iRow0;
layout(location = 4) in vec4 iRow1;
layout(location = 5) in vec4 iRow2;
layout(location = 6) in vec4 iRow3;

layout(push_constant) uniform PC {
    mat4 uViewProj;    // offset 0
    vec4 uPickColor;   // offset 64：rgb = 对象 ID 编码色
} pc;

layout(location = 0) flat out float vInstance;

void main()
{
    mat4 aInstanceMatrix = mat4(iRow0, iRow1, iRow2, iRow3);
    gl_Position = pc.uViewProj * aInstanceMatrix * vec4(aPos, 1.0);
    vInstance = float(gl_InstanceIndex + 1) / 255.0;
}
