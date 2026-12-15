//
//  Pass.h
//  Pass 基类：所有渲染 Pass 的统一接口。
//  ScenePass / PickPass 各自实现 record，RenderSystem 按序调用。
//
#pragma once

class Scene;
class ThreadPool;
struct RenderSettings;
namespace rhi { class IRHIDevice; class IRHICommandList; }

class Pass {
public:
    virtual ~Pass() = default;

    // 录制一帧该 Pass 的命令（不提交、不 present；调用方已 beginFrame）。
    // pool：帧级录制线程池，RenderSystem 唯一持有、各 pass 经参数借用（不存储）；
    //       空指针 = 本帧串行。需要并行的 pass 各自决定怎么用它，无需自己持有线程。
    virtual void record(rhi::IRHICommandList* cmd, rhi::IRHIDevice* device,
                        Scene* scene, RenderSettings* settings,
                        ThreadPool* pool = nullptr) = 0;
};
