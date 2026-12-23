//
//  ShadowPass.cpp
//  阴影 Pass 实现：场景渲染到 1024² 纯深度 RT。
//
#include "ShadowPass.h"
#include "render/scene.h"
#include "render/Light.h"
#include "render/RenderSettings.h"
#include "render/model/model.h"
#include "core/log/LogMacros.h"
#include "core/math/matrix.h"
#include "rhi/IRenderDevice.h"
#include "rhi/IDeviceContext.h"
#include <glm/gtc/type_ptr.hpp>

namespace {

// V3-18：光空间矩阵 → Vulkan 深度约定（Reversed-Z：近=1、远=0）。
Matrix correctedLightVP() {
    glm::mat4 m = Matrix::toMatrix(Scene::GetLightVPMatrix());
    for (int c = 0; c < 4; ++c) {
        float* z = &m[c][2];
        const float w = m[c][3];
        *z = 0.5f * (w - *z);
    }
    return Matrix::toMatrix(m);
}

} // namespace

Matrix ShadowPass::shadowLightVP() const {
    return correctedLightVP();
}

// ---- 惰性创建阴影管线 + 深度 RT ----
void ShadowPass::ensureResources(rhi::IRenderDevice* device) {
    if (!device || m_shadowInitTried) return;
    m_shadowInitTried = true;

    rhi::GraphicsPipelineDesc sd;
    sd.shaders = {
        { rhi::ShaderStage::Vertex,   "vert_shadow_rhi" },
        { rhi::ShaderStage::Fragment, "frag_shadow_rhi" },
    };
    sd.vertexLayout.stride = 8 * sizeof(float);
    sd.vertexLayout.instanceStride = sizeof(Matrix);
    sd.vertexLayout.attributes = {
        { 0, rhi::VertexFormat::Float3, 0,  false },
        { 1, rhi::VertexFormat::Float3, 12, false },
        { 2, rhi::VertexFormat::Float2, 24, false },
        { 3, rhi::VertexFormat::Float4, 0,  true },
        { 4, rhi::VertexFormat::Float4, 16, true },
        { 5, rhi::VertexFormat::Float4, 32, true },
        { 6, rhi::VertexFormat::Float4, 48, true },
    };
    sd.primitive = rhi::PrimitiveType::Triangles;
    sd.cull      = rhi::CullMode::Back;
    sd.depth     = { true, true };
    sd.attachment.colorCount  = 0;                 // 纯深度管线
    sd.attachment.depthFormat = rhi::Format::Depth32F;
    m_shadowPipeline = device->createPipelineState(sd);

    rhi::RenderTargetDesc rtd;
    rtd.width  = 1024;
    rtd.height = 1024;
    rtd.hasColor = false;                          // 纯深度目标
    rtd.hasDepth = true;
    rtd.depthFormat = rhi::Format::Depth32F;
    m_shadowRT = device->createRenderTarget(rtd);
    if (!m_shadowRT.valid()) {
        ENGINE_LOG_ERROR("[SHADOW] shadow target create failed");
    } else {
        m_shadowTex = device->renderTargetDepthTexture(m_shadowRT);
        ENGINE_LOG_INFO("[SHADOW] 1024x1024 depth target + depth-only pipeline ready");
    }
}

// ---- 产出本帧阴影深度任务（整体一条，不拆批）----
bool ShadowPass::appendTasks(std::vector<FrameTask>& out,
                             rhi::IRenderDevice* device, Scene* scene,
                             RenderSettings* settings) {
    if (!device || !scene || !settings->drawShadowPass) return true;

    // 首帧惰性资源在主线程预检（P2：避免任务线程并发建资源）
    ensureResources(device);
    if (!m_shadowRT.valid() || !m_shadowPipeline.valid()) return true;

    out.push_back([this, device, scene](rhi::IDeviceContext* list) {
        if (!list) return;
        rhi::RenderPassDesc sp;
        sp.renderTarget = m_shadowRT;
        sp.clearColor   = false;   // 纯深度目标无颜色附件
        sp.clearDepth   = true;
        list->beginRenderPass(sp);
        list->pushDebugLabel("Shadow");
        const Matrix lightVP = correctedLightVP();
        uint32_t drawn = 0;
        for (auto& obj : scene->GetObjs()) {
            if (auto model = std::dynamic_pointer_cast<Model>(obj)) {
                if (model->drawShadow(list, m_shadowPipeline, lightVP)) ++drawn;
            }
        }
        if (!m_loggedOnce && drawn > 0) {
            m_loggedOnce = true;
            ENGINE_LOG_INFO("[SHADOW] shadow pass recording %u model(s) into 1024x1024 depth map", drawn);
        }
        list->popDebugLabel();
        list->endRenderPass();
    });
    return true;
}

// ---- v5：帧图 emit（与 appendTasks 同源；步级常量 = uLightMat）----
void ShadowPass::emitSteps(rhi::FrameGraph& graph, rhi::IRenderDevice* device,
                          Scene* scene, RenderSettings* settings) {
    if (!device || !scene || !settings->drawShadowPass) return;
    ensureResources(device);
    if (!m_shadowRT.valid() || !m_shadowPipeline.valid()) return;

    const uint32_t s = graph.addStep();
    rhi::RenderStep& st = graph.stepMutable(s);
    st.target     = m_shadowRT;
    st.clearDepth = true;          // 纯深度目标（无颜色附件）
    st.writes     = rhi::RB_Shadow;   // 依赖声明：场景步 reads 据此推屏障/layout 转换
    st.allowParallel = false;      // 纯深度 secondary 存在深度微差（待查），串行

    // 步级常量：光空间矩阵（名字不含 Proj/MVP → pack 不做 Reversed-Z 修正，
    // 与 legacy setUniform 路径一致——矩阵在 correctedLightVP 已修正好）
    const Matrix lightVP = correctedLightVP();
    device->packStepUniform(m_shadowPipeline, "uLightMat",
                            rhi::UniformValue::fromMat4(glm::value_ptr(Matrix::toMatrix(lightVP))), st);

    uint32_t drawn = 0;
    for (auto& obj : scene->GetObjs()) {
        if (auto model = std::dynamic_pointer_cast<Model>(obj)) {
            if (model->emitShadowPacket(graph, s, device, m_shadowPipeline, lightVP)) ++drawn;
        }
    }
    if (!m_loggedOnce && drawn > 0) {
        m_loggedOnce = true;
        ENGINE_LOG_INFO("[SHADOW] graph path: %u model(s) into shadow step", drawn);
    }
}
