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
                       Scene* scene, RenderSettings* settings, ThreadPool* pool) {
    if (!cmd || !device || !scene || !settings) return;

    // 首个场景 pass：清颜色+深度；后续 pass：load 保留。
    // firstSwapchainUse：清屏+地面任务是本帧任务顺序上第一个 swapchain pass，
    // PRESENT→COLOR 获取转换由它独占记录（多线程并发录制下不能靠共享状态抢）。
    rhi::RenderPassDesc rpClear;
    rpClear.clearColor = true;
    rpClear.clearDepth = true;
    rpClear.firstSwapchainUse = true;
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
            drawSceneViews(cmd, device, scene, settings, cam, rpClear, rpLoad, pool);
        }
    }
}

// ---- 多视口：settings.viewportCount 2 左右 / 4 四分，逐 tile 重绘 ----
void ScenePass::drawSceneViews(rhi::IRHICommandList* cmd, rhi::IRHIDevice* device, Scene* scene,
                               RenderSettings* settings, const std::shared_ptr<Camera>& cam,
                               const rhi::RenderPassDesc& rpClear, const rhi::RenderPassDesc& rpLoad,
                               ThreadPool* pool) {
    const uint32_t multiView = settings->viewportCount;
    const auto fb = device->framebufferSize();
    const int fw = static_cast<int>(fb.width), fh = static_cast<int>(fb.height);

    if (multiView <= 1 || fw <= 0 || fh <= 0) {
        drawSceneTile(cmd, device, scene, settings, cam, cam->GetVPMatrix(), rpClear, rpLoad, pool);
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
            drawSceneTile(cmd, device, scene, settings, tileCam, tileVP, rpClear, rpLoad, /*pool=*/nullptr);
        }
    }
    cmd->setViewport(0, static_cast<float>(fh), static_cast<float>(fw), -static_cast<float>(fh));
    cmd->setScissor(0, 0, fw, fh);
}

// ---- 单个 tile：剔除+排序 → 建任务 → 分发（串行内联 / 线程池并行）----
// 任务列表（顺序 = 执行顺序；VK 同一次 submit 内命令缓冲按提交顺序执行）：
//   ①阴影深度 ②清屏+地面 ③不透明块×k ④天空 ⑤透明块×m ⑥选中叠加
// 所有绘制同等对待：阴影/地面/天空/叠加都是普通任务，块是纯区间，无特殊标志；
// 串行与并行走同一份列表——串行逐个内联录主命令列表，并行全部交池子。
void ScenePass::drawSceneTile(rhi::IRHICommandList* cmd, rhi::IRHIDevice* device, Scene* scene,
                              RenderSettings* settings, const std::shared_ptr<Camera>& tileCam,
                              const Matrix& tileVP, const rhi::RenderPassDesc& rpClear,
                              const rhi::RenderPassDesc& rpLoad, ThreadPool* pool) {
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

    // M1：门禁按总对象数——X-ray 模式全场景透明也要能拆批。pool 非空即 mtThreads>1。
    const bool mt = pool
        && device->backend() == rhi::Backend::Vulkan
        && opaque.size() + transparent.size() > 64;
    const int workers = mt ? settings->mtThreads : 1;   // 并行 = 池的全部工作线程（主线程只提交+等待）

    const bool mtStats = settings->mtStats;
    std::vector<SceneTask> tasks;
    std::vector<double>    chunkMs;   // 逐任务耗时（池线程各写各的槽；mtStats 才计时）

    // 计时包装：mtStats 开启时把任务耗时写进 slot 槽
    auto timed = [mtStats, &chunkMs](int slot, SceneTask t) -> SceneTask {
        if (!mtStats) return t;
        return [t, slot, &chunkMs](rhi::IRHICommandList* list) {
            const auto b = std::chrono::high_resolution_clock::now();
            t(list);
            chunkMs[slot] = std::chrono::duration<double, std::milli>(
                std::chrono::high_resolution_clock::now() - b).count();
        };
    };

    int slot = 0;
    // ① 阴影深度（drawShadowPass 关闭时内部空转）
    tasks.push_back(timed(slot++, [this, device, scene, settings](rhi::IRHICommandList* list) {
        m_shadowPass->record(list, device, scene, settings);
    }));
    // ② 清屏 + 地面：帧内唯一一次 clear 随地面任务走（地面被关时仅清屏）
    tasks.push_back(timed(slot++, [this, device, tileVP, rpClear, settings](rhi::IRHICommandList* list) {
        list->beginRenderPass(rpClear);
        drawGround(list, device, tileVP, *settings);
        list->endRenderPass();
    }));

    // ③⑤ 列表切块：并行按 2×线程数切（细粒度 → 池子动态领取，负载均衡），串行整段一块
    auto emitChunks = [&](const std::vector<std::shared_ptr<BaseDraw>>& objs, bool split) {
        const int n = static_cast<int>(objs.size());
        if (n == 0) return;
        const int chunks = split ? std::min(workers * 2, n) : 1;
        const size_t per = (static_cast<size_t>(n) + chunks - 1) / chunks;
        for (int c = 0; c < chunks; ++c) {
            const size_t s = static_cast<size_t>(c) * per;
            const size_t e = std::min(s + per, static_cast<size_t>(n));
            if (s >= e) continue;
            tasks.push_back(timed(slot++, [this, &objs, s, e, tileVP, rpLoad](rhi::IRHICommandList* list) {
                list->beginRenderPass(rpLoad);
                for (size_t i = s; i < e; ++i) objs[i]->draw(list, tileVP);
                list->endRenderPass();
            }));
        }
    };
    emitChunks(opaque, mt);

    // ④ 天空盒（普通任务；排序契约：不透明之后、透明之前）
    if (settings->drawSkyPass) {
        if (auto sky = scene->GetSkyBox()) {
            tasks.push_back(timed(slot++, [sky, tileCam, rpLoad](rhi::IRHICommandList* list) {
                list->beginRenderPass(rpLoad);
                sky->drawSky(list, tileCam->GetViewMatrix(), tileCam->GetProjectMatrix());
                list->endRenderPass();
            }));
        }
    }

    // ⑤ 透明块：量大才拆（小量整段一块）；排序在剔除阶段已完成，列表顺序即绘制顺序
    emitChunks(transparent, mt && transparent.size() > 64);

    // ⑥ 选中叠加：最后一个任务 = 全局最后执行（不再依赖主命令列表兜底）
    tasks.push_back(timed(slot++, [this, scene, settings, tileVP, rpLoad, &drawList](rhi::IRHICommandList* list) {
        list->beginRenderPass(rpLoad);
        drawSelectionOverlay(list, scene, settings, tileVP, drawList);
        list->endRenderPass();
    }));

    chunkMs.assign(tasks.size(), 0.0);
    const auto tRec0 = std::chrono::high_resolution_clock::now();

    // 分发：串行 = 主命令列表逐个内联（GL / 关 MT / 多视口 tile）；并行 = 全部交池子，一次等待。
    // 没有"主线程亲录块 0"、没有两个波次：透明排序已算好，列表顺序即绘制顺序。
    if (mt) {
        device->ensureWorkCommandLists(static_cast<int>(tasks.size()));
        for (size_t i = 0; i < tasks.size(); ++i)
            pool->submit([run = tasks[i], list = device->workCommandList(static_cast<int>(i))] {
                run(list);
            });
        pool->waitAll();
    } else {
        for (auto& t : tasks) t(cmd);
    }

    const auto tRec1 = std::chrono::high_resolution_clock::now();
    g_stats.accum(std::chrono::duration<double, std::milli>(tCull1 - tCull0).count(),
                  std::chrono::duration<double, std::milli>(tRec1 - tCull1).count(),
                  drawList.size());

    if (mtStats) {
        static int mtFrames = 0;
        static double accWall = 0;
        accWall += std::chrono::duration<double, std::milli>(tRec1 - tRec0).count();
        if (++mtFrames % 60 == 0) {
            char line[320]; int off = 0;
            off += std::snprintf(line + off, sizeof(line) - off,
                                 "[MTSTAT] wall=%.2fms tasks=%d chunks=[",
                                 accWall / 60.0, static_cast<int>(tasks.size()));
            for (size_t i = 0; i < chunkMs.size() && off < static_cast<int>(sizeof(line)) - 16; ++i)
                if (chunkMs[i] > 0.0)
                    off += std::snprintf(line + off, sizeof(line) - off, " %.2f", chunkMs[i]);
            ENGINE_LOG_INFO("%s ]", line);
            accWall = 0;
        }
    }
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
