//
//  RhiTestBench.cpp
//  RHI 验证设施实现（冒烟三角形/贴图四边形/churn/RT 回读）。
//
#include "RhiTestBench.h"
#include "render/RenderSettings.h"
#include "core/log/LogMacros.h"
#include "color/ColorSpace.h"
#include "rhi/IRHIDevice.h"
#include "rhi/IRHICommandList.h"
#include "render/scene.h"
#include "render/model/model.h"
#include "PickPass.h"
#include "fs/FilePathUtil.h"
#include <cstdlib>
#include <cstdio>
#include <vector>
#include <filesystem>

namespace {

struct SmokeVertex {
    float pos[3];
    float col[3];
};
const SmokeVertex kSmokeVertices[3] = {
    {{-0.6f, -0.6f, 0.0f}, {1.0f, 0.2f, 0.2f}},   // 红
    {{ 0.6f, -0.6f, 0.0f}, {0.2f, 1.0f, 0.2f}},   // 绿
    {{ 0.0f,  0.6f, 0.0f}, {0.2f, 0.4f, 1.0f}},   // 蓝
};
const float kIdentityMat4[16] = {
    1, 0, 0, 0,
    0, 1, 0, 0,
    0, 0, 1, 0,
    0, 0, 0, 1,
};

} // namespace

void RhiTestBench::init(rhi::IRHIDevice* device, const RenderSettings& settings) {
    if (!device) return;
    createSmokeTriangle(device, settings);
    createTexturedQuad(device);
    runChurnTest(device, settings);
}

void RhiTestBench::runFrame(rhi::IRHICommandList* cmd, rhi::IRHIDevice* device, const RenderSettings& settings) {
    runRenderTargetReadbackTest(cmd, device, settings);
}

void RhiTestBench::recordOverlay(rhi::IRHICommandList* cmd, const RenderSettings& settings) {
    if (settings.rhiSmokeTriangle) drawSmokeTriangle(cmd);
    if (settings.rhiTexQuad)       drawTexturedQuad(cmd);
}

// ---- 冒烟三角形 ----
void RhiTestBench::createSmokeTriangle(rhi::IRHIDevice* device, const RenderSettings& settings) {
    rhi::GraphicsPipelineDesc pipeDesc;
    pipeDesc.shaders = {
        { rhi::ShaderStage::Vertex,   "vert_rhi_smoke" },
        { rhi::ShaderStage::Fragment, "frag_rhi_smoke" },
    };
    pipeDesc.vertexLayout.stride = sizeof(SmokeVertex);
    pipeDesc.vertexLayout.attributes = {
        { 0, rhi::VertexFormat::Float3, offsetof(SmokeVertex, pos) },
        { 1, rhi::VertexFormat::Float3, offsetof(SmokeVertex, col) },
    };
    pipeDesc.primitive   = rhi::PrimitiveType::Triangles;
    pipeDesc.cull        = rhi::CullMode::None;
    pipeDesc.depth       = { false, false };    // 测试三角形永远置顶
    pipeDesc.blend       = { false };
    m_smokePipeline = device->createPipeline(pipeDesc);

    // MSAA RT 验证：settings.rtMsaaSamples > 1 时再建一条同款 n 采样管线
    if (settings.rtMsaaSamples > 1) {
        rhi::GraphicsPipelineDesc msaaDesc = pipeDesc;
        msaaDesc.attachment.samples = settings.rtMsaaSamples;
        m_smokePipelineMsaa = device->createPipeline(msaaDesc);
        m_rtMsaaSamples = m_smokePipelineMsaa.valid() ? settings.rtMsaaSamples : 1;
        ENGINE_LOG_INFO("[RTTEST] MSAA pipeline samples=%u (%s)",
                        settings.rtMsaaSamples, m_smokePipelineMsaa.valid() ? "ok" : "failed");
    }

    // 顶点色是作者指定的 sRGB 值；sRGB 交换链写回时编码，故先转线性
    SmokeVertex smokeVerts[3];
    for (int i = 0; i < 3; ++i) {
        smokeVerts[i] = kSmokeVertices[i];
        color::srgbToLinear(smokeVerts[i].col, 3);
    }
    rhi::BufferDesc vbDesc;
    vbDesc.size = sizeof(smokeVerts);
    vbDesc.usage = rhi::BUF_VERTEX;
    vbDesc.initialData = smokeVerts;
    m_smokeVB = device->createBuffer(vbDesc);

    static const unsigned int kSmokeIndices[3] = {0, 1, 2};
    rhi::BufferDesc ibDesc;
    ibDesc.size = sizeof(kSmokeIndices);
    ibDesc.usage = rhi::BUF_INDEX;
    ibDesc.initialData = kSmokeIndices;
    m_smokeIB = device->createBuffer(ibDesc);
}

void RhiTestBench::drawSmokeTriangle(rhi::IRHICommandList* cmd) {
    drawSmokeTriangleWith(cmd, m_smokePipeline);
}

void RhiTestBench::drawSmokeTriangleWith(rhi::IRHICommandList* cmd, rhi::PipelineHandle pipeline) {
    if (!cmd || !pipeline.valid() || !m_smokeVB.valid()) return;

    cmd->pushDebugLabel("RHISmokeTriangle");
    cmd->bindPipeline(pipeline);
    cmd->setUniform("uMatrixMVP", rhi::UniformValue::fromMat4(kIdentityMat4));
    cmd->bindVertexBuffer(m_smokeVB);
    if (m_smokeIB.valid()) {
        cmd->bindIndexBuffer(m_smokeIB);
        cmd->drawIndexed(3);
    } else {
        cmd->draw(3);
    }
    cmd->popDebugLabel();
}

// ---- 贴图四边形 ----
void RhiTestBench::createTexturedQuad(rhi::IRHIDevice* device) {
    rhi::GraphicsPipelineDesc pipeDesc;
    pipeDesc.shaders = {
        { rhi::ShaderStage::Vertex,   "vert_rhi_quad" },
        { rhi::ShaderStage::Fragment, "frag_rhi_quad" },
    };
    struct QuadVertex { float pos[3]; float uv[2]; };
    pipeDesc.vertexLayout.stride = sizeof(QuadVertex);
    pipeDesc.vertexLayout.attributes = {
        { 0, rhi::VertexFormat::Float3, offsetof(QuadVertex, pos) },
        { 1, rhi::VertexFormat::Float2, offsetof(QuadVertex, uv) },
    };
    pipeDesc.primitive = rhi::PrimitiveType::Triangles;
    pipeDesc.cull      = rhi::CullMode::None;
    pipeDesc.depth     = { false, false };
    pipeDesc.blend     = { false };
    m_quadPipeline = device->createPipeline(pipeDesc);

    static const QuadVertex kQuadVerts[4] = {
        {{-0.5f, -0.5f, 0.0f}, {0.0f, 0.0f}},
        {{ 0.5f, -0.5f, 0.0f}, {1.0f, 0.0f}},
        {{ 0.5f,  0.5f, 0.0f}, {1.0f, 1.0f}},
        {{-0.5f,  0.5f, 0.0f}, {0.0f, 1.0f}},
    };
    static const unsigned int kQuadIndices[6] = {0, 1, 2, 0, 2, 3};

    rhi::BufferDesc vbDesc;
    vbDesc.size = sizeof(kQuadVerts);
    vbDesc.usage = rhi::BUF_VERTEX;
    vbDesc.initialData = kQuadVerts;
    m_quadVB = device->createBuffer(vbDesc);

    rhi::BufferDesc ibDesc;
    ibDesc.size = sizeof(kQuadIndices);
    ibDesc.usage = rhi::BUF_INDEX;
    ibDesc.initialData = kQuadIndices;
    m_quadIB = device->createBuffer(ibDesc);

    uint8_t purple[4] = {180, 60, 220, 255};
    rhi::TextureDesc texDesc;
    texDesc.width = 1; texDesc.height = 1;
    texDesc.usage = rhi::TEX_SAMPLED;
    texDesc.format = rhi::Format::RGBA8_SRGB;
    texDesc.initialData = purple;
    m_quadTex = device->createTexture(texDesc);

    // 四边形专属 uniform 块：避免 bindTexture 污染上一个模型对象的描述符集
    m_quadUB = device->createUniformBlock(256);
}

void RhiTestBench::drawTexturedQuad(rhi::IRHICommandList* cmd) {
    if (!cmd || !m_quadPipeline.valid() || !m_quadVB.valid() || !m_quadIB.valid() || !m_quadTex.valid()) return;

    cmd->pushDebugLabel("RHITexQuad");
    cmd->bindPipeline(m_quadPipeline);
    cmd->setUniform("uMatrixMVP", rhi::UniformValue::fromMat4(kIdentityMat4));
    cmd->setUniform("uTex", rhi::UniformValue::fromInt(0));
    if (!m_quadUB.valid()) return;
    static const unsigned char zeroBlock[256] = {};
    cmd->setDrawUniforms(m_quadUB, zeroBlock, sizeof(zeroBlock));
    cmd->bindTexture(m_quadTex, 0, "uTex");
    cmd->bindVertexBuffer(m_quadVB);
    cmd->bindIndexBuffer(m_quadIB);
    cmd->drawIndexed(6);
    cmd->popDebugLabel();
}

// ---- churn 压测（RHI_CHURN=<N>）----
void RhiTestBench::runChurnTest(rhi::IRHIDevice* device, const RenderSettings& settings) {
    const int rounds = static_cast<int>(settings.churnRounds);
    if (rounds <= 0) return;
    std::vector<unsigned char> px(64 * 64 * 4, 128);
    for (int i = 0; i < rounds; ++i) {
        if (!device->beginFrame()) break;
        std::vector<rhi::TextureHandle> texs;
        for (int k = 0; k < 8; ++k) {
            rhi::TextureDesc td;
            td.width = 64; td.height = 64;
            td.usage = rhi::TEX_SAMPLED;
            td.initialData = px.data();
            texs.push_back(device->createTexture(td));
        }
        for (auto& t : texs) device->destroyTexture(t);
        device->endFrame();
        device->present();
    }
    device->waitIdle();
    ENGINE_LOG_INFO("[CHURN] %d rounds x 8 textures created+destroyed", rounds);
}

// ---- 离屏 RT 回读验证（RHI_RT_TEST=1，2 阶段状态机）----
void RhiTestBench::runRenderTargetReadbackTest(rhi::IRHICommandList* cmd, rhi::IRHIDevice* device, const RenderSettings& settings) {
    if (!settings.rtTest) return;
    static int stage = 0;

    if (stage == 0) {
        // stage 0：渲染冒烟三角形到 128x128 RT
        rhi::RenderTargetDesc rtd;
        rtd.width  = 128;
        rtd.height = 128;
        rtd.colorFormat = rhi::Format::BGRA8_SRGB;
        rtd.depthFormat = rhi::Format::Depth32F;
        rtd.samples     = m_rtMsaaSamples;
        rtd.hasDepth    = true;
        m_rtTestTarget = device->createRenderTarget(rtd);
        if (!m_rtTestTarget.valid()) {
            ENGINE_LOG_ERROR("[RTTEST] createRenderTarget failed");
            stage = 2;
            return;
        }
        rhi::RenderPassDesc rp;
        rp.renderTarget = m_rtTestTarget;
        rp.clearColor   = true;
        rp.clearDepth   = true;
        rp.clearColorValue[0] = 0.05f;
        rp.clearColorValue[1] = 0.10f;
        rp.clearColorValue[2] = 0.20f;
        rp.clearColorValue[3] = 1.0f;
        cmd->beginRenderPass(rp);
        drawSmokeTriangleWith(cmd, m_rtMsaaSamples > 1 && m_smokePipelineMsaa.valid()
                                       ? m_smokePipelineMsaa : m_smokePipeline);
        cmd->endRenderPass();
        stage = 1;
        return;
    }
    if (stage != 1) return;
    stage = 2;

    std::vector<unsigned char> px(128 * 128 * 4);
    const rhi::TextureHandle colorTex = device->renderTargetColorTexture(m_rtTestTarget);
    const bool ok = device->readbackTexture(colorTex, px.data(), px.size());
    if (!ok) {
        ENGINE_LOG_ERROR("[RTTEST] readbackTexture failed");
    } else {
        const size_t cx  = 128 / 2;
        const size_t cy  = 128 * 3 / 5;
        const size_t row = (device->backend() == rhi::Backend::Vulkan) ? (127 - cy) : cy;
        const size_t off    = (row * 128 + cx) * 4;
        const size_t corner = 0;
        ENGINE_LOG_INFO("[RTTEST] center bytes = %d,%d,%d,%d (BGRA, expect ~213,141,122,255)",
                        px[off], px[off+1], px[off+2], px[off+3]);
        ENGINE_LOG_INFO("[RTTEST] corner bytes = %d,%d,%d,%d (BGRA, expect ~124,89,63,255)",
                        px[corner], px[corner+1], px[corner+2], px[corner+3]);
        std::error_code ec;
        auto tmpDir = std::filesystem::temp_directory_path(ec);
        if (ec) tmpDir = ".";
        const char* tag = (device->backend() == rhi::Backend::Vulkan) ? "vk" : "gl";
        FILE* fp = engine::fs::openWrite(tmpDir / (std::string("frame_rt_") + tag + ".ppm"));
        if (fp) {
            std::fprintf(fp, "P6\n128 128\n255\n");
            for (int y = 0; y < 128; ++y) {
                for (int x = 0; x < 128; ++x) {
                    const size_t i = (static_cast<size_t>(y) * 128 + x) * 4;
                    std::fwrite(&px[i], 1, 3, fp);
                }
            }
            std::fclose(fp);
            ENGINE_LOG_INFO("[RTTEST] frame written: frame_rt_%s.ppm", tag);
        }
    }
    device->destroyRenderTarget(m_rtTestTarget);
    m_rtTestTarget = rhi::RenderTargetHandle{};
    ENGINE_LOG_INFO("[RTTEST] done");
}

void RhiTestBench::runAutoTest(Scene* scene, RenderSettings* settings, PickPass* pickPass,
                               uint32_t windowW, uint32_t windowH) {
    if (!settings->autoTest) return;
    static int frame = 0;
    if (++frame == 40) {
        pickPass->requestPick(windowW / 2.0, windowH * 0.45);   // 点默认鸭子（屏幕中间）
        ENGINE_LOG_INFO("[AUTOTEST] 点击鸭子");
    } else if (frame == 44) {
        ENGINE_LOG_INFO("[AUTOTEST] 选中结果 selectedId=%u", settings->selectedId);
    } else if (frame == 46) {
        if (settings->selectedId != 0 && scene) {
            for (auto& obj : scene->GetObjs()) {
                auto model = std::dynamic_pointer_cast<Model>(obj);
                if (model && model->GetID() == settings->selectedId) {
                    const std::string base = settings->assetRoot + "/res/textures/pbr/Bamboo001C_1K-JPG";
                    model->setPbrTexture("albedo",     base + "_Color.jpg");
                    model->setPbrTexture("normal",     base + "_NormalGL.jpg");
                    model->setPbrTexture("metalrough", base + "_MetalRough.jpg");
                    model->setPbrTexture("ao",         base + "_AmbientOcclusion.jpg");
                    model->setMetallic(1.0f);
                    model->setRoughness(1.0f);
                    ENGINE_LOG_INFO("[AUTOTEST] 换材质(竹子)完成 id=%u", settings->selectedId);
                    break;
                }
            }
        }
    } else if (frame == 50) {
        pickPass->requestPick(windowW * 0.97, windowH * 0.05);   // 点空白（右上角天空）
        ENGINE_LOG_INFO("[AUTOTEST] 点击空白");
    } else if (frame == 54) {
        ENGINE_LOG_INFO("[AUTOTEST] 取消选中结果 selectedId=%u（应=0）", settings->selectedId);
    }
}
