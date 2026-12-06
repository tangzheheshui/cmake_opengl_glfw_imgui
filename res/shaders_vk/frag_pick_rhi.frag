#version 450
// Vulkan 变体：RHI 拾取 片元着色器（D2）。
// rgb = 对象 ID 编码色；alpha = 实例号+1 / 255（E7 逐实例拾取）。
layout(push_constant) uniform PC {
    mat4 uViewProj;
    vec4 uPickColor;
} pc;

layout(location = 0) flat in float vInstance;
layout(location = 0) out vec4 FragColor;

void main()
{
    FragColor = vec4(pc.uPickColor.rgb, vInstance);
}
