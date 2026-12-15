//
//  ShadowPass.h
//  阴影 Pass：把场景渲染到 1024² 纯深度 RT，产出阴影贴图。
//  主场景（ScenePass）用 shadowTexture() 做 PCF 采样。
//
#pragma once

#include "rhi/RhiTypes.h"
#include "Pass.h"

class Scene;
struct RenderSettings;
class Matrix;
namespace rhi { class IRHIDevice; class IRHICommandList; }

class ShadowPass : public Pass {
public:
    // 录制阴影深度图到 shadowTexture()。调用方已 beginFrame。
    // pool：帧级录制线程池（当前整体录在一条命令列表上，不拆批；忽略）
    void record(rhi::IRHICommandList* cmd, rhi::IRHIDevice* device,
                Scene* scene, RenderSettings* settings,
                ThreadPool* pool = nullptr) override;

    // 阴影贴图（主场景地面 PCF 采样用）
    rhi::TextureHandle shadowTexture() const { return m_shadowTex; }
    // 光空间矩阵（主场景着色器采阴影用，与阴影 Pass 完全一致）
    Matrix shadowLightVP() const;

private:
    void ensureResources(rhi::IRHIDevice* device);

    rhi::PipelineHandle     m_shadowPipeline;
    rhi::RenderTargetHandle m_shadowRT;
    rhi::TextureHandle      m_shadowTex;
    bool                    m_shadowInitTried = false;
};
