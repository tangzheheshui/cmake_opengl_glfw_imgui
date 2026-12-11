//
//  Pass.h
//  Pass 基类：所有渲染 Pass 的统一接口。
//  ScenePass / PickPass 各自实现 record，RenderSystem 按序调用。
//
#pragma once

class Scene;
struct RenderSettings;
namespace rhi { class IRHIDevice; class IRHICommandList; }

class Pass {
public:
    virtual ~Pass() = default;

    // 录制一帧该 Pass 的命令（不提交、不 present；调用方已 beginFrame）。
    virtual void record(rhi::IRHICommandList* cmd, rhi::IRHIDevice* device,
                        Scene* scene, RenderSettings* settings) = 0;
};
