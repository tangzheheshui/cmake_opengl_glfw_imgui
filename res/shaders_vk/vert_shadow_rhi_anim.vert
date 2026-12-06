#version 450
// E6：骨骼动画阴影顶点着色器（VK 变体）。与 GL 版语义一致：
// 骨骼混合在 set0/binding1（Bones 动态 UBO），光空间矩阵在 push constant@0
//（名字不含 Proj/MVP：矩阵已渲染侧做 Reversed-Z 修正，不能再被改一次）。
layout(location = 0) in vec3 aPos;
layout(location = 3) in vec4 aBoneIds;
layout(location = 4) in vec4 aWeights;
layout(location = 5) in vec4 iRow0;
layout(location = 6) in vec4 iRow1;
layout(location = 7) in vec4 iRow2;
layout(location = 8) in vec4 iRow3;

const int MAX_BONES = 100;
layout(push_constant) uniform PC {
    mat4 uLightMat;
} pc;
layout(set = 0, binding = 1) uniform Bones {
    mat4 uBones[MAX_BONES];
};

void main()
{
    mat4 inst = mat4(iRow0, iRow1, iRow2, iRow3);
    vec4 skinned = vec4(0.0);
    bool anyBone = false;
    for (int i = 0; i < 4; ++i) {
        int boneIndex = int(aBoneIds[i] + 0.5);
        if (boneIndex < 0 || boneIndex >= MAX_BONES) continue;
        anyBone = true;
        skinned += uBones[boneIndex] * vec4(aPos, 1.0) * aWeights[i];
    }
    if (!anyBone) skinned = vec4(aPos, 1.0);
    gl_Position = pc.uLightMat * inst * skinned;
}
