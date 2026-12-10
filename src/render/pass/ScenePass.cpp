//
//  ScenePass.cpp
//  主场景 Pass 实现：阴影 + 地面 + 不透明 + 天空 + 透明 + 选中。
//
#include "ScenePass.h"
#include "render/scene.h"
#include "render/Light.h"
#include "render/RenderSettings.h"
#include "render/camera/camera.h"
#include "render/model/model.h"
#include "render/object/Sky.h"
#include "render/BaseDraw.h"
#include "core/log/LogMacros.h"
#include "color/ColorSpace.h"
#include "core/math/matrix.h"
#include "rhi/IRHIDevice.h"
#include "rhi/IRHICommandList.h"
#include <glm/gtc/type_ptr.hpp>
#include <chrono>
#include <algorithm>
#include <cstdlib>
#include <cstdio>
#include <memory>

namespace {

// 帧性能统计（RHI_FRAME_STATS=1）：细分「剔除+排序」vs「录制」，定位 CPU 瓶颈。
struct FrameStats {
    bool   on = false;
    double cullMs = 0, recordMs = 0;
    size_t draws = 0;
    int    frames = 0;
    void accum(double cull, double record, size_t n) {
        if (!on) return;
        cullMs += cull; recordMs += record; draws += n;
        if (++frames % 60 == 0) {
            ENGINE_LOG_INFO("[STATS] cull+sort=%.2fms record=%.2fms draws=%zu",
                            cullMs / 60.0, recordMs / 60.0, draws / 60);
            cullMs = recordMs = 0.0; draws = 0;
        }
    }
};
FrameStats g_stats;

// V3-18：光空间矩阵 → Vulkan 深度约定（Reversed-Z：近=1、远=0）。
// 阴影贴图按这个矩阵写入，采样比较时按同一约定。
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

Matrix ScenePass::shadowLightVP() const {
    return correctedLightVP();
}

// ---- 主入口：录制一帧主场景 ----
void ScenePass::record(rhi::IRHICommandList* cmd, rhi::IRHIDevice* device,
                       Scene* scene, RenderSettings* settings) {
    if (!cmd || !device || !scene || !settings) return;

    // 首个场景 pass：清颜色+深度；后续 pass：load 保留
    rhi::RenderPassDesc rpClear;
    rpClear.clearColor = true;
    rpClear.clearDepth = true;
    rpClear.clearColorValue[0] = color::srgbToLinear(0.2f);
    rpClear.clearColorValue[1] = color::srgbToLinear(0.3f);
    rpClear.clearColorValue[2] = color::srgbToLinear(0.3f);
    rpClear.clearColorValue[3] = 1.0f;
    rhi::RenderPassDesc rpLoad;
    rpLoad.clearColor = false;
    rpLoad.clearDepth = false;

    static bool emptyScene = (std::getenv("RHI_EMPTY") != nullptr);   // 调试开关：仅清屏+UI
    static bool once = false;
    if (!once) { once = true; ENGINE_LOG_ERROR("[SCENE] emptyScene=%d objs=%zu", emptyScene ? 1 : 0, scene->GetObjs().size()); }

    if (!emptyScene) {
        if (auto cam = scene->GetActiveCamera()) {
            drawSceneViews(cmd, device, scene, settings, cam, rpClear, rpLoad);
        }
    }
}

// ---- 多视口：RHI_VIEWPORTS=2 左右 / 4 四分，逐 tile 重绘 ----
void ScenePass::drawSceneViews(rhi::IRHICommandList* cmd, rhi::IRHIDevice* device, Scene* scene,
                               RenderSettings* settings, const std::shared_ptr<Camera>& cam,
                               const rhi::RenderPassDesc& rpClear, const rhi::RenderPassDesc& rpLoad) {
    static int multiView = [] {
        const char* e = std::getenv("RHI_VIEWPORTS");
        return e ? std::atoi(e) : 1;
    }();
    const auto fb = device->framebufferSize();
    const int fw = static_cast<int>(fb.width), fh = static_cast<int>(fb.height);

    if (multiView <= 1 || fw <= 0 || fh <= 0) {
        drawSceneTile(cmd, device, scene, settings, cam, cam->GetVPMatrix(), rpClear, rpLoad, /*allowMt=*/true);
        return;
    }

    const int cols = 2;                       // 2=左右分屏，4=2×2
    const int rows = (multiView == 2) ? 1 : 2;
    const int tw = fw / cols, th = fh / rows;
    const auto vpCams = scene->getViewportCameras();
    for (int r = 0; r < rows; ++r) {
        for (int c = 0; c < cols; ++c) {
            const int tx = c * tw, ty = r * th;
            // 每 tile 独立相机：tile 0 = 主相机，tile i>0 依次用 viewport 相机
            std::shared_ptr<Camera> tileCam = cam;
            const int idx = r * cols + c;
            if (idx > 0 && !vpCams.empty()) {
                tileCam = vpCams[(idx - 1) % vpCams.size()];
            }
            tileCam->setViewport(tw, th);
            const Matrix tileVP = tileCam->GetVPMatrix();
            cmd->setViewport(static_cast<float>(tx), static_cast<float>(ty + th),
                             static_cast<float>(tw), -static_cast<float>(th));
            cmd->setScissor(tx, ty, tw, th);
            drawSceneTile(cmd, device, scene, settings, tileCam, tileVP, rpClear, rpLoad, /*allowMt=*/false);
        }
    }
    cmd->setViewport(0, static_cast<float>(fh), static_cast<float>(fw), -static_cast<float>(fh));
    cmd->setScissor(0, 0, fw, fh);
}

// ---- 单个 tile 的场景内容：剔除+排序 → 分透明/不透明 → 单线程或多线程拆批 ----
void ScenePass::drawSceneTile(rhi::IRHICommandList* cmd, rhi::IRHIDevice* device, Scene* scene,
                              RenderSettings* settings, const std::shared_ptr<Camera>& tileCam,
                              const Matrix& tileVP, const rhi::RenderPassDesc& rpClear,
                              const rhi::RenderPassDesc& rpLoad, bool allowMt) {
    g_stats.on = (std::getenv("RHI_FRAME_STATS") != nullptr);
    const auto tCull0 = std::chrono::high_resolution_clock::now();

    // D3：透明排序 + E3：视锥剔除——按 tile 相机计算（各 tile 可见集不同）
    const auto drawList = scene->getSortedDrawList(tileCam->getPossition(), tileVP.buffer());
    const auto tCull1 = std::chrono::high_resolution_clock::now();

    // D3/D4 顺序契约：不透明 → 天空盒 → overlay/透明（透明/overlay 不写深度）
    std::vector<std::shared_ptr<BaseDraw>> opaque, transparent;
    for (auto& obj : drawList) {
        if (Scene::isTransparentDraw(obj) || obj->isOverlayDraw())
            transparent.push_back(obj);
        else
            opaque.push_back(obj);
    }

    static const int mtThreads = [] {
        const char* e = std::getenv("RHI_MT");
        return e ? std::atoi(e) : 0;
    }();
    if (mtThreads > 1 && opaque.size() > 64 && allowMt
        && device->backend() == rhi::Backend::Vulkan) {
        drawSceneMultiThreaded(cmd, device, scene, settings, tileCam, tileVP, opaque, transparent, drawList, rpClear, rpLoad);
    } else {
        drawShadowPass(cmd, device, scene, *settings);
        cmd->beginRenderPass(rpClear);
        cmd->pushDebugLabel("RhiScene");
        drawGround(cmd, tileVP, *settings);
        for (auto& obj : opaque) obj->draw(cmd, tileVP);
        drawSceneTail(cmd, scene, settings, tileCam, tileVP, transparent, drawList);
        cmd->endRenderPass();
    }

    const auto tRec1 = std::chrono::high_resolution_clock::now();
    g_stats.accum(std::chrono::duration<double, std::milli>(tCull1 - tCull0).count(),
                  std::chrono::duration<double, std::milli>(tRec1 - tCull1).count(),
                  drawList.size());
}

// ---- 多线程拆批：阴影 → 附加列表0；不透明 → 附加列表1..N；主列表 → 尾段 ----
void ScenePass::drawSceneMultiThreaded(rhi::IRHICommandList* cmd, rhi::IRHIDevice* device, Scene* scene, RenderSettings* settings,
                                       const std::shared_ptr<Camera>& tileCam, const Matrix& tileVP,
                                       const std::vector<std::shared_ptr<BaseDraw>>& opaque,
                                       const std::vector<std::shared_ptr<BaseDraw>>& transparent,
                                       const std::vector<std::shared_ptr<BaseDraw>>& drawList,
                                       const rhi::RenderPassDesc& rpClear, const rhi::RenderPassDesc& rpLoad) {
    static const bool mtStats = (std::getenv("RHI_MT_STATS") != nullptr);
    static const int mtThreads = [] {
        const char* e = std::getenv("RHI_MT");
        return e ? std::atoi(e) : 0;
    }();
    const auto tMT0 = std::chrono::high_resolution_clock::now();
    ensureSecondaryLists(device, mtThreads + 1);   // +1 = 阴影 pass 列表
    drawShadowPass(m_secondaryLists[0], device, scene, *settings);

    const size_t n = opaque.size();
    const size_t perBatch = (n + mtThreads - 1) / mtThreads;

    // 批 0（附加列表 1）：begin(clear) + 地面 + 批0 + end
    std::vector<double> mtBatchMs(mtThreads + 1, 0.0);
    {
        rhi::IRHICommandList* list = m_secondaryLists[1];
        const auto tb0 = std::chrono::high_resolution_clock::now();
        list->beginRenderPass(rpClear);
        drawGround(list, tileVP, *settings);
        for (size_t i = 0; i < std::min(perBatch, n); ++i)
            opaque[i]->draw(list, tileVP);
        list->endRenderPass();
        mtBatchMs[1] = std::chrono::duration<double, std::milli>(
            std::chrono::high_resolution_clock::now() - tb0).count();
    }
    // 批 1..N-1（附加列表 2..N）：begin(load) + 批 + end（线程池）
    if (!m_threadPool || m_threadPool->threadCount() < mtThreads - 1) {
        m_threadPool = std::make_unique<ThreadPool>(mtThreads - 1);
    }
    for (int b = 1; b < mtThreads; ++b) {
        const size_t s = b * perBatch;
        const size_t e = std::min(s + perBatch, n);
        if (s >= e) continue;
        rhi::IRHICommandList* list = m_secondaryLists[b + 1];
        m_threadPool->submit([&mtBatchMs, b, list, &opaque, s, e, tileVP, &rpLoad]() {
            const auto tb = std::chrono::high_resolution_clock::now();
            list->beginRenderPass(rpLoad);
            for (size_t i = s; i < e; ++i) opaque[i]->draw(list, tileVP);
            list->endRenderPass();
            mtBatchMs[b + 1] = std::chrono::duration<double, std::milli>(
                std::chrono::high_resolution_clock::now() - tb).count();
        });
    }
    m_threadPool->waitAll();
    const auto tWait = std::chrono::high_resolution_clock::now();

    cmd->beginRenderPass(rpLoad);
    cmd->pushDebugLabel("RhiScene");
    drawSceneTail(cmd, scene, settings, tileCam, tileVP, transparent, drawList);
    cmd->endRenderPass();

    if (mtStats) {
        const auto tEnd = std::chrono::high_resolution_clock::now();
        static int mtFrames = 0;
        static double acc[5] = {};
        acc[0] += std::chrono::duration<double, std::milli>(tWait - tMT0).count();
        acc[1] += std::chrono::duration<double, std::milli>(tEnd - tWait).count();
        if (++mtFrames % 60 == 0) {
            char line[256]; int off = 0;
            off += std::snprintf(line + off, sizeof(line) - off,
                                 "[MTSTAT] submitWait=%.2fms mainTail=%.2fms batches=[",
                                 acc[0] / 60.0, acc[1] / 60.0);
            for (int b = 1; b <= mtThreads && off < (int)sizeof(line) - 16; ++b)
                off += std::snprintf(line + off, sizeof(line) - off, " %.2f", mtBatchMs[b]);
            ENGINE_LOG_INFO("%s ]", line);
            acc[0] = acc[1] = 0;
        }
    }
}

// ---- 场景尾段：天空盒 + 透明 + 选中叠加层（调用前 render pass 已开启）----
void ScenePass::drawSceneTail(rhi::IRHICommandList* cmd, Scene* scene, RenderSettings* settings,
                              const std::shared_ptr<Camera>& tileCam, const Matrix& tileVP,
                              const std::vector<std::shared_ptr<BaseDraw>>& transparent,
                              const std::vector<std::shared_ptr<BaseDraw>>& drawList) {
    if (settings->drawSkyPass) {
        if (auto sky = scene->GetSkyBox())
            sky->drawSky(cmd, tileCam->GetViewMatrix(), tileCam->GetProjectMatrix());
    }
    for (auto& obj : transparent) obj->draw(cmd, tileVP);
    if (settings->selectedId != 0 && settings->selectionStyle >= 1) {
        for (auto& obj : drawList) {
            if (obj->GetID() != settings->selectedId) continue;
            if (auto model = std::dynamic_pointer_cast<Model>(obj))
                model->drawSelection(cmd, tileVP, settings->selectionStyle);
            break;
        }
    }
}

// ---- 阴影子 pass（纯深度 1024²）----
void ScenePass::drawShadowPass(rhi::IRHICommandList* cmd, rhi::IRHIDevice* device, Scene* scene, const RenderSettings& settings) {
    if (!settings.drawShadowPass || !cmd || !scene) return;
    ensureShadowResources(device);
    if (!m_shadowRT.valid() || !m_shadowPipeline.valid()) return;

    rhi::RenderPassDesc sp;
    sp.renderTarget = m_shadowRT;
    sp.clearColor   = false;   // 纯深度目标无颜色附件
    sp.clearDepth   = true;
    cmd->beginRenderPass(sp);
    cmd->pushDebugLabel("Shadow");
    const Matrix lightVP = correctedLightVP();
    uint32_t drawn = 0;
    for (auto& obj : scene->GetObjs()) {
        if (auto model = std::dynamic_pointer_cast<Model>(obj)) {
            if (model->drawShadow(cmd, m_shadowPipeline, lightVP)) ++drawn;
        }
    }
    static bool logged = false;
    if (!logged && drawn > 0) {
        logged = true;
        ENGINE_LOG_INFO("[SHADOW] shadow pass recording %u model(s) into 1024x1024 depth map", drawn);
    }
    cmd->popDebugLabel();
    cmd->endRenderPass();
}

// ---- 地面（阴影接收面，先于其它不透明物体绘制）----
void ScenePass::drawGround(rhi::IRHICommandList* cmd, const Matrix& viewProj, const RenderSettings& settings) {
    if (!m_groundPipeline.valid() || !m_groundVB.valid() || !m_shadowTex.valid()) return;
    if (!settings.drawShadowPass) return;

    cmd->pushDebugLabel("ShadowGround");
    cmd->bindPipeline(m_groundPipeline);
    glm::mat4 vp = Matrix::toMatrix(viewProj);
    cmd->setUniform("uViewProj", rhi::UniformValue::fromMat4(glm::value_ptr(vp)));
    glm::mat4 lm = Matrix::toMatrix(correctedLightVP());
    cmd->setUniform("uLightMat", rhi::UniformValue::fromMat4(glm::value_ptr(lm)));
    cmd->bindTexture(m_shadowTex, 4, "uShadowMap");
    cmd->bindVertexBuffer(m_groundVB);
    cmd->draw(6);
    cmd->popDebugLabel();
}

// ---- 惰性创建阴影 + 地面资源 ----
void ScenePass::ensureShadowResources(rhi::IRHIDevice* device) {
    if (!device) return;
    if (m_shadowInitTried) return;   // 建过一次就不再重试（着色器缺失属于构建期问题）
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
    m_shadowPipeline = device->createPipeline(sd);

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

    // V3-20：阴影接收面——20x20 地面（世界 y=0），棋盘格 + PCF
    {
        const float half = 20.0f;
        const float gy = -2.0f;   // 相机在 y=0 水平看，地面必须低于相机才可见
        const float verts[] = {
            -half, gy, -half,   half, gy, -half,   half, gy,  half,
            -half, gy, -half,   half, gy,  half,  -half, gy,  half,
        };
        rhi::BufferDesc vbd;
        vbd.size = sizeof(verts);
        vbd.usage = rhi::BUF_VERTEX;
        vbd.initialData = verts;
        m_groundVB = device->createBuffer(vbd);

        rhi::GraphicsPipelineDesc gd;
        gd.shaders = {
            { rhi::ShaderStage::Vertex,   "vert_ground_rhi" },
            { rhi::ShaderStage::Fragment, "frag_ground_rhi" },
        };
        gd.vertexLayout.stride = 3 * sizeof(float);
        gd.vertexLayout.attributes = { { 0, rhi::VertexFormat::Float3, 0, false } };
        gd.primitive = rhi::PrimitiveType::Triangles;
        gd.cull      = rhi::CullMode::None;
        gd.depth     = { true, true };
        m_groundPipeline = device->createPipeline(gd);
        if (!m_groundPipeline.valid()) {
            ENGINE_LOG_ERROR("[SHADOW] ground pipeline create failed");
        }
    }
}

// ---- 惰性创建附加列表（多线程拆批；GL 退化返回主列表，不加入）----
void ScenePass::ensureSecondaryLists(rhi::IRHIDevice* device, int count) {
    while (static_cast<int>(m_secondaryLists.size()) < count) {
        rhi::IRHICommandList* l = device->createCommandList();
        if (!l || l == device->commandList()) break;
        m_secondaryLists.push_back(l);
    }
}
