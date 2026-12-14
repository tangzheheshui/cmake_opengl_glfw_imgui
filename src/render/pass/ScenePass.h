//
//  ScenePass.h
//  主场景 Pass：地面 + 不透明 + 天空 + 透明 + 选中（含多视口 + 多线程）。
//  阴影是独立的 ShadowPass，本类经 setShadowPass 取阴影贴图做地面 PCF。
//
#pragma once

#include <memory>
#include <vector>
#include "rhi/RhiTypes.h"
#include "Pass.h"

class Scene;
class Camera;
class BaseDraw;
class Matrix;
class ShadowPass;
class ThreadPool;
struct RenderSettings;
namespace rhi { class IRHIDevice; class IRHICommandList; }

class ScenePass : public Pass {
public:
    // 注入阴影 Pass（本类经它取阴影贴图做地面 PCF；渲染前调用）
    void setShadowPass(ShadowPass* shadowPass) { m_shadowPass = shadowPass; }
    // 注入录制线程池（RenderSystem 持有；本类只借用，不拥有）
    void setThreadPool(ThreadPool* pool) { m_threadPool = pool; }

    // 录制一帧主场景。调用前 device 已 beginFrame；本类只录制，不提交。
    void record(rhi::IRHICommandList* cmd, rhi::IRHIDevice* device,
                Scene* scene, RenderSettings* settings) override;

private:
    // ---- 地面（阴影接收面，先于其它不透明物体绘制）----
    rhi::BufferHandle   m_groundVB;
    rhi::PipelineHandle m_groundPipeline;
    void ensureGroundResources(rhi::IRHIDevice* device);
    void drawGround(rhi::IRHICommandList* cmd, rhi::IRHIDevice* device,
                    const Matrix& viewProj, const RenderSettings& settings);

    // ---- 多线程拆批（VK 才有；GL 退化串行）----
    ThreadPool* m_threadPool = nullptr;                    // 借用 RenderSystem 的线程池（secondary 列表直接向 device 借）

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
    // 选中叠加层（描边/线框；多线程路径在主列表单独录制）
    void drawSelectionOverlay(rhi::IRHICommandList* cmd, Scene* scene, RenderSettings* settings,
                             const Matrix& tileVP, const std::vector<std::shared_ptr<BaseDraw>>& drawList);

    ShadowPass* m_shadowPass = nullptr;
};
