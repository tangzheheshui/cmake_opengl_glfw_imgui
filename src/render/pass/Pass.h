//
//  Pass.h
//  Pass 基类：所有渲染 Pass 的统一接口。
//  Pass 不再直接录制命令：把本帧要做的 GPU 工作以任务形式追加进帧任务表，
//  分发统一由 RenderSystem::dispatchFrameTasks 执行（并行 = 每任务一条
//  录制单元；串行 = 全部内联主列表）。顺序即执行顺序，没有"主列表任务"。
//
#pragma once

#include <functional>
#include <vector>

class Scene;
struct RenderSettings;
namespace rhi { class IRenderDevice; class IDeviceContext; }

// 帧任务：一段可独立录制的命令序列（自带 Pass 边界）。一个任务同一时刻
// 只被一个线程录制；任务体内只许读资源 + 录命令，不许改共享状态。
using FrameTask = std::function<void(rhi::IDeviceContext*)>;

class Pass {
public:
    virtual ~Pass() = default;

    // 把本帧要做的 GPU 工作以任务追加到 out（只建任务，不录任何命令）。
    // 本函数只在主线程执行：CPU 侧节流/请求逻辑与惰性预检也在这里做；
    // 需要留在主线程的收尾（如拾取回读）另开方法由 renderFrame 调。
    // 返回 false = 产出的任务含 tile 级动态状态（多视口），要求整帧串行内联。
    virtual bool appendTasks(std::vector<FrameTask>& out,
                             rhi::IRenderDevice* device, Scene* scene,
                             RenderSettings* settings) = 0;
};
