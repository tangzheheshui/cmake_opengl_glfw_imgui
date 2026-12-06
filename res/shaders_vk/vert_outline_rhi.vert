#version 450
// 选中描边（inverted hull，VK 变体）：顶点沿法线外扩，只画背面 → 轮廓边框。
// 复用 PC @64 槽位传参（uClipPlane.x = 描边宽度，世界单位）。
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec3 aNormal;
layout(location = 2) in vec2 aTexCoord;
layout(location = 3) in vec4 iRow0;
layout(location = 4) in vec4 iRow1;
layout(location = 5) in vec4 iRow2;
layout(location = 6) in vec4 iRow3;

layout(push_constant) uniform PC {
    mat4 uViewProj;
    vec4 uClipPlane;   // x = 描边宽度（世界单位）
    vec4 uColor;       // @80：描边颜色
} pc;

void main()
{
    mat4 inst = mat4(iRow0, iRow1, iRow2, iRow3);
    vec4 worldPos = inst * vec4(aPos, 1.0);
    vec3 worldN = mat3(inst) * aNormal;
    float lenN = length(worldN);
    if (lenN > 1e-6) {
        worldPos.xyz += (worldN / lenN) * pc.uClipPlane.x;
    }
    gl_Position = pc.uViewProj * worldPos;
}
