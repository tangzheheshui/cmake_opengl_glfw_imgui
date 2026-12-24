//
//  ScenePass.h
//  主场景 Pass：地面 + 不透明 + 天空 + 透明 + 选中（含多视口 + 多线程）。
//  阴影是独立的 ShadowPass，本类经 setShadowPass 取阴影贴图做地面 PCF。
//
//  任务模型：本 pass 只产出任务（清屏+地面 | 不透明块×k | 天空 | 透明块×m |
//  选中叠加），不分发——分发统一在 RenderSystem::dispatchFrameTasks（并行 =
//  每任务一条录制单元；串行 = 全部内联主列表）。阴影任务由 ShadowPass 产出，
//  拾取/UI 同为任务：全帧没有"主列表特殊元素"，顺序即执行顺序。
//
#pragma once

#include <functional>
#include <memory>
#include <vector>
#include "rhi/RhiTypes.h"
#include "rhi/detail/DrawList.h"
#include "Pass.h"

class Scene;
class Camera;
class BaseDraw;
class Matrix;
class ShadowPass;
struct RenderSettings;
namespace rhi { class IRenderDevice; class IDeviceContext; }

class ScenePass : public Pass {
public:
    // 注入阴影 Pass（本类经它取阴影贴图做地面 PCF；渲染前调用）
    void setShadowPass(ShadowPass* shadowPass) { m_shadowPass = shadowPass; }

    // 产出本帧场景任务（清屏+地面 / 不透明块×k / 天空 / 透明块×m / 选中叠加），
    // 追加到 out；顺序即执行顺序。阴影任务由 RenderSystem 直接向 ShadowPass 索取
    //（排在本表之前）。分发统一在 RenderSystem::dispatchFrameTasks。
    // 返回 false = 含 tile 级动态状态（多视口），要求整帧串行内联
    //（viewport/scissor 不跨命令缓冲）。
    bool appendTasks(std::vector<FrameTask>& out,
                     rhi::IRenderDevice* device, Scene* scene,
                     RenderSettings* settings) override;

    // 帧统计收尾：dispatch 后由 RenderSystem 调用（wallMs = 分发墙钟毫秒）
    void finishStats(double recordWallMs);

    // v5：帧图 emit——按 legacy 顺序往图里加步（清屏+地面 / 不透明 / 天空 /
    // 透明）。选中叠加与多视口阶段 1 不 emit（分发器遇之回退闭包路径）。
    // 返回 false = 本帧内容不适合图路径（非 Model 可绘制物存在），调用方回退。
    bool emitSteps(rhi::DrawList& list, rhi::IRenderDevice* device, Scene* scene,
                   RenderSettings* settings, const std::shared_ptr<Camera>& cam);

private:
    using SceneTask = FrameTask;

    // 追加一个任务并登记 mtStats 耗时槽（槽下标 = 追加顺序）
    void pushTask(std::vector<SceneTask>& out, bool mtStats, SceneTask t);

    // ---- 地面（阴影接收面，先于其它不透明物体绘制）----
    rhi::BufferHandle   m_groundVB;
    rhi::PipelineStateHandle m_groundPipeline;
    void ensureGroundResources(rhi::IRenderDevice* device);
    void drawGround(rhi::IDeviceContext* cmd, rhi::IRenderDevice* device,
                    const Matrix& viewProj, const RenderSettings& settings);
    // v5：地面 emit（一个包；uViewProj/uLightMat 都是步级常量）
    void emitGroundPacket(rhi::DrawList& list, uint32_t tile, rhi::StepSlot slot, rhi::IRenderDevice* device,
                          const Matrix& viewProj, const RenderSettings& settings);

    // ---- 场景绘制：多视口 → 逐 tile → 产出任务（不分发）----
    bool drawSceneViews(std::vector<SceneTask>& out, rhi::IRenderDevice* device, Scene* scene,
                        RenderSettings* settings, const std::shared_ptr<Camera>& cam,
                        const rhi::RenderPassDesc& rpClear, const rhi::RenderPassDesc& rpLoad);
    void drawSceneTile(std::vector<SceneTask>& out, rhi::IRenderDevice* device, Scene* scene,
                       RenderSettings* settings, const std::shared_ptr<Camera>& tileCam,
                       const Matrix& tileVP, const rhi::RenderPassDesc& rpClear,
                       const rhi::RenderPassDesc& rpLoad, bool allowSplit);
    // 选中叠加层（描边/线框；最后一个场景任务 = UI 之前全局最后）
    void drawSelectionOverlay(rhi::IDeviceContext* cmd, Scene* scene, RenderSettings* settings,
                             const Matrix& tileVP, const std::vector<std::shared_ptr<BaseDraw>>& drawList);

    ShadowPass* m_shadowPass = nullptr;

    // ---- 帧统计（appendTasks 累积，finishStats 消费）----
    std::vector<double> m_chunkMs;   // mtStats 每任务耗时槽
    double m_cullMs = 0.0;
    int    m_draws = 0;
    double m_accWall = 0.0;
    int    m_mtFrames = 0;
};
