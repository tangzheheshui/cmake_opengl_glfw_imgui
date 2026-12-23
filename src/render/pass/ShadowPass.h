//
//  ShadowPass.h
//  阴影 Pass：把场景渲染到 1024² 纯深度 RT，产出阴影贴图。
//  主场景（ScenePass）用 shadowTexture() 做 PCF 采样。
//
#pragma once

#include "rhi/RhiTypes.h"
#include "rhi/detail/FrameGraph.h"
#include "Pass.h"

class Scene;
struct RenderSettings;
class Matrix;
namespace rhi { class IRenderDevice; class IDeviceContext; }

class ShadowPass : public Pass {
public:
    // 产出本帧阴影深度任务（整体一条，不拆批）；drawShadowPass 关闭时空转。
    // 分发由 RenderSystem::dispatchFrameTasks 统一执行。
    bool appendTasks(std::vector<FrameTask>& out,
                     rhi::IRenderDevice* device, Scene* scene,
                     RenderSettings* settings) override;

    // v5：帧图 emit——往图里加阴影步（纯深度 RT + 光空间矩阵步级常量）。
    // 与 appendTasks 同源同序（阴影步在本帧步表最前）。
    void emitSteps(rhi::FrameGraph& graph, rhi::IRenderDevice* device, Scene* scene,
                   RenderSettings* settings);

    // 阴影贴图（主场景地面 PCF 采样用）
    rhi::TextureHandle shadowTexture() const { return m_shadowTex; }
    // 光空间矩阵（主场景着色器采阴影用，与阴影 Pass 完全一致）
    Matrix shadowLightVP() const;

private:
    void ensureResources(rhi::IRenderDevice* device);

    rhi::PipelineStateHandle     m_shadowPipeline;
    rhi::RenderTargetHandle m_shadowRT;
    rhi::TextureHandle      m_shadowTex;
    bool                    m_shadowInitTried = false;
    bool                    m_loggedOnce = false;   // 原函数级 static（任务化后跑在 worker）
};
