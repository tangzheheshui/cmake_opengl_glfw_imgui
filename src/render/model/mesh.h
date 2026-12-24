//
//  mesh.hpp
//  OpenglLearn
//
//  Created by liuhaifeng02 on 2024/1/3.
//

#ifndef mesh_hpp
#define mesh_hpp

#include <string>
#include <vector>

#include "assimp/Importer.hpp"
#include "assimp/scene.h"
#include "assimp/postprocess.h" 
#include "glm/glm.hpp"
#include "model_data.h"
#include "math/matrix.h"
#include "rhi/RhiTypes.h"
#include "rhi/detail/DrawList.h"

namespace rhi { class IDeviceContext; class IRenderDevice; }
class MeshPass;

class Mesh {
public:
    Mesh(std::shared_ptr<MeshData> meshData, std::shared_ptr<Material> matData);
    bool draw(rhi::IDeviceContext* cmd, const std::vector<Matrix> &matModel, const Matrix &mtx, uint32_t flags, int numViewpoit = 1, float opacity = 1.0f);
    void setBoneMat(std::shared_ptr<std::vector<glm::mat4>> mat, int boneCount = -1);   // E6/R2：count = 实际用到的骨骼数
    // 几何共享（合批前置）：模型解析缓存取回 MeshData 用
    std::shared_ptr<MeshData> meshData() const;
    // PBR：取材质（供 Model::setMetallic/setRoughness 等写入 PBR 参数）
    std::shared_ptr<Material> material() const;
    // D2: RHI 拾取绘制经 MeshPass（pick 管线由调用方传入）
    bool drawPick(rhi::IDeviceContext* cmd, rhi::PipelineStateHandle pickPipeline,
                     const Matrix& viewProj, const std::vector<Matrix>& matModel, uint16_t pickID);
    // V3-18：阴影 Pass 绘制（经 MeshPass 的深度专用管线）
    bool drawShadow(rhi::IDeviceContext* cmd, rhi::PipelineStateHandle shadowPipeline,
                       const Matrix& lightVP, const std::vector<Matrix>& matModel);
    // v5：帧图 emit（经 MeshPass 的 Build 版路径）
    bool emitScenePacket(rhi::DrawList& list, uint32_t tile, rhi::StepSlot slot,
                         rhi::IRenderDevice* device, const Matrix& viewProj,
                         const std::vector<Matrix>& matModel,
                         uint32_t flags, float opacity);
    bool emitShadowPacket(rhi::DrawList& list, rhi::StepSlot slot, rhi::IRenderDevice* device,
                          rhi::PipelineStateHandle shadowPipeline, const Matrix& lightVP,
                          const std::vector<Matrix>& matModel);
    bool emitSelectionPacket(rhi::DrawList& list, uint32_t tile, rhi::StepSlot slot,
                             rhi::IRenderDevice* device, const Matrix& viewProj,
                             const std::vector<Matrix>& matModel, int style);
    bool emitPickPacket(rhi::DrawList& list, uint32_t tile, rhi::StepSlot slot,
                        rhi::IRenderDevice* device,
                        rhi::PipelineStateHandle pickPipeline, const Matrix& viewProj,
                        const std::vector<Matrix>& matModel, uint16_t pickID);
    // D8 扩展：选中效果叠加层（描边/线框）
    bool drawSelection(rhi::IDeviceContext* cmd, const Matrix& viewProj,
                          const std::vector<Matrix>& matModel, int style);
    // R1：材质纹理变化后失效绑定缓存
    void invalidateTexBinds();
private:
    std::shared_ptr<MeshPass> m_pass;
};

#endif /* mesh_hpp */
