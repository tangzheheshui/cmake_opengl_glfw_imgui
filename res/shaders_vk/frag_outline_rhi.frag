#version 450
// 选中描边：纯色直出（push constant @80 uColor）。
layout(push_constant) uniform PC {
    mat4 uViewProj;
    vec4 uClipPlane;
    vec4 uColor;   // @80：描边颜色
} pc;
layout(location = 0) out vec4 FragColor;
void main() { FragColor = vec4(pc.uColor.rgb, 1.0); }
