//
//  ScenePass.cpp
//  主场景 Pass 实现：阴影 + 地面 + 不透明 + 天空 + 透明 + 选中。
//
#include "ScenePass.h"
#include "ShadowPass.h"
#include "render/scene.h"
#include "render/RenderSettings.h"
#include "render/camera/camera.h"
#include "render/model/model.h"
#include "render/object/Sky.h"
#include "render/BaseDraw.h"
#include "core/log/LogMacros.h"
#include "core/threadPool.h"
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

// 帧性能统计（settings.frameStats）：细分「剔除+排序」vs「录制」，定位 CPU 瓶颈。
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

} // namespace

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

    const bool emptyScene = settings->emptyScene;   // 调试开关：仅清屏+UI
    static bool once = false;
    if (!once) { once = true; ENGINE_LOG_ERROR("[SCENE] emptyScene=%d objs=%zu", emptyScene ? 1 : 0, scene->GetObjs().size()); }

    if (!emptyScene) {
        if (auto cam = scene->GetActiveCamera()) {
            drawSceneViews(cmd, device, scene, settings, cam, rpClear, rpLoad);
        }
    }
}

// ---- 多视口：settings.viewportCount 2 左右 / 4 四分，逐 tile 重绘 ----
void ScenePass::drawSceneViews(rhi::IRHICommandList* cmd, rhi::IRHIDevice* device, Scene* scene,
                               RenderSettings* settings, const std::shared_ptr<Camera>& cam,
                               const rhi::RenderPassDesc& rpClear, const rhi::RenderPassDesc& rpLoad) {
    const uint32_t multiView = settings->viewportCount;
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
    g_stats.on = settings->frameStats;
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

    const int mtThreads = settings->mtThreads;
    // M1：门禁按总对象数——X-ray 模式全场景透明也要能拆批。
    // m_threadPool 必须非空：线程池没注入时走串行分支，不能进 MT 路径（否则整帧不画）
    if (mtThreads > 1 && m_threadPool && allowMt
        && device->backend() == rhi::Backend::Vulkan
        && opaque.size() + transparent.size() > 64) {
        drawSceneMultiThreaded(cmd, device, scene, settings, tileCam, tileVP, opaque, transparent, drawList, rpClear, rpLoad);
    } else {
        m_shadowPass->record(cmd, device, scene, settings);
        cmd->beginRenderPass(rpClear);
        cmd->pushDebugLabel("RhiScene");
        drawGround(cmd, device, tileVP, *settings);
        for (auto& obj : opaque) obj->draw(cmd, tileVP);
        drawSceneTail(cmd, scene, settings, tileCam, tileVP, transparent, drawList);
        cmd->endRenderPass();
    }

    const auto tRec1 = std::chrono::high_resolution_clock::now();
    g_stats.accum(std::chrono::duration<double, std::milli>(tCull1 - tCull0).count(),
                  std::chrono::duration<double, std::milli>(tRec1 - tCull1).count(),
                  drawList.size());
}

// ---- 多线程拆批 ----
// 列表布局：[0..opChunks-1] = 不透明块 | 其后 = 透明块
// 一个列表只承载「一块」的工作：块 0 的列表开头顺带录阴影深度，最后一块的列表末尾顺带录天空盒。
// 这样「组数 == 列表数」，不额外开列表；提交顺序 = 创建顺序，顺序与串行一致。
// 主线程认领块 0（带清屏 + 地面 + 阴影），其余块交线程池；主线程不空等。
void ScenePass::drawSceneMultiThreaded(rhi::IRHICommandList* cmd, rhi::IRHIDevice* device, Scene* scene, RenderSettings* settings,
                                       const std::shared_ptr<Camera>& tileCam, const Matrix& tileVP,
                                       const std::vector<std::shared_ptr<BaseDraw>>& opaque,
                                       const std::vector<std::shared_ptr<BaseDraw>>& transparent,
                                       const std::vector<std::shared_ptr<BaseDraw>>& drawList,
                                       const rhi::RenderPassDesc& rpClear, const rhi::RenderPassDesc& rpLoad) {
    if (!m_threadPool) return;   // 门禁已保证非空（防御）

    const bool mtStats = settings->mtStats;
    const int mtThreads = settings->mtThreads;
    constexpr int kChunksPerThread = 2;   // 每线程切块数：细粒度 → 池子动态领取，负载均衡

    // 块数：线程数×2，但不超过对象数（小场景不白建空列表）
    const int opChunks = std::min<int>(mtThreads * kChunksPerThread,
                                       std::max<int>(1, static_cast<int>(opaque.size())));
    const bool trSplit = transparent.size() > 64;   // 透明量大才拆，小量整段一块
    const int trChunks = transparent.empty() ? 0
                        : (trSplit ? mtThreads * kChunksPerThread : 1);

    const auto tMT0 = std::chrono::high_resolution_clock::now();

    const int trBase = opChunks;                       // 透明块紧接在不透明块之后
    device->ensureWorkCommandLists(trBase + trChunks);

    std::vector<double> mtBatchMs(trBase + trChunks, 0.0);

    // 录一个块：开头（可选）阴影 Pass → 场景 Pass（可含清屏/地面）→ 末尾（可选）天空盒
    auto recordChunk = [&](rhi::IRHICommandList* list, int statIdx, size_t sIdx, size_t eIdx,
                           const std::vector<std::shared_ptr<BaseDraw>>& objs,
                           bool clear, bool ground, bool shadow, bool sky) {
        const auto tb = std::chrono::high_resolution_clock::now();
        if (shadow) m_shadowPass->record(list, device, scene, settings);   // 深度图先画
        list->beginRenderPass(clear ? rpClear : rpLoad);
        if (ground) drawGround(list, device, tileVP, *settings);
        for (size_t i = sIdx; i < eIdx; ++i) objs[i]->draw(list, tileVP);
        list->endRenderPass();
        if (sky) {
            if (settings->drawSkyPass) {
                if (auto skyBox = scene->GetSkyBox()) {
                    list->beginRenderPass(rpLoad);
                    skyBox->drawSky(list, tileCam->GetViewMatrix(), tileCam->GetProjectMatrix());
                    list->endRenderPass();
                }
            }
        }
        mtBatchMs[statIdx] = std::chrono::duration<double, std::milli>(
            std::chrono::high_resolution_clock::now() - tb).count();
    };

    // 相位录制：块 ck → 列表 listBase+ck；块 0 由主线程直接录（不空等），其余交池子
    auto recordPhase = [&](int listBase, const std::vector<std::shared_ptr<BaseDraw>>& objs,
                           int chunkCount, bool clearFirst, bool ground, bool shadow, bool sky) {
        const size_t n = objs.size();
        const size_t per = (n + chunkCount - 1) / chunkCount;
        for (int ck = 0; ck < chunkCount; ++ck) {
            const size_t sIdx = static_cast<size_t>(ck) * per;
            const size_t eIdx = std::min(sIdx + per, n);
            const bool prelude = (ck == 0) && ground;   // 块 0 即使没对象也要录清屏/地面
            if (sIdx >= eIdx && !prelude) continue;
            rhi::IRHICommandList* list = device->workCommandList(listBase + ck);
            const bool clear = clearFirst && ck == 0;
            const bool doShadow = shadow && ck == 0;                 // 阴影并入第一块
            const bool doSky    = sky && ck == chunkCount - 1;       // 天空并入最后一块
            if (ck == 0) {
                recordChunk(list, listBase + ck, sIdx, eIdx, objs, clear, ground, doShadow, doSky);
            } else {
                m_threadPool->submit([&recordChunk, &objs, list, listBase, ck, sIdx, eIdx, clear, ground, doShadow, doSky] {
                    recordChunk(list, listBase + ck, sIdx, eIdx, objs, clear, ground, doShadow, doSky);
                });
            }
        }
    };

    // 波 1：不透明（块 0 = 阴影 + 清屏 + 地面；最后一块末尾带天空盒），主线程亲录块 0
    recordPhase(0, opaque, opChunks, /*clearFirst=*/true, /*ground=*/true,
                /*shadow=*/true, /*sky=*/true);
    m_threadPool->waitAll();
    const auto tWait1 = std::chrono::high_resolution_clock::now();

    // 波 2：透明——无论多少都录；量大才拆成多块（深度 LOAD、不写深度）
    if (trChunks > 0) {
        recordPhase(trBase, transparent, trChunks, /*clearFirst=*/false, /*ground=*/false,
                    /*shadow=*/false, /*sky=*/false);
    }

    // 主列表（提交最后 = 全局最后执行）：选中叠加层
    cmd->beginRenderPass(rpLoad);
    drawSelectionOverlay(cmd, scene, settings, tileVP, drawList);
    cmd->endRenderPass();

    m_threadPool->waitAll();
    const auto tWait = std::chrono::high_resolution_clock::now();

    if (mtStats) {
        static int mtFrames = 0;
        static double acc[6] = {};
        acc[0] += std::chrono::duration<double, std::milli>(tWait1 - tMT0).count();
        acc[1] += std::chrono::duration<double, std::milli>(tWait - tWait1).count();
        acc[2] += std::chrono::duration<double, std::milli>(tWait - tMT0).count();
        if (++mtFrames % 60 == 0) {
            char line[320]; int off = 0;
            off += std::snprintf(line + off, sizeof(line) - off,
                                 "[MTSTAT] wave1=%.2fms wave2=%.2fms total=%.2fms chunks=[",
                                 acc[0] / 60.0, acc[1] / 60.0, acc[2] / 60.0);
            for (size_t i = 1; i < mtBatchMs.size() && off < (int)sizeof(line) - 16; ++i)
                if (mtBatchMs[i] > 0.0)
                    off += std::snprintf(line + off, sizeof(line) - off, " %.2f", mtBatchMs[i]);
            ENGINE_LOG_INFO("%s ]", line);
            acc[0] = acc[1] = acc[2] = 0;
        }
    }
}

// ---- 场景尾段（单线程路径）：天空盒 + 透明 + 选中叠加层 ----
void ScenePass::drawSceneTail(rhi::IRHICommandList* cmd, Scene* scene, RenderSettings* settings,
                              const std::shared_ptr<Camera>& tileCam, const Matrix& tileVP,
                              const std::vector<std::shared_ptr<BaseDraw>>& transparent,
                              const std::vector<std::shared_ptr<BaseDraw>>& drawList) {
    if (settings->drawSkyPass) {
        if (auto sky = scene->GetSkyBox())
            sky->drawSky(cmd, tileCam->GetViewMatrix(), tileCam->GetProjectMatrix());
    }
    for (auto& obj : transparent) obj->draw(cmd, tileVP);
    drawSelectionOverlay(cmd, scene, settings, tileVP, drawList);
}

// ---- 选中叠加层（描边/线框；透明之后全局最后）----
void ScenePass::drawSelectionOverlay(rhi::IRHICommandList* cmd, Scene* scene, RenderSettings* settings,
                                     const Matrix& tileVP,
                                     const std::vector<std::shared_ptr<BaseDraw>>& drawList) {
    if (settings->selectedId != 0 && settings->selectionStyle >= 1) {
        for (auto& obj : drawList) {
            if (obj->GetID() != settings->selectedId) continue;
            if (auto model = std::dynamic_pointer_cast<Model>(obj))
                model->drawSelection(cmd, tileVP, settings->selectionStyle);
            break;
        }
    }
}



// ---- 地面（阴影接收面，先于其它不透明物体绘制）----
void ScenePass::drawGround(rhi::IRHICommandList* cmd, rhi::IRHIDevice* device,
                           const Matrix& viewProj, const RenderSettings& settings) {
    ensureGroundResources(device);
    if (!m_shadowPass || !m_groundPipeline.valid() || !m_groundVB.valid()
        || !m_shadowPass->shadowTexture().valid()) return;
    if (!settings.drawShadowPass) return;

    cmd->pushDebugLabel("ShadowGround");
    cmd->bindPipeline(m_groundPipeline);
    glm::mat4 vp = Matrix::toMatrix(viewProj);
    cmd->setUniform("uViewProj", rhi::UniformValue::fromMat4(glm::value_ptr(vp)));
    glm::mat4 lm = Matrix::toMatrix(m_shadowPass->shadowLightVP());
    cmd->setUniform("uLightMat", rhi::UniformValue::fromMat4(glm::value_ptr(lm)));
    cmd->bindTexture(m_shadowPass->shadowTexture(), 4, "uShadowMap");
    cmd->bindVertexBuffer(m_groundVB);
    cmd->draw(6);
    cmd->popDebugLabel();
}

// ---- 惰性创建地面（阴影接收面）----
void ScenePass::ensureGroundResources(rhi::IRHIDevice* device) {
    if (m_groundPipeline.valid() && m_groundVB.valid()) return;
    if (!device) return;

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
