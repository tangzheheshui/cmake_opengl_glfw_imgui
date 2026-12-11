//
//  RhiTestBench.h
//  RHI 验证设施：冒烟三角形 / 贴图四边形 / churn / 离屏 RT 回读（业务无关）。
//  全隔离在独立类，不进主渲染路径——主路径里不该有 getenv/计时/验证逻辑。
//
#pragma once

#include "rhi/RhiTypes.h"

class Scene;
class PickPass;
struct RenderSettings;
namespace rhi { class IRHIDevice; class IRHICommandList; }

class RhiTestBench {
public:
    // 建验证资源（冒烟/四边形）+ churn 压测（init 时调用一次）
    void init(rhi::IRHIDevice* device, const RenderSettings& settings);
    // 每帧：离屏 RT 回读验证（2 阶段状态机，renderFrame 里调用）
    void runFrame(rhi::IRHICommandList* cmd, rhi::IRHIDevice* device, const RenderSettings& settings);
    // overlay pass 里画验证内容（冒烟三角形 / 贴图四边形，按 settings 开关）
    void recordOverlay(rhi::IRHICommandList* cmd, const RenderSettings& settings);
    // 自动化交互自检（选中→换材质→点空白取消；renderFrame 里调用）
    void runAutoTest(Scene* scene, RenderSettings* settings, PickPass* pickPass,
                     uint32_t windowW, uint32_t windowH);

private:
    void createSmokeTriangle(rhi::IRHIDevice* device, const RenderSettings& settings);
    void createTexturedQuad(rhi::IRHIDevice* device);
    void drawSmokeTriangle(rhi::IRHICommandList* cmd);
    void drawSmokeTriangleWith(rhi::IRHICommandList* cmd, rhi::PipelineHandle pipeline);
    void drawTexturedQuad(rhi::IRHICommandList* cmd);
    void runChurnTest(rhi::IRHIDevice* device, const RenderSettings& settings);
    void runRenderTargetReadbackTest(rhi::IRHICommandList* cmd, rhi::IRHIDevice* device, const RenderSettings& settings);

    // 冒烟三角形
    rhi::BufferHandle   m_smokeVB, m_smokeIB;
    rhi::PipelineHandle m_smokePipeline, m_smokePipelineMsaa;
    uint32_t            m_rtMsaaSamples = 1;
    // 贴图四边形
    rhi::BufferHandle   m_quadVB, m_quadIB;
    rhi::TextureHandle  m_quadTex;
    rhi::PipelineHandle m_quadPipeline;
    rhi::UniformBlockHandle m_quadUB;
    // 离屏 RT 回读
    rhi::RenderTargetHandle m_rtTestTarget;
};
