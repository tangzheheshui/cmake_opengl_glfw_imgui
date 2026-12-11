//
//  ScenePass.h
//  主场景 Pass：阴影 + 地面 + 不透明 + 天空 + 透明 + 选中（含多视口 + 多线程）。
//  一个 Pass 一个类，只负责「把主场景画出来」，自己的 GPU 资源自己管。
//
#pragma once

#include <memory>
#include <vector>
#include "rhi/RhiTypes.h"
#include "core/threadPool.h"
#include "Pass.h"

class Scene;
class Camera;
class BaseDraw;
class Matrix;
struct RenderSettings;
namespace rhi { class IRHIDevice; class IRHICommandList; }

class ScenePass : public Pass {
public:
    // 录制一帧主场景（含阴影子 pass）。调用前 device 已 beginFrame；
    // 本类只录制命令，不提交、不 present。
    void record(rhi::IRHICommandList* cmd, rhi::IRHIDevice* device,
                Scene* scene, RenderSettings* settings) override;

    // 阴影贴图（主场景着色器 PCF 采样用；拾取/地面也经此取）
    rhi::TextureHandle shadowTexture() const { return m_shadowTex; }
    // 光空间矩阵（主场景着色器采阴影用，与阴影 Pass 完全一致）
    Matrix shadowLightVP() const;

private:
    // ---- 阴影子 pass（纯深度 1024²）----
    rhi::PipelineHandle     m_shadowPipeline;
    rhi::RenderTargetHandle m_shadowRT;
    rhi::TextureHandle      m_shadowTex;
    bool                    m_shadowInitTried = false;
    void ensureShadowResources(rhi::IRHIDevice* device);
    void drawShadowPass(rhi::IRHICommandList* cmd, rhi::IRHIDevice* device, Scene* scene, const RenderSettings& settings);

    // ---- 地面（阴影接收面，先于其它不透明物体绘制）----
    rhi::BufferHandle   m_groundVB;
    rhi::PipelineHandle m_groundPipeline;
    void drawGround(rhi::IRHICommandList* cmd, const Matrix& viewProj, const RenderSettings& settings);

    // ---- 多线程拆批（VK 才有；GL 退化串行）----
    std::vector<rhi::IRHICommandList*> m_secondaryLists;
    std::unique_ptr<ThreadPool> m_threadPool;
    void ensureSecondaryLists(rhi::IRHIDevice* device, int count);

    // ---- 场景绘制：多视口 → 逐 tile → 单/多线程 → 尾段 ----
    void drawSceneViews(rhi::IRHICommandList* cmd, rhi::IRHIDevice* device, Scene* scene,
                        RenderSettings* settings, const std::shared_ptr<Camera>& cam,
                        const rhi::RenderPassDesc& rpClear, const rhi::RenderPassDesc& rpLoad);
    void drawSceneTile(rhi::IRHICommandList* cmd, rhi::IRHIDevice* device, Scene* scene,
                       RenderSettings* settings, const std::shared_ptr<Camera>& tileCam,
                       const Matrix& tileVP, const rhi::RenderPassDesc& rpClear,
                       const rhi::RenderPassDesc& rpLoad, bool allowMt);
    void drawSceneMultiThreaded(rhi::IRHICommandList* cmd, rhi::IRHIDevice* device, Scene* scene,
                                RenderSettings* settings,
                                const std::shared_ptr<Camera>& tileCam, const Matrix& tileVP,
                                const std::vector<std::shared_ptr<BaseDraw>>& opaque,
                                const std::vector<std::shared_ptr<BaseDraw>>& transparent,
                                const std::vector<std::shared_ptr<BaseDraw>>& drawList,
                                const rhi::RenderPassDesc& rpClear, const rhi::RenderPassDesc& rpLoad);
    void drawSceneTail(rhi::IRHICommandList* cmd, Scene* scene, RenderSettings* settings,
                       const std::shared_ptr<Camera>& tileCam, const Matrix& tileVP,
                       const std::vector<std::shared_ptr<BaseDraw>>& transparent,
                       const std::vector<std::shared_ptr<BaseDraw>>& drawList);
};
