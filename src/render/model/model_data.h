//
//  model_data.h
//  OpenglLearn
//
//  Created by liuhaifeng02 on 2024/1/23.
//

#ifndef model_data_h
#define model_data_h

#include "log/LogMacros.h"
#include <glm/detail/type_quat.hpp>
#include <glm/gtx/quaternion.hpp>
#include "image.h"

#define MAX_BONE_INFLUENCE 4

struct MeshData {
    std::vector<glm::vec3> positions;
    std::vector<glm::vec3> normals;
    std::vector<glm::vec2> coords;
    std::vector<glm::vec3> tangents;
    std::vector<glm::vec3> bitTangents;
    std::vector<glm::ivec4> boneIDs;
    std::vector<glm::vec4> weights;
    std::vector<unsigned int> indices;
    int index_material = -1;
};

struct Material {
    glm::vec4 diffuse  = glm::vec4(1.0f);   // 白（albedo 乘数），否则贴图被垃圾值染色
    glm::vec4 specular = glm::vec4(1.0f);
    glm::vec4 ambient  = glm::vec4(1.0f);
    std::vector<Texture> textures;
    float shininess = 0.f;
    float shininess_strength = 0.f;
    // PBR（B1）：金属度/粗糙度/环境光遮蔽。默认非金属、中等粗糙、无遮蔽
    float metallic  = 0.0f;
    float roughness = 0.5f;
    float ao        = 1.0f;
};

struct KeyPosition
{
    glm::vec3 position;
    float timeStamp;
};

struct KeyRotation
{
    glm::quat qua;
    float timeStamp;
};

struct KeyScale
{
    glm::vec3 scale;
    float timeStamp;
};

struct NodeAnim {
    std::string name;
    std::vector<KeyPosition> positions;
    std::vector<KeyRotation> rotations;
    std::vector<KeyScale> scales;

    // E6 修正：按「动画时间轴刻度」插值（旧实现按 ratio 乘序号取关键帧，
    // 播放速度与动画时长无关、帧间无插值）。tick = 动画时钟（ticksPerSecond 单位）。
    glm::mat4 getMat4AtTick(double tick) const {
        return getPositionAtTick(tick) * getRotationAtTick(tick) * getScaleAtTick(tick);
    }

    glm::mat4 getPositionAtTick(double tick) const {
        if (positions.empty()) return glm::mat4(1.0f);
        if (tick <= positions.front().timeStamp)
            return glm::translate(glm::mat4(1.0f), positions.front().position);
        if (tick >= positions.back().timeStamp)
            return glm::translate(glm::mat4(1.0f), positions.back().position);
        for (size_t i = 0; i + 1 < positions.size(); ++i) {
            if (tick >= positions[i].timeStamp && tick <= positions[i + 1].timeStamp) {
                const float span = positions[i + 1].timeStamp - positions[i].timeStamp;
                const float f = (span > 1e-6f)
                    ? static_cast<float>((tick - positions[i].timeStamp) / span) : 0.0f;
                return glm::translate(glm::mat4(1.0f),
                                      glm::mix(positions[i].position, positions[i + 1].position, f));
            }
        }
        return glm::translate(glm::mat4(1.0f), positions.back().position);
    }

    glm::mat4 getRotationAtTick(double tick) const {
        if (rotations.empty()) return glm::mat4(1.0f);
        if (tick <= rotations.front().timeStamp)
            return glm::toMat4(glm::normalize(rotations.front().qua));
        if (tick >= rotations.back().timeStamp)
            return glm::toMat4(glm::normalize(rotations.back().qua));
        for (size_t i = 0; i + 1 < rotations.size(); ++i) {
            if (tick >= rotations[i].timeStamp && tick <= rotations[i + 1].timeStamp) {
                const float span = rotations[i + 1].timeStamp - rotations[i].timeStamp;
                const float f = (span > 1e-6f)
                    ? static_cast<float>((tick - rotations[i].timeStamp) / span) : 0.0f;
                return glm::toMat4(glm::normalize(
                    glm::slerp(rotations[i].qua, rotations[i + 1].qua, f)));
            }
        }
        return glm::toMat4(glm::normalize(rotations.back().qua));
    }

    glm::mat4 getScaleAtTick(double tick) const {
        if (scales.empty()) return glm::mat4(1.0f);
        if (tick <= scales.front().timeStamp)
            return glm::scale(glm::mat4(1.0f), scales.front().scale);
        if (tick >= scales.back().timeStamp)
            return glm::scale(glm::mat4(1.0f), scales.back().scale);
        for (size_t i = 0; i + 1 < scales.size(); ++i) {
            if (tick >= scales[i].timeStamp && tick <= scales[i + 1].timeStamp) {
                const float span = scales[i + 1].timeStamp - scales[i].timeStamp;
                const float f = (span > 1e-6f)
                    ? static_cast<float>((tick - scales[i].timeStamp) / span) : 0.0f;
                return glm::scale(glm::mat4(1.0f),
                                  glm::mix(scales[i].scale, scales[i + 1].scale, f));
            }
        }
        return glm::scale(glm::mat4(1.0f), scales.back().scale);
    }
};

struct Animation {
    std::string name;
    double duration = 0;
    double ticksPerSecond = 0;
    std::vector<NodeAnim> nodeAnims;
    
    NodeAnim* findNodeAnim(const std::string &name) {
        for(auto &node : nodeAnims) {
            if (node.name == name) {
                return &node;
            }
        }
        // E6：FBX 动画通道名常带层级前缀（如 "Armature|Bone_00"），
        // 节点名是裸名——按 "|" / ":" 之后的后缀再匹配一次
        for(auto &node : nodeAnims) {
            const size_t bar = node.name.find_last_of("|:");
            if (bar != std::string::npos && node.name.substr(bar + 1) == name) {
                return &node;
            }
        }
        return nullptr;
    }
};

struct Node {
    std::string name;
    glm::mat4 transformation;
    glm::mat4 matCur = glm::mat4(1);
    std::vector<std::shared_ptr<Node>> child;
};

struct BoneInfo {
    std::string nodeName;
    int index = -1;
    glm::mat4 offset;
};

struct ModelData {
    std::vector<std::shared_ptr<MeshData>> meshs; // 必须�?
    std::map<std::string, ImageBuffer> map_image;
    std::vector<std::shared_ptr<Material>> materials;
    std::vector<std::shared_ptr<Node>> nodes; // 第一个就是根节点
    Animation animation;
    std::map<std::string, BoneInfo> mapBoneInfo;
};

enum DrawOption : char {
    NONE = 0,
    DRAW_SHADOW = (1<<0),
    LIGHT_OPEN  = (1<<1),
    MULTI_VIEWPORT = (1<<2),
    DRAW_PICK = (1<<3),
    DRAW_HIGHLIGHT = (1<<4),   // D8：本对象被选中（frag 侧 uHighlight 混合）
    DRAW_HOVER     = (1<<5),   // 悬停提示（uHover 混合；选中优先级更高）
};

#endif /* model_data_h */
