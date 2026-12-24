//
//  Sky.hpp
//  OpenglLearn
//
//  Created by liuhaifeng02 on 2024/4/7.
//

#ifndef Sky_hpp
#define Sky_hpp

#include <string>
#include <array>
#include "../BaseDraw.h"
#include "rhi/RhiTypes.h"
#include "rhi/detail/DrawList.h"

namespace rhi { class IDeviceContext; }

class Sky : public BaseDraw {
public:
    Sky() {}
    ~Sky() {}
    virtual bool draw(rhi::IDeviceContext* cmd, const Matrix &mtx) override;
    // M4.3: RHI 路径（在活跃 render pass 内录制；两后端通用）
    bool drawSky(rhi::IDeviceContext* cmd, const Matrix &viewMat, const Matrix &projMat);
    // v5：帧图 emit（uViewMat/uProjMat 都是步级常量——单绘制步，pack 在步上）
    bool emitSkyPacket(rhi::DrawList& list, uint32_t tile, rhi::StepSlot slot, class rhi::IRenderDevice* device,
                       const Matrix& viewMat, const Matrix& projMat);
    void setCubeImage(const std::array<std::string, 6>& imgs);
private:
    void ensureGpuResources(class rhi::IRenderDevice* device);
    std::array<std::string, 6> _arrImage;

    rhi::BufferHandle m_rhiVB;
    rhi::PipelineStateHandle m_rhiPipelineState;
    rhi::TextureHandle m_rhiCubeTex;
    rhi::ShaderBindingHandle m_rhiSrb;   // v5：cubemap 槽 3 静态包（帧图路径用）
    bool m_rhiBuilt = false;
};

#endif /* Sky_hpp */
