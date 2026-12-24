//
//  model.cpp -- Model 运行时：绘制 / 骨骼动画 / 属性 / 拾取
//  （加载解析见 model_load.cpp：LoadFile / 解析缓存 / 异步预解析）
//
//  OpenglLearn
//  Created by liuhaifeng02 on 2024/1/3.
//

#include "log/LogMacros.h"
#include "model.h"
#include "RenderSystem.h"
#include "rhi/IRenderDevice.h"
#include "Light.h"
#include "camera/camera.h"
#include "core/math/math.h"
#include <algorithm>
#include <chrono>
#include <glm/gtc/type_ptr.hpp>

// D8 扩展：选中效果叠加层——遍历网格录描边/线框（透明之后画，盖在材质上）
void Model::drawSelection(rhi::IDeviceContext* cmd, const Matrix& viewProj, int style) {
    for (auto mesh : m_mesh) {
        mesh->drawSelection(cmd, viewProj, m_vec_modelMat, style);
    }
}

// D3：透明排序深度键 = 第一个实例的世界平移（Matrix 列主序，平移在 [12..14]）
glm::vec3 Model::worldCenter() const {
    if (m_vec_modelMat.empty()) return glm::vec3(0.0f);
    const float* m = m_vec_modelMat[0].buffer();
    return glm::vec3(m[12], m[13], m[14]);
}

// E3：世界空间 AABB——局部盒 8 角经每个实例矩阵变换后取并集。
// 实例数多时开销 O(8×N)（纯 CPU 乘加，剔除收益远大于此）。
void Model::getWorldAABB(float& minX, float& minY, float& minZ,
                         float& maxX, float& maxY, float& maxZ) const {
    minX = minY = minZ = 1e30f;
    maxX = maxY = maxZ = -1e30f;
    const float lo[3] = { m_aabb.getMinX(), m_aabb.getMinY(), m_aabb.getMinZ() };
    const float hi[3] = { m_aabb.getMaxX(), m_aabb.getMaxY(), m_aabb.getMaxZ() };
    for (const auto& mat : m_vec_modelMat) {
        const float* m = mat.buffer();
        for (int corner = 0; corner < 8; ++corner) {
            const float lx = (corner & 1) ? hi[0] : lo[0];
            const float ly = (corner & 2) ? hi[1] : lo[1];
            const float lz = (corner & 4) ? hi[2] : lo[2];
            // 列主序：世界 = M * 局部；仿射假设（模型矩阵无透视）
            const float wx = m[0] * lx + m[4] * ly + m[8] * lz + m[12];
            const float wy = m[1] * lx + m[5] * ly + m[9] * lz + m[13];
            const float wz = m[2] * lx + m[6] * ly + m[10] * lz + m[14];
            minX = std::min(minX, wx); maxX = std::max(maxX, wx);
            minY = std::min(minY, wy); maxY = std::max(maxY, wy);
            minZ = std::min(minZ, wz); maxZ = std::max(maxZ, wz);
        }
    }
}

// V3-18：RHI 阴影绘制——所有网格经深度专用管线画进阴影贴图
bool Model::drawShadow(rhi::IDeviceContext* cmd, rhi::PipelineStateHandle shadowPipeline,
                          const Matrix& lightVP) {
    for (auto mesh : m_mesh) {
        if (!mesh->drawShadow(cmd, shadowPipeline, lightVP, m_vec_modelMat)) {
            return false;
        }
    }
    return true;
}

// v5：帧图 emit——draw 的 Build 版。选中/悬停 tint 效果（styles 0/3）与
// E7 实例分拆在此逐行同源（描边/线框样式走 SS_Selection 叠加槽）。
bool Model::emitScenePacket(rhi::DrawList& list, uint32_t tile, rhi::StepSlot slot,
                            rhi::IRenderDevice* device, const Matrix& viewProj,
                            const rhi::StepRect* tileRect) {
    (void)tileRect;   // Model 几何与视口无关（宽线展开类才需要 tile 像素尺寸）
    uint32_t flags = getLightOpen() ? DrawOption::LIGHT_OPEN : 0;
    float opacity = getAlpha();
    {
        auto& rs = RenderSystem::getInstance();
        if (rs.settings().xrayEnabled) {
            opacity = std::min(opacity, rs.settings().xrayOpacity);
        }
    }

    // D8/E7：选中/悬停效果位与实例分拆（与 draw() 逐行同源）
    int effInstance = -1;
    uint32_t effFlags = 0;
    {
        auto& rs = RenderSystem::getInstance();
        const int selStyle = rs.settings().selectionStyle;
        const bool tintStyle = (selStyle == 0 || selStyle == 3);   // 描边/线框由叠加层负责
        if (rs.settings().selectedId == GetID() && rs.settings().highlightStrength > 0.0f) {
            effInstance = rs.settings().selectedInstance;
            if (tintStyle) effFlags = DrawOption::DRAW_HIGHLIGHT;
        } else if (rs.settings().hoverEnabled && rs.settings().hoverId == GetID()
                   && rs.settings().hoverStrength > 0.0f && tintStyle) {
            effInstance = rs.settings().hoverInstance;
            effFlags = DrawOption::DRAW_HOVER;   // 悬停提示（未选中时才显示）
        }
    }
    const uint32_t baseFlags = flags & ~uint32_t(DrawOption::DRAW_HIGHLIGHT | DrawOption::DRAW_HOVER);
    const uint32_t effFlagsFull = baseFlags | effFlags;

    const bool needSplit = (effFlags != 0) && effInstance >= 0
                           && effInstance < static_cast<int>(m_vec_modelMat.size());
    for (auto mesh : m_mesh) {
        mesh->setBoneMat(m_FinalBoneMatrices);
        if (!needSplit) {
            // 整组一笔（无实例效果 / 效果作用于整组 / 描边线框样式）
            if (!mesh->emitScenePacket(list, tile, slot, device, viewProj, m_vec_modelMat,
                                       effFlags ? effFlagsFull : baseFlags, opacity)) {
                return false;
            }
            continue;
        }
        // E7：分两包——其余实例（无效果）+ 效果实例（高亮/悬停）；包序=绘制序
        std::vector<Matrix> others;
        others.reserve(m_vec_modelMat.size() - 1);
        for (int i = 0; i < static_cast<int>(m_vec_modelMat.size()); ++i) {
            if (i != effInstance) others.push_back(m_vec_modelMat[i]);
        }
        if (!others.empty()) {
            if (!mesh->emitScenePacket(list, tile, slot, device, viewProj, others, baseFlags, opacity)) {
                return false;
            }
        }
        std::vector<Matrix> one{m_vec_modelMat[static_cast<size_t>(effInstance)]};
        if (!mesh->emitScenePacket(list, tile, slot, device, viewProj, one, effFlagsFull, opacity)) {
            return false;
        }
    }
    return true;
}

bool Model::emitShadowPacket(rhi::DrawList& list, rhi::StepSlot slot, rhi::IRenderDevice* device,
                             rhi::PipelineStateHandle shadowPipeline, const Matrix& lightVP) {
    for (auto mesh : m_mesh) {
        if (!mesh->emitShadowPacket(list, slot, device, shadowPipeline, lightVP, m_vec_modelMat)) {
            return false;
        }
    }
    return true;
}

// drawSelection 的 Build 版（SS_Selection 槽；管线惰性创建在 MeshPass 侧同款）
bool Model::emitSelectionPacket(rhi::DrawList& list, uint32_t tile, rhi::StepSlot slot,
                                rhi::IRenderDevice* device, const Matrix& viewProj, int style) {
    for (auto mesh : m_mesh) {
        if (!mesh->emitSelectionPacket(list, tile, slot, device, viewProj, m_vec_modelMat, style)) {
            return false;
        }
    }
    return true;
}

// drawPick 的 Build 版（SS_Pick 槽；pickID = GetID()，同 Model::drawPick）
bool Model::emitPickPacket(rhi::DrawList& list, rhi::StepSlot slot, rhi::IRenderDevice* device,
                           rhi::PipelineStateHandle pickPipeline, const Matrix& viewProj) {
    for (auto mesh : m_mesh) {
        if (!mesh->emitPickPacket(list, 0, slot, device, pickPipeline, viewProj, m_vec_modelMat, GetID())) {
            return false;
        }
    }
    return true;
}

// D2: RHI 拾取绘制——所有网格经 pick 管线直出本对象 ID 色
bool Model::drawPick(rhi::IDeviceContext* cmd, rhi::PipelineStateHandle pickPipeline, const Matrix& viewProj) {
    Matrix mtx;
    for (auto mesh : m_mesh) {
        if (!mesh->drawPick(cmd, pickPipeline, viewProj, m_vec_modelMat, GetID())) {
            return false;
        }
    }
    return true;
}

void Model::updateNode(Node* node, Node* nodeParent, bool useAnim) {
    if (!node) {
        return;
    }

    // E6 修复：子节点合成「自己的」局部变换（旧实现取 nodeParent->transformation，
    // 层级错乱把蒙皮顶点推出数百单位外）；根节点取自身变换（动画通道覆盖）。
    // useAnim=false（静态 bind pose）时忽略动画通道，全部用节点 rest 变换，
    // 保证 Z_UP 根节点的旋转等层级变换仍被烘焙进骨骼矩阵（否则模型会躺倒）。
    const NodeAnim* nodeAni = useAnim ? m_model_data.animation.findNodeAnim(node->name) : nullptr;
    if (!nodeParent) {
        node->matCur = nodeAni ? nodeAni->getMat4AtTick(m_animTicks) : node->transformation;
    } else {
        node->matCur = nodeParent->matCur
                     * (nodeAni ? nodeAni->getMat4AtTick(m_animTicks) : node->transformation);
    }

    auto iter = m_model_data.mapBoneInfo.find(node->name);
    if (iter != m_model_data.mapBoneInfo.end()) {
        int indexBone = iter->second.index;
        glm::mat4 offset = iter->second.offset;
        m_FinalBoneMatrices->at(indexBone) = node->matCur * offset;
    }

    // printf("checkNode, nodeName = %s\n", node->name.c_str());

    for (int i = 0; i < node->child.size(); i++) {
        updateNode(node->child.at(i).get(), node, useAnim);
    }
}

void Model::update() {
    if (m_model_data.mapBoneInfo.empty()) {
        return;
    }
    if (!m_FinalBoneMatrices) {
        m_FinalBoneMatrices = std::make_shared<std::vector<glm::mat4>>();
        m_FinalBoneMatrices->resize(100, glm::mat4(1.0));
    }

    const bool useAnim = RenderSystem::getInstance().settings().animationEnabled;
    if (useAnim) {
        // E6：真实时间轴——elapsed 秒 × ticksPerSecond，按动画时长取模循环。
        // （旧实现固定 5 秒循环 × 帧序号取关键帧，播放速度与时长无关）
        const double tps = m_model_data.animation.ticksPerSecond > 0
                               ? m_model_data.animation.ticksPerSecond : 25.0;
        const double elapsed = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - m_animStart).count();
        m_animTicks = m_model_data.animation.duration > 0
                          ? std::fmod(elapsed * tps, m_model_data.animation.duration)
                          : 0.0;
    } else {
        m_animTicks = 0.0;   // 静态 bind pose
    }
    updateNode(m_model_data.nodes.front().get(), nullptr, useAnim);
    // 骨骼矩阵算完立刻挂到各 MeshPass，让本帧阴影/拾取（先于主绘制）也能用到
    for (auto& mesh : m_mesh) {
        mesh->setBoneMat(m_FinalBoneMatrices);
    }
}

bool Model::draw(rhi::IDeviceContext* cmd, const Matrix &mtx) {
    // 去后端化：裁剪/混合状态由管线描述符管理（blend 变体），无 GL 状态调用
    uint32_t flags = 0;
    if (getLightOpen()) {
        flags |= DrawOption::LIGHT_OPEN;
    }

    // D8/E7：本对象被选中或悬停（拾取命中 → settings）。
    // 实例级效果（E7）：selectedInstance/hoverInstance 命中具体实例时，
    // 只对该实例做效果——分两笔绘制（其余实例 + 效果实例），多实例模型
    // 悬停/选中一只不再全组高亮。
    int effInstance = -1;          // -1 = 整组同效果 / 无效果
    uint32_t effFlags = 0;         // 效果实例的 flags
    {
        auto& rs = RenderSystem::getInstance();
        const int selStyle = rs.settings().selectionStyle;
        const bool tintStyle = (selStyle == 0 || selStyle == 3);   // 描边/线框由叠加层负责
        if (rs.settings().selectedId == GetID() && rs.settings().highlightStrength > 0.0f) {
            effInstance = rs.settings().selectedInstance;
            if (tintStyle) effFlags = DrawOption::DRAW_HIGHLIGHT;
        } else if (rs.settings().hoverEnabled && rs.settings().hoverId == GetID()
                   && rs.settings().hoverStrength > 0.0f && tintStyle) {
            effInstance = rs.settings().hoverInstance;
            effFlags = DrawOption::DRAW_HOVER;   // 悬停提示（未选中时才显示）
        }
    }
    const uint32_t baseFlags = flags & ~uint32_t(DrawOption::DRAW_HIGHLIGHT | DrawOption::DRAW_HOVER);
    const uint32_t effFlagsFull = baseFlags | effFlags;

    // D3：透明对象（alpha < 1）走 blend 管线变体。
    // X-ray：全部模型按设定不透明度走透明管线（幻影透视）
    float opacity = getAlpha();
    {
        auto& rs = RenderSystem::getInstance();
        if (rs.settings().xrayEnabled) {
            opacity = std::min(opacity, rs.settings().xrayOpacity);
        }
    }

    const bool needSplit = (effFlags != 0) && effInstance >= 0
                           && effInstance < static_cast<int>(m_vec_modelMat.size());
    for (auto mesh : m_mesh) {
        mesh->setBoneMat(m_FinalBoneMatrices);
        if (!needSplit) {
            // 整组一笔（无实例效果 / 效果作用于整组 / 描边线框样式）
            mesh->draw(cmd, m_vec_modelMat, mtx,
                       effFlags ? effFlagsFull : baseFlags, m_nMultiViewport, opacity);
            continue;
        }
        // E7：分两笔——其余实例（无效果）+ 效果实例（高亮/悬停）
        std::vector<Matrix> others;
        others.reserve(m_vec_modelMat.size() - 1);
        for (int i = 0; i < static_cast<int>(m_vec_modelMat.size()); ++i) {
            if (i != effInstance) others.push_back(m_vec_modelMat[i]);
        }
        if (!others.empty()) {
            mesh->draw(cmd, others, mtx, baseFlags, m_nMultiViewport, opacity);
        }
        std::vector<Matrix> one{m_vec_modelMat[effInstance]};
        mesh->draw(cmd, one, mtx, effFlagsFull, m_nMultiViewport, opacity);
    }
    return true;
}

void Model::setCount(int count) {
    m_vec_modelMat.resize(count, Matrix());
}

void Model::setMetallic(float v) {
    for (auto& m : m_mesh) if (auto mat = m->material()) mat->metallic = v;
}
void Model::setRoughness(float v) {
    for (auto& m : m_mesh) if (auto mat = m->material()) mat->roughness = v;
}
void Model::setAlbedo(const glm::vec3& c) {
    for (auto& m : m_mesh) if (auto mat = m->material()) mat->diffuse = glm::vec4(c, 1.0f);
}

void Model::addMeshData(std::shared_ptr<MeshData> md, std::shared_ptr<Material> mat) {
    if (md && mat) m_mesh.push_back(std::make_shared<Mesh>(md, mat));
}

void Model::setPbrTexture(const std::string& type, const std::string& path) {
    std::string uniformName;
    if (type == "albedo")          uniformName = "texture_diffuse0";
    else if (type == "normal")     uniformName = "texture_normal0";
    else if (type == "metalrough") uniformName = "texture_metalrough0";
    else if (type == "ao")         uniformName = "texture_ao0";
    else return;
    for (auto& m : m_mesh) {
        auto mat = m->material();
        if (!mat) continue;
        bool found = false;
        for (auto& t : mat->textures) {
            if (t.name == uniformName) {
                if (path.empty()) { t.filepath.clear(); t.data = nullptr; }
                else { t.filepath = path; t.data = nullptr; }
                found = true;
                break;
            }
        }
        if (!found && !path.empty()) {
            mat->textures.push_back(Texture{uniformName, path, nullptr, 0, 0, 0});
        }
    }
}

void Model::setRotateX(int index, float angle) {
    if (index >= m_vec_modelMat.size() || index < 0) {
        return;
    }
    m_vec_modelMat[index].rotateX(angle);
}

void Model::setRotateY(int index, float angle) {
    if (index >= m_vec_modelMat.size() || index < 0) {
        return;
    }
    m_vec_modelMat[index].rotateY(angle);
}

void Model::setRotateZ(int index, float angle) {
    if (index >= m_vec_modelMat.size() || index < 0) {
        return;
    }
    m_vec_modelMat[index].rotateZ(angle);
}

void Model::setScale(int index, float scale) {
    if (index >= m_vec_modelMat.size() || index < 0) {
        return;
    }
    m_vec_modelMat[index].scale(scale);
}

void Model::setPosition(int index, const glm::vec3 &pos) {
    if (index >= m_vec_modelMat.size() || index < 0) {
        return;
    }
    m_vec_modelMat[index].translate(pos.x, pos.y, pos.z);
}

void Model::getDebugPoint(std::vector<glm::vec3> &vertices, std::vector<unsigned int> &indices) {    
    if (m_vec_modelMat.empty()) {
        return;
    }
    
    std::vector<unsigned int> _debugIndex = {0, 1, 1, 2, 2, 3, 3, 0,
        4, 5, 5, 6, 6, 7, 7, 4,
    0, 4, 1, 5, 2, 6, 3, 7};
    
    std::vector<glm::vec3> points;
    points.push_back(glm::vec3(m_aabb.getMinX(), m_aabb.getMinY(), m_aabb.getMinZ()));
    points.push_back(glm::vec3(m_aabb.getMaxX(), m_aabb.getMinY(), m_aabb.getMinZ()));
    points.push_back(glm::vec3(m_aabb.getMaxX(), m_aabb.getMaxY(), m_aabb.getMinZ()));
    points.push_back(glm::vec3(m_aabb.getMinX(), m_aabb.getMaxY(), m_aabb.getMinZ()));
    
    points.push_back(glm::vec3(m_aabb.getMinX(), m_aabb.getMinY(), m_aabb.getMaxZ()));
    points.push_back(glm::vec3(m_aabb.getMaxX(), m_aabb.getMinY(), m_aabb.getMaxZ()));
    points.push_back(glm::vec3(m_aabb.getMaxX(), m_aabb.getMaxY(), m_aabb.getMaxZ()));
    points.push_back(glm::vec3(m_aabb.getMinX(), m_aabb.getMaxY(), m_aabb.getMaxZ()));
    
    std::vector<glm::vec3> all_points;
    all_points.reserve(8 * m_vec_modelMat.size());
    indices.reserve(indices.size() + m_vec_modelMat.size() * _debugIndex.size());
    for (const auto &mat : m_vec_modelMat) {
        size_t indexBegin = vertices.size() + all_points.size();
        
        for (const auto &point : points) {
            all_points.push_back(Matrix::toMatrix(mat) * glm::vec4(point, 1));
        }
        
        std::transform(_debugIndex.begin(), _debugIndex.end(), std::back_inserter(indices),
                           [indexBegin](int val) { return val + indexBegin; });
    }
    vertices.insert(vertices.end(), all_points.begin(), all_points.end());
}

bool Model::isClick(const glm::vec3 &worldStart, const glm::vec3 &worldEnd, float &fDeep) {
    glm::vec3 P1(m_aabb.getMinX(), m_aabb.getMinY(), m_aabb.getMinZ());
    glm::vec3 P2(m_aabb.getMaxX(), m_aabb.getMinY(), m_aabb.getMinZ());
    glm::vec3 P3(m_aabb.getMaxX(), m_aabb.getMaxY(), m_aabb.getMinZ());
    glm::vec3 P4(m_aabb.getMinX(), m_aabb.getMaxY(), m_aabb.getMinZ());
    
    glm::vec3 P5(m_aabb.getMinX(), m_aabb.getMinY(), m_aabb.getMaxZ());
    glm::vec3 P6(m_aabb.getMaxX(), m_aabb.getMinY(), m_aabb.getMaxZ());
    glm::vec3 P7(m_aabb.getMaxX(), m_aabb.getMaxY(), m_aabb.getMaxZ());
    glm::vec3 P8(m_aabb.getMinX(), m_aabb.getMaxY(), m_aabb.getMaxZ());
   
    for (int i = 0; i < m_vec_modelMat.size(); i++) {
        auto mat = Matrix::toMatrix(m_vec_modelMat[i]);
        glm::vec4 temp1 = mat * glm::vec4(P1, 1);
        glm::vec4 temp2 = mat * glm::vec4(P7, 1);
        glm::vec3 aabbP1(temp1.x, temp1.y, temp1.z);
        aabbP1 /= temp1.w;
        glm::vec3 aabbP2(temp2.x, temp2.y, temp2.z);
        aabbP2 /= temp2.w;
        glm::vec3 dir =glm::normalize(worldEnd - worldStart);
        
        glm::vec3 interPoint = Math::intersectLinePlane(aabbP1, {0, 0, 1.f}, worldStart, dir);
        if (Math::isInsidePolygon({P1, P2, P3, P4}, interPoint)) {
            return true;
        }
        
        interPoint = Math::intersectLinePlane(aabbP2, {0, 0, 1}, worldEnd, dir);
        if (Math::isInsidePolygon({P5, P6, P7, P8}, interPoint)) {
            return true;
        }
        
        interPoint = Math::intersectLinePlane(aabbP1, {1, 0, 0}, worldEnd, dir);
        if (Math::isInsidePolygon({P1, P4, P8, P5}, interPoint)) {
            return true;
        }
        
        interPoint = Math::intersectLinePlane(aabbP2, {1, 0, 0}, worldEnd, dir);
        if (Math::isInsidePolygon({P2, P3, P7, P6}, interPoint)) {
            return true;
        }
        
        interPoint = Math::intersectLinePlane(aabbP1, {0, 1, 0}, worldEnd, dir);
        if (Math::isInsidePolygon({P1, P2, P6, P5}, interPoint)) {
            return true;
        }
        
        interPoint = Math::intersectLinePlane(aabbP2, {0, 1, 0}, worldEnd, dir);
        if (Math::isInsidePolygon({P4, P3, P7, P8}, interPoint)) {
            return true;
        }
        
    }
    return false;
}
