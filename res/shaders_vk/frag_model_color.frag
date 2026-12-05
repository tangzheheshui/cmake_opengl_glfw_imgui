#version 450
// Vulkan 变体：纯色模型片元着色器（与 GL 版 frag_model_color 语义一致，
// 含 Phong 光照 + D8 高亮/悬停 + D3 不透明度 + V3-19 阴影采样）。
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
    vec4 materialParams;   // x=shininess y=strength z=has_normal w=ao（纯色路径只用前两个）
    vec4 misc;             // x=opacity y=阴影开关
    mat4 lightVP;
} fd;

layout(set = 5, binding = 0) uniform sampler2D uShadowMap;

layout(push_constant) uniform PC {
    mat4 uViewProj;
    vec4 uClipPlane;
    vec4 uHighlight;   // offset 80：rgb 颜色 + a 强度
    vec4 uHover;       // offset 96：悬停提示色
} pc;

layout(location = 0) in vec3 pFragPos;
layout(location = 1) in vec3 pNormal;
layout(location = 2) in float vClipDistance;

layout(location = 0) out vec4 FragColor;

void main()
{
    if (vClipDistance < 0.0) discard;   // D7：剖切
    vec3 result;
    bool isOpen = fd.lightPosition_isOpen.w > 0.5;
    if (isOpen) {
        vec3 normal = normalize(pNormal);
        vec3 dirLight = normalize(fd.lightPosition_isOpen.xyz - pFragPos);
        float cosv = dot(-dirLight, normalize(fd.lightDirection_cosTheta.xyz));

        // ambient
        result = fd.lightAmbient.xyz * fd.materialAmbient.xyz;

        if (cosv > fd.lightDirection_cosTheta.w) {
            float diff = max(dot(dirLight, normal), 0.0);
            result += fd.lightDiffuse.xyz * fd.materialDiffuse.xyz * diff;

            vec3 viewDir = normalize(fd.cameraPos.xyz - pFragPos);
            vec3 halfwayDir = normalize(dirLight + viewDir);
            float spec = pow(max(dot(normal, halfwayDir), 0.0), fd.materialParams.x);
            result += fd.lightSpecular.xyz * spec * fd.materialSpecular.xyz;
        }
    } else {
        result = fd.materialDiffuse.xyz;
    }

    // V3-21：阴影（3x3 PCF，Reversed-Z：越大越近）
    if (fd.misc.y > 0.5 && isOpen) {
        vec4 ls = fd.lightVP * vec4(pFragPos, 1.0);
        if (ls.w > 0.0) {
            vec3 proj = ls.xyz / ls.w;
            vec2 uv = vec2(proj.x * 0.5 + 0.5, proj.y * 0.5 + 0.5);
            if (uv.x > 0.0 && uv.x < 1.0 && uv.y > 0.0 && uv.y < 1.0
                && proj.z > 0.0 && proj.z < 1.0) {
                vec2 texel = 1.0 / vec2(textureSize(uShadowMap, 0));
                float lit = 0.0;
                for (int dy = -1; dy <= 1; ++dy) {
                    for (int dx = -1; dx <= 1; ++dx) {
                        float d = texture(uShadowMap, uv + vec2(dx, dy) * texel).r;
                        lit += (proj.z >= d - 0.0015) ? 1.0 : 0.0;
                    }
                }
                result *= mix(0.45, 1.0, lit / 9.0);
            }
        }
    }

    // D8：高亮/悬停（uHighlight.a = 0 无效果）
    result = mix(result, pc.uHighlight.rgb, pc.uHighlight.a);
    result = mix(result, pc.uHover.rgb, pc.uHover.a);

    FragColor = vec4(result, fd.misc.x);   // D3：不透明度
}
