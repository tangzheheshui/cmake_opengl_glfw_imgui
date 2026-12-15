//
//  PickPass.h
//  拾取 Pass：ID 图渲染 + 回读解码（点击选中 / 悬停提示）。
//  一个 Pass 一个类，自己的 GPU 资源（pick 管线 + RT）自己管。
//
#pragma once

#include "rhi/RhiTypes.h"
#include "Pass.h"

class Scene;
struct RenderSettings;
namespace rhi { class IRHIDevice; class IRHICommandList; }

class PickPass : public Pass {
public:
    // 窗口→帧缓冲坐标换算尺寸（InitDesc 提供，init 时调用一次）
    void setSizes(uint32_t frameW, uint32_t frameH, uint32_t windowW, uint32_t windowH);
    // 记录点击/悬停点（窗口逻辑坐标，内部换算成 framebuffer 像素）
    void requestPick(double x, double y, bool isHover = false);
    // 悬停光标位置（节流判断用，onMouseMove 转发）
    void setHover(double x, double y) { m_hoverLastX = x; m_hoverLastY = y; }
    // 每帧：第 N 帧渲染 ID 图、第 N+1 帧回读解码对象 ID（拾取自身 RT 独立，不拆批，忽略 pool）
    void record(rhi::IRHICommandList* cmd, rhi::IRHIDevice* device, Scene* scene,
                RenderSettings* settings, ThreadPool* pool = nullptr) override;
    // 释放拾取 RT（shutdown 时调用，设备销毁前）
    void shutdown(rhi::IRHIDevice* device);

private:
    struct PickRequest {
        bool  pending = false;   // 已请求、待渲染
        bool  rendered = false;  // 渲染完成、待回读
        bool  isHover = false;   // 悬停拾取（命中写 hoverId 而非 selectedId）
        uint32_t x = 0, y = 0;   // 回读点（RT 像素坐标）
    };
    void ensureResources(rhi::IRHIDevice* device);

    rhi::PipelineHandle     m_pickPipeline;
    rhi::RenderTargetHandle m_pickRT;
    PickRequest m_pickReq;
    // 悬停拾取节流：光标移动 ≥ 阈值且间隔 ≥ 帧数才请求
    double m_hoverLastX = -1e9, m_hoverLastY = -1e9;
    int    m_hoverCooldown = 0;
    uint32_t m_frameW = 0, m_frameH = 0, m_windowW = 0, m_windowH = 0;
};
