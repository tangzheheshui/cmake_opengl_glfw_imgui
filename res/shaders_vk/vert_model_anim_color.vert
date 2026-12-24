#version 450
// E6 骨骼动画（VK 变体，纯色路径）：与 GL 组合 vert_model_anim_color + frag_model_vcolor
// 语义一致。输出布局匹配 frag_model_vcolor.frag（loc0=pFragPos loc1=pNormal loc2=clip loc3=vColor）。
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec3 aNormal;
layout(location = 2) in vec2 aTexCoord;   // 动画 VB 带 uv 槽，声明但不用
layout(location = 3) in vec4 aBoneIds;
layout(location = 4) in vec4 aWeights;
layout(location = 5) in vec4 iRow0;
layout(location = 6) in vec4 iRow1;
layout(location = 7) in vec4 iRow2;
layout(location = 8) in vec4 iRow3;
layout(location = 9) in vec3 aColor;      // COLOR_0 顶点色（glTF 线性色；无色网格填白）

const int MAX_BONES = 100;
const int MAX_BONE_INFLUENCE = 4;

// 纯色路径不消费 FrameData 内容，但声明 binding0 保持布局一致；
// 骨骼数组在 set0/binding1（动态 UBO，未调用 setBoneData 时指零块）
layout(set = 0, binding = 0) uniform FrameData {
    vec4 lightPosition_isOpen;
    vec4 lightDirection_cosTheta;
    vec4 lightAmbient;
    vec4 lightDiffuse;
    vec4 lightSpecular;
    vec4 cameraPos;
    vec4 materialAmbient;
    vec4 materialDiffuse;
    vec4 materialSpecular;
    vec4 materialParams;
    vec4 misc;
    mat4 lightVP;
} fd;

layout(set = 0, binding = 1) uniform Bones {
    mat4 uBones[MAX_BONES];
};

layout(push_constant) uniform PC {
    mat4 uViewProj;
    vec4 uClipPlane;   // D7：offset 64
} pc;

layout(location = 0) out vec3 pFragPos;
layout(location = 1) out vec3 pNormal;
layout(location = 2) out float vClipDistance;
layout(location = 3) out vec3 vColor;

void main()
{
    mat4 aInstanceMatrix = mat4(iRow0, iRow1, iRow2, iRow3);

    vec4 totalPosition = vec4(0.0);
    vec3 localNormal = vec3(0.0);
    bool anyBone = false;

    for(int i = 0 ; i < MAX_BONE_INFLUENCE ; i++) {
        int boneIndex = int(aBoneIds[i] + 0.5);
        if(boneIndex < 0) continue;
        if(boneIndex >= MAX_BONES) break;
        anyBone = true;
        totalPosition += uBones[boneIndex] * vec4(aPos, 1.0) * aWeights[i];
        localNormal += mat3(uBones[boneIndex]) * aNormal * aWeights[i];
    }
    if (!anyBone) {
        totalPosition = vec4(aPos, 1.0);
        localNormal = aNormal;
    }

    pFragPos = (aInstanceMatrix * totalPosition).xyz;
    vClipDistance = dot(vec4(pFragPos, 1.0), pc.uClipPlane);
    pNormal = mat3(transpose(inverse(aInstanceMatrix))) * normalize(localNormal);
    vColor = aColor;
    gl_Position = pc.uViewProj * aInstanceMatrix * totalPosition;
}
