//
//  PickPass.h
//  拾取 Pass：ID 图渲染 + 回读解码（点击选中 / 悬停提示）。
//  一个 Pass 一个类，自己的 GPU 资源（pick 管线 + RT）自己管。
//
#pragma once

#include "rhi/RhiTypes.h"
#include "rhi/detail/DrawList.h"
#include "Pass.h"

class Scene;
struct RenderSettings;
namespace rhi { class IRenderDevice; class IDeviceContext; }

class PickPass : public Pass {
public:
    // 窗口→帧缓冲坐标换算尺寸（InitDesc 提供，init 时调用一次）
    void setSizes(uint32_t frameW, uint32_t frameH, uint32_t windowW, uint32_t windowH);
    // 记录点击/悬停点（窗口逻辑坐标，内部换算成 framebuffer 像素）
    void requestPick(double x, double y, bool isHover = false);
    // 悬停光标位置（节流判断用，onMouseMove 转发）
    void setHover(double x, double y) { m_hoverLastX = x; m_hoverLastY = y; }
    // 每帧：GPU 段（ID 图渲染）产出为任务（有拾取请求时一条）。
    // CPU 回读解码留主线程：collectResult 由 renderFrame 在分发后调用。
    // 节奏保持旧契约：第 N 帧渲染、第 N+1 帧回读（命令提交后才能同步回读）。
    bool appendTasks(std::vector<FrameTask>& out,
                     rhi::IRenderDevice* device, Scene* scene,
                     RenderSettings* settings) override;
    // v5 DrawList：appendTasks 的 Build 版（同一套 CPU 侧节流/自检逻辑 +
    // ID 图步产包进 SS_Pick 槽）。返回 false = 拾取资源不可用 → 整帧回退闭包。
    bool emitSteps(rhi::DrawList& list, rhi::IRenderDevice* device, Scene* scene,
                   RenderSettings* settings);
    // 回读 + 解码对象 ID（主线程；无待回读时空转）
    void collectResult(rhi::IRenderDevice* device, Scene* scene, RenderSettings* settings);
    // v5：本帧是否有待渲染的拾取请求（图路径未接拾取 → 分发器遇之回退闭包路径）
    bool hasPendingRequest() const { return m_pickReq.pending; }
    // 释放拾取 RT（shutdown 时调用，设备销毁前）
    void shutdown(rhi::IRenderDevice* device);

private:
    struct PickRequest {
        bool  pending = false;   // 已请求、待渲染
        bool  rendered = false;  // 渲染完成、待回读
        bool  isHover = false;   // 悬停拾取（命中写 hoverId 而非 selectedId）
        uint32_t x = 0, y = 0;   // 回读点（RT 像素坐标）
    };
    void ensureResources(rhi::IRenderDevice* device);

    rhi::PipelineStateHandle     m_pickPipeline;
    rhi::RenderTargetHandle m_pickRT;
    PickRequest m_pickReq;
    // 悬停拾取节流：光标移动 ≥ 阈值且间隔 ≥ 帧数才请求
    double m_hoverLastX = -1e9, m_hoverLastY = -1e9;
    int    m_hoverCooldown = 0;
    // 原函数级 static（任务化后跑在 worker → 转成员）
    int    m_selfTestFrame = 0;
    double m_lastHoverX = -1e9, m_lastHoverY = -1e9;
    bool   m_readbackArmed = false;   // 上一帧已渲染 ID 图 → 本帧可回读
    uint32_t m_frameW = 0, m_frameH = 0, m_windowW = 0, m_windowH = 0;
};
