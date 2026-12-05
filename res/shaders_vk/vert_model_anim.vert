#version 450
// E6 骨骼动画（VK 变体）：与 GL 版 res/shaders/vert_model_anim 语义一致。
// 属性布局（MeshPass 动画交错 VB）：pos0 + normal1 + uv2 + boneIds3 + weights4
// + 实例矩阵5(mat4 占 location 5..8)。
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec3 aNormal;
layout(location = 2) in vec2 aTexCoord;
layout(location = 3) in vec4 aBoneIds;
layout(location = 4) in vec4 aWeights;
layout(location = 5) in vec4 iRow0;
layout(location = 6) in vec4 iRow1;
layout(location = 7) in vec4 iRow2;
layout(location = 8) in vec4 iRow3;

const int MAX_BONES = 100;
const int MAX_BONE_INFLUENCE = 4;

// 绘制数据 UBO（布局约定见 src/render/DrawUniforms.h，与 frag_model 的块一致）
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

// E6：骨骼矩阵数组（set0/binding1 动态 UBO，容量 = VkCommon::kMaxBones）。
// 普通管线不声明 binding1（合法）；未调 setBoneData 时动态偏移指向零块，
// 骨骼混合以 id<0 判空退化为原位。
layout(set = 0, binding = 1) uniform Bones {
    mat4 uBones[MAX_BONES];
};

layout(push_constant) uniform PC {
    mat4 uViewProj;
    vec4 uClipPlane;   // D7：xyz 法线，w 距离；offset 64
} pc;

out VS_OUT
{
    layout(location = 0) vec3 pFragPos;
    layout(location = 1) vec3 pNormal;
    layout(location = 2) vec2 pTexCoord;
    layout(location = 3) mat3 pMatNormal;   // 占 location 3,4,5
    layout(location = 6) float pClipDistance;
} vs_out;

void main()
{
    mat4 aInstanceMatrix = mat4(iRow0, iRow1, iRow2, iRow3);

    vec4 totalPosition = vec4(0.0);
    vec3 localNormal = vec3(0.0);
    bool anyBone = false;

    for(int i = 0 ; i < MAX_BONE_INFLUENCE ; i++) {
        int boneIndex = int(aBoneIds[i] + 0.5);
        if(boneIndex < 0)
            continue;
        if(boneIndex >= MAX_BONES) {
            break;
        }
        anyBone = true;
        totalPosition += uBones[boneIndex] * vec4(aPos, 1.0) * aWeights[i];
        localNormal += mat3(uBones[boneIndex]) * aNormal * aWeights[i];
    }
    if (!anyBone) {
        totalPosition = vec4(aPos, 1.0);   // 无骨骼权重：原位（bind pose）
        localNormal = aNormal;
    }

    vs_out.pFragPos = (aInstanceMatrix * totalPosition).xyz;
    vs_out.pClipDistance = dot(vec4(vs_out.pFragPos, 1.0), pc.uClipPlane);
    vs_out.pMatNormal = mat3(transpose(inverse(aInstanceMatrix)));
    vs_out.pNormal = vs_out.pMatNormal * normalize(localNormal);
    vs_out.pTexCoord = aTexCoord;
    gl_Position = pc.uViewProj * aInstanceMatrix * totalPosition;
}
