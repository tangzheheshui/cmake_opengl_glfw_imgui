//
//  mesh.cpp
//  OpenglLearn
//
//  Created by liuhaifeng02 on 2024/1/3.
//

#include "mesh.h"
#include "mesh_pass.h"

Mesh::Mesh(std::shared_ptr<MeshData> meshData, std::shared_ptr<Material> matData) {
    if (!meshData) {
        return;
    }
    // 去后端化：着色器选择（贴图/纯色）由 MeshPass 按材质自行决定
    m_pass = std::make_shared<MeshPass>(meshData, matData);
}

bool Mesh::draw(rhi::IDeviceContext* cmd, const std::vector<Matrix> &matModel, const Matrix &mtx, uint32_t flags, int numViewpoit, float opacity) {
    if (m_pass) {
         m_pass->draw(cmd, matModel, mtx, flags, numViewpoit, opacity);
    }
    return true;
}

void Mesh::setBoneMat(std::shared_ptr<std::vector<glm::mat4>> mat, int boneCount) {
    if (m_pass) {
        m_pass->m_matBone = mat;
        m_pass->m_boneCount = boneCount;   // R2：按需上传（<0 = 用满容量）
    }
}

void Mesh::invalidateTexBinds() {
    if (m_pass) m_pass->invalidateTexBinds();
}

std::shared_ptr<MeshData> Mesh::meshData() const {
    return m_pass ? m_pass->m_mesh_data : nullptr;
}

std::shared_ptr<Material> Mesh::material() const {
    return m_pass ? m_pass->m_material : nullptr;
}

bool Mesh::drawPick(rhi::IDeviceContext* cmd, rhi::PipelineStateHandle pickPipeline,
                       const Matrix& viewProj, const std::vector<Matrix>& matModel, uint16_t pickID) {
    return m_pass ? m_pass->drawPick(cmd, pickPipeline, viewProj, matModel, pickID) : false;
}

bool Mesh::drawShadow(rhi::IDeviceContext* cmd, rhi::PipelineStateHandle shadowPipeline,
                         const Matrix& lightVP, const std::vector<Matrix>& matModel) {
    return m_pass ? m_pass->drawShadow(cmd, shadowPipeline, lightVP, matModel) : false;
}

// v5：帧图 emit 转发（MeshPass 的 Build 版路径）
bool Mesh::emitScenePacket(rhi::DrawList& list, uint32_t tile, rhi::StepSlot slot,
                           rhi::IRenderDevice* device, const Matrix& viewProj,
                           const std::vector<Matrix>& matModel,
                           uint32_t flags, float opacity) {
    return m_pass ? m_pass->emitScenePacket(list, tile, slot, device, viewProj, matModel, flags, opacity)
                  : false;
}
bool Mesh::emitShadowPacket(rhi::DrawList& list, rhi::StepSlot slot, rhi::IRenderDevice* device,
                            rhi::PipelineStateHandle shadowPipeline, const Matrix& lightVP,
                            const std::vector<Matrix>& matModel) {
    return m_pass ? m_pass->emitShadowPacket(list, slot, device, shadowPipeline, lightVP, matModel)
                  : false;
}
bool Mesh::emitSelectionPacket(rhi::DrawList& list, uint32_t tile, rhi::StepSlot slot,
                               rhi::IRenderDevice* device, const Matrix& viewProj,
                               const std::vector<Matrix>& matModel, int style) {
    return m_pass ? m_pass->emitSelectionPacket(list, tile, slot, device, viewProj, matModel, style)
                  : false;
}
bool Mesh::emitPickPacket(rhi::DrawList& list, uint32_t tile, rhi::StepSlot slot,
                          rhi::IRenderDevice* device,
                          rhi::PipelineStateHandle pickPipeline, const Matrix& viewProj,
                          const std::vector<Matrix>& matModel, uint16_t pickID) {
    return m_pass ? m_pass->emitPickPacket(list, tile, slot, device, pickPipeline, viewProj, matModel, pickID)
                  : false;
}

bool Mesh::drawSelection(rhi::IDeviceContext* cmd, const Matrix& viewProj,
                            const std::vector<Matrix>& matModel, int style) {
    return m_pass ? m_pass->drawSelection(cmd, viewProj, matModel, style) : false;
}

