//
//  ScenePass.h
//  主场景 Pass：地面 + 不透明 + 天空 + 透明 + 选中（含多视口 + 多线程）。
//  阴影是独立的 ShadowPass，本类经 setShadowPass 取阴影贴图做地面 PCF。
//
//  任务模型：一帧场景 = 一个平坦任务列表（阴影 | 清屏+地面 | 不透明块×k |
//  天空 | 透明块×m | 选中叠加），顺序即执行顺序。所有绘制同等对待：
//  串行 = 同一份列表逐个内联录主命令列表；并行 = 同一份列表全部交线程池
//  （每个任务独占一条 work 命令列表，VK 同一次 submit 内按提交顺序执行）。
//
#pragma once

#include <functional>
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

    // 录制一帧主场景。调用前 device 已 beginFrame；本类只录制，不提交。
    // pool：帧级录制线程池（RenderSystem 持有，经参数借用；空=串行）
    void record(rhi::IRHICommandList* cmd, rhi::IRHIDevice* device,
                Scene* scene, RenderSettings* settings,
                ThreadPool* pool = nullptr) override;

private:
    // 一个录制任务：往给定的命令列表录整段命令（自带 Pass 边界）。
    // slot 是 mtStats 的耗时统计槽（与任务同下标）。
    using SceneTask = std::function<void(rhi::IRHICommandList*)>;

    // ---- 地面（阴影接收面，先于其它不透明物体绘制）----
    rhi::BufferHandle   m_groundVB;
    rhi::PipelineHandle m_groundPipeline;
    void ensureGroundResources(rhi::IRHIDevice* device);
    void drawGround(rhi::IRHICommandList* cmd, rhi::IRHIDevice* device,
                    const Matrix& viewProj, const RenderSettings& settings);

    // ---- 场景绘制：多视口 → 逐 tile → 建任务 → 分发 ----
    void drawSceneViews(rhi::IRHICommandList* cmd, rhi::IRHIDevice* device, Scene* scene,
                        RenderSettings* settings, const std::shared_ptr<Camera>& cam,
                        const rhi::RenderPassDesc& rpClear, const rhi::RenderPassDesc& rpLoad,
                        ThreadPool* pool);
    void drawSceneTile(rhi::IRHICommandList* cmd, rhi::IRHIDevice* device, Scene* scene,
                       RenderSettings* settings, const std::shared_ptr<Camera>& tileCam,
                       const Matrix& tileVP, const rhi::RenderPassDesc& rpClear,
                       const rhi::RenderPassDesc& rpLoad, ThreadPool* pool);
    // 选中叠加层（描边/线框；最后一个任务 = 全局最后执行）
    void drawSelectionOverlay(rhi::IRHICommandList* cmd, Scene* scene, RenderSettings* settings,
                             const Matrix& tileVP, const std::vector<std::shared_ptr<BaseDraw>>& drawList);

    ShadowPass* m_shadowPass = nullptr;
};
