#version 450
// D8 扩展：选中线框叠加（动画布局变体，实例矩阵在 location 5..8）。
// PC：mat4 uViewProj@0 + vec4 uClipPlane@64 + vec4 uColor@80
layout(location = 0) in vec3 aPos;
layout(location = 5) in vec4 iRow0;
layout(location = 6) in vec4 iRow1;
layout(location = 7) in vec4 iRow2;
layout(location = 8) in vec4 iRow3;

layout(push_constant) uniform PC {
    mat4 uViewProj;
    vec4 uClipPlane;
    vec4 uColor;
} pc;

layout(location = 0) out float vClipDistance;

void main()
{
    mat4 inst = mat4(iRow0, iRow1, iRow2, iRow3);
    vec3 worldPos = (inst * vec4(aPos, 1.0)).xyz;
    vClipDistance = dot(vec4(worldPos, 1.0), pc.uClipPlane);
    gl_Position = pc.uViewProj * inst * vec4(aPos, 1.0);
}
