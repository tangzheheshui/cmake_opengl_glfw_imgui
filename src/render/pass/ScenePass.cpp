//
//  ScenePass.cpp
//  主场景 Pass 实现：阴影 + 地面 + 不透明 + 天空 + 透明 + 选中。
//
#include "ScenePass.h"
#include "ShadowPass.h"
#include "../RenderSystem.h"   // mainTargetSamples（V3-15 契约：主帧缓冲管线采样数）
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
#include "rhi/IRenderDevice.h"
#include "rhi/IDeviceContext.h"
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

// ---- 产出本帧场景任务（不分发；分发统一在 RenderSystem::dispatchFrameTasks）----
// 任务表（顺序 = 执行顺序；VK 同一次 submit 内命令缓冲按提交顺序执行）：
//   清屏+地面 / 不透明块×k / 天空 / 透明块×m / 选中叠加
// 所有绘制同等对待：地面/天空/叠加都是普通任务，块是纯区间，无特殊标志；
// 串行与并行走同一份列表——串行逐个内联录主命令列表，并行全部交池子。
// 阴影任务由 ShadowPass 产出，拾取/UI 由 renderFrame 组装（同为普通任务）。
bool ScenePass::appendTasks(std::vector<FrameTask>& out,
                            rhi::IRenderDevice* device, Scene* scene,
                            RenderSettings* settings) {
    if (!device || !scene || !settings) return true;

    // 每帧重置统计累积（finishStats 消费）
    m_chunkMs.clear();
    m_cullMs = 0.0;
    m_draws  = 0;

    // 清屏+地面是本帧第一个使用默认渲染目标的段（firstDefaultTargetUse：
    // 获取转换/首段 load 决策由它独占——并发录制下不能靠共享状态抢）。
    rhi::RenderPassDesc rpClear;
    rpClear.clearColor = true;
    rpClear.clearDepth = true;
    rpClear.firstDefaultTargetUse = true;
    rpClear.clearColorValue[0] = color::srgbToLinear(0.2f);
    rpClear.clearColorValue[1] = color::srgbToLinear(0.3f);
    rpClear.clearColorValue[2] = color::srgbToLinear(0.3f);
    rpClear.clearColorValue[3] = 1.0f;
    rhi::RenderPassDesc rpLoad;
    rpLoad.clearColor = false;
    rpLoad.clearDepth = false;

    const bool emptyScene = settings->emptyScene;   // 调试开关：仅清屏+UI
    static bool once = false;
    // 正常状态信息（emptyScene 是调试开关，非错误），仅报一次；ERROR 级别曾污染所有
    // 冒烟扫描的 error 过滤
    if (!once) { once = true; ENGINE_LOG_INFO("[SCENE] emptyScene=%d objs=%zu", emptyScene ? 1 : 0, scene->GetObjs().size()); }

    if (emptyScene) return true;
    if (auto cam = scene->GetActiveCamera())
        return drawSceneViews(out, device, scene, settings, cam, rpClear, rpLoad);
    return true;
}

// ---- 追加任务 + mtStats 耗时槽 ----
void ScenePass::pushTask(std::vector<SceneTask>& out, bool mtStats, SceneTask t) {
    if (!mtStats) { out.push_back(std::move(t)); return; }
    m_chunkMs.push_back(0.0);
    const int slot = static_cast<int>(m_chunkMs.size()) - 1;
    out.push_back([t = std::move(t), slot, this](rhi::IDeviceContext* list) {
        const auto b = std::chrono::high_resolution_clock::now();
        t(list);
        m_chunkMs[slot] = std::chrono::duration<double, std::milli>(
            std::chrono::high_resolution_clock::now() - b).count();
    });
}

// ---- 帧统计收尾（dispatchFrameTasks 之后由 renderFrame 调用一次）----
void ScenePass::finishStats(double recordWallMs) {
    g_stats.accum(m_cullMs, recordWallMs, static_cast<size_t>(m_draws));
    if (m_chunkMs.empty()) return;   // mtStats 关闭时没有槽
    m_accWall += recordWallMs;
    if (++m_mtFrames % 60 == 0) {
        char line[320]; int off = 0;
        off += std::snprintf(line + off, sizeof(line) - off,
                             "[MTSTAT] wall=%.2fms tasks=%zu chunks=[",
                             m_accWall / 60.0, m_chunkMs.size());
        for (size_t i = 0; i < m_chunkMs.size() && off < static_cast<int>(sizeof(line)) - 16; ++i)
            if (m_chunkMs[i] > 0.0)
                off += std::snprintf(line + off, sizeof(line) - off, " %.2f", m_chunkMs[i]);
        ENGINE_LOG_INFO("%s ]", line);
        m_accWall = 0;
    }
}


// ---- 多视口：settings.viewportCount 2 左右 / 4 四分，逐 tile 产出任务 ----
// tile 的 viewport/scissor 是动态状态（不跨命令缓冲）——作为普通任务产出并
// 返回 false 强制整帧串行内联，与旧路径（直接录主列表）逐条等价。
bool ScenePass::drawSceneViews(std::vector<SceneTask>& out, rhi::IRenderDevice* device, Scene* scene,
                               RenderSettings* settings, const std::shared_ptr<Camera>& cam,
                               const rhi::RenderPassDesc& rpClear, const rhi::RenderPassDesc& rpLoad) {
    const uint32_t multiView = settings->viewportCount;
    const auto fb = device->framebufferSize();
    const int fw = static_cast<int>(fb.width), fh = static_cast<int>(fb.height);

    if (multiView <= 1 || fw <= 0 || fh <= 0) {
        drawSceneTile(out, device, scene, settings, cam, cam->GetVPMatrix(), rpClear, rpLoad, true);
        return true;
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
            pushTask(out, settings->mtStats, [tx, ty, tw, th](rhi::IDeviceContext* list) {
                list->setViewport(static_cast<float>(tx), static_cast<float>(ty + th),
                                  static_cast<float>(tw), -static_cast<float>(th));
                list->setScissor(tx, ty, tw, th);
            });
            drawSceneTile(out, device, scene, settings, tileCam, tileVP, rpClear, rpLoad, false);
        }
    }
    pushTask(out, settings->mtStats, [fw, fh](rhi::IDeviceContext* list) {
        list->setViewport(0, static_cast<float>(fh), static_cast<float>(fw), -static_cast<float>(fh));
        list->setScissor(0, 0, fw, fh);
    });
    return false;   // 含 tile 状态任务 → 整帧串行
}


// ---- 单个 tile：剔除+排序 → 产出任务（不分发）----
// 任务列表（顺序 = 执行顺序；VK 同一次 submit 内命令缓冲按提交顺序执行）：
//   清屏+地面 / 不透明块×k / 天空 / 透明块×m / 选中叠加
// 所有绘制同等对待：地面/天空/叠加都是普通任务，块是纯区间，无特殊标志。
void ScenePass::drawSceneTile(std::vector<SceneTask>& out, rhi::IRenderDevice* device, Scene* scene,
                              RenderSettings* settings, const std::shared_ptr<Camera>& tileCam,
                              const Matrix& tileVP, const rhi::RenderPassDesc& rpClear,
                              const rhi::RenderPassDesc& rpLoad, bool allowSplit) {
    g_stats.on = settings->frameStats;
    const auto tCull0 = std::chrono::high_resolution_clock::now();

    // D3：透明排序 + E3：视锥剔除——按 tile 相机计算（各 tile 可见集不同）
    const auto drawList = scene->getSortedDrawList(tileCam->getPossition(), tileVP.buffer());
    const auto tCull1 = std::chrono::high_resolution_clock::now();
    m_cullMs += std::chrono::duration<double, std::milli>(tCull1 - tCull0).count();

    // D3/D4 顺序契约：不透明 → 天空盒 → overlay/透明（透明/overlay 不写深度）
    std::vector<std::shared_ptr<BaseDraw>> opaque, transparent;
    for (auto& obj : drawList) {
        if (Scene::isTransparentDraw(obj) || obj->isOverlayDraw())
            transparent.push_back(obj);
        else
            opaque.push_back(obj);
    }

    // M1：门禁按后端"能力"而不是后端身份——能并行录制才切块。
    // GL 后端 capability 里 maxParallelRecordings=1，这里天然恒整段；
    // 将来接 Metal/D3D12 只要它自报 >1，这里自动生效，无需改渲染层。
    //（settings->mtThreads>1 等价于旧判据 pool 非空——池按需懒建。）
    const int  unitCap = static_cast<int>(device->capabilities().maxParallelRecordings);
    const bool mt = allowSplit
        && settings->mtThreads > 1
        && unitCap > 1
        && opaque.size() + transparent.size() > 64;
    const int workers = mt ? std::min(settings->mtThreads, unitCap) : 1;
    const bool mtStats = settings->mtStats;

    // ① 清屏 + 地面：帧内唯一一次 clear 随地面任务走（地面被关时仅清屏）
    pushTask(out, mtStats, [this, device, tileVP, rpClear, settings](rhi::IDeviceContext* list) {
        list->beginRenderPass(rpClear);
        drawGround(list, device, tileVP, *settings);
        list->endRenderPass();
    });

    // ②③ 列表切块：并行按 2×线程数切（细粒度 → 池子动态领取，负载均衡），串行整段一块
    // 注意：任务在 drawSceneTile 返回后才执行（分发上提了），drawList/objs 必须
    // 按值捕获（shared_ptr 拷贝保活），不能捕引用。
    auto emitChunks = [&](const std::vector<std::shared_ptr<BaseDraw>>& objs, bool split) {
        const int n = static_cast<int>(objs.size());
        if (n == 0) return;
        const int chunks = split ? std::min(workers * 2, n) : 1;
        const size_t per = (static_cast<size_t>(n) + chunks - 1) / chunks;
        for (int c = 0; c < chunks; ++c) {
            const size_t s = static_cast<size_t>(c) * per;
            const size_t e = std::min(s + per, static_cast<size_t>(n));
            if (s >= e) continue;
            pushTask(out, mtStats, [this, objs, s, e, tileVP, rpLoad](rhi::IDeviceContext* list) {
                list->beginRenderPass(rpLoad);
                for (size_t i = s; i < e; ++i) objs[i]->draw(list, tileVP);
                list->endRenderPass();
            });
        }
    };
    emitChunks(opaque, mt);

    // ④ 天空盒（普通任务；排序契约：不透明之后、透明之前）
    if (settings->drawSkyPass) {
        if (auto sky = scene->GetSkyBox()) {
            pushTask(out, mtStats, [sky, tileCam, rpLoad](rhi::IDeviceContext* list) {
                list->beginRenderPass(rpLoad);
                sky->drawSky(list, tileCam->GetViewMatrix(), tileCam->GetProjectMatrix());
                list->endRenderPass();
            });
        }
    }

    // ⑤ 透明块：量大才拆（小量整段一块）；排序在剔除阶段已完成，列表顺序即绘制顺序
    emitChunks(transparent, mt && transparent.size() > 64);

    // ⑥ 选中叠加：最后一个场景任务 = UI 之前全局最后执行（按值捕获保活）
    pushTask(out, mtStats, [this, scene, settings, tileVP, rpLoad, drawList](rhi::IDeviceContext* list) {
        list->beginRenderPass(rpLoad);
        drawSelectionOverlay(list, scene, settings, tileVP, drawList);
        list->endRenderPass();
    });

    m_draws += static_cast<int>(drawList.size());
}


// ---- 选中叠加层（描边/线框；透明之后全局最后）----
void ScenePass::drawSelectionOverlay(rhi::IDeviceContext* cmd, Scene* scene, RenderSettings* settings,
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
void ScenePass::drawGround(rhi::IDeviceContext* cmd, rhi::IRenderDevice* device,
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
void ScenePass::ensureGroundResources(rhi::IRenderDevice* device) {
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
    gd.attachment.samples = RenderSystem::mainTargetSamples(device);   // V3-15 契约
    m_groundPipeline = device->createPipelineState(gd);
    if (!m_groundPipeline.valid()) {
        ENGINE_LOG_ERROR("[SHADOW] ground pipeline create failed");
    }
}

// ================= v5：帧图 emit（与 appendTasks 同源同序；阶段 1 覆盖稳态）=================

// 地面 emit：一个包；uViewProj/uLightMat 皆步级常量（与 drawGround 同值）。
void ScenePass::emitGroundPacket(rhi::DrawList& list, uint32_t tile, rhi::StepSlot slot,
                                rhi::IRenderDevice* device, const Matrix& viewProj,
                                const RenderSettings& settings) {
    ensureGroundResources(device);
    if (!m_groundPipeline.valid() || !m_groundVB.valid()) return;
    // 守卫与 legacy drawGround 一致：地面 = 阴影接收面，阴影 Pass 关/贴图无效则不画
    if (!settings.drawShadowPass || !m_shadowPass || !m_shadowPass->shadowTexture().valid()) return;

    rhi::RenderStep& st = list.stepMutable(tile, slot);
    const glm::mat4 vp = Matrix::toMatrix(viewProj);
    const glm::mat4 lm = Matrix::toMatrix(m_shadowPass->shadowLightVP());
    device->packStepUniform(m_groundPipeline, "uViewProj",
                            rhi::UniformValue::fromMat4(glm::value_ptr(vp)), st);
    device->packStepUniform(m_groundPipeline, "uLightMat",
                            rhi::UniformValue::fromMat4(glm::value_ptr(lm)), st);

    rhi::DrawPacket p{};
    p.pipeline    = m_groundPipeline;
    p.dynTex      = m_shadowPass->shadowTexture();   // 槽 4：阴影贴图
    p.vb          = m_groundVB;
    p.vertexCount = 6;   // 两三角（非索引）
    st.draws.push_back(std::move(p));
}

// 步表（顺序 = 执行序，与 legacy 任务表一致）：
//   ② 清屏+地面 ③ 不透明 ④ 天空 ⑤ 透明（选中叠加/拾取阶段 1 不 emit）
// 返回 false = 存在图路径未覆盖的可绘制物（Line/Text/Image 等）→ 整帧回退闭包。
bool ScenePass::emitSteps(rhi::DrawList& list, rhi::IRenderDevice* device,
                         Scene* scene, RenderSettings* settings,
                         const std::shared_ptr<Camera>& cam) {
    if (!device || !scene || !settings || !cam) return true;
    if (settings->emptyScene) return true;

    const uint32_t tiles = (settings->viewportCount > 1) ? settings->viewportCount : 1;
    list.setTileCount(tiles);
    const auto fbSize = device->framebufferSize();
    const int fw = static_cast<int>(fbSize.width), fh = static_cast<int>(fbSize.height);
    const int cols = 2, rows = (tiles == 2) ? 1 : 2;   // C2：左右分屏 / 2×2 四分屏
    const int tw = fw / cols, th = fh / rows;
    const auto vpCams = scene->getViewportCameras();

    // 剔除+排序：多视口每 tile 各自可见集（drawSceneViews 同款）；单视口一次
    auto cullFor = [&](const std::shared_ptr<Camera>& tileCam,
                       std::vector<std::shared_ptr<BaseDraw>>& opaque,
                       std::vector<std::shared_ptr<BaseDraw>>& transparent) {
        const glm::mat4 vp = Matrix::toMatrix(tileCam->GetVPMatrix());
        const auto drawList = scene->getSortedDrawList(tileCam->getPossition(), glm::value_ptr(vp));
        for (auto& obj : drawList) {
            if (Scene::isTransparentDraw(obj) || obj->isOverlayDraw())
                transparent.push_back(obj);
            else
                opaque.push_back(obj);
        }
    };

    // 逐 tile 展开（tile-major：槽序即执行序；tile 步带 StepRect 视口，
    // 多视口恒串行——legacy parallelSafe=false 同语义）
    for (uint32_t t = 0; t < list.tileCount(); ++t) {
        // tile 相机/矩形（tile 0 = 主相机，tile i>0 依次用 viewport 相机）
        std::shared_ptr<Camera> tileCam = cam;
        rhi::StepRect rect{};
        const bool hasRect = tiles > 1;
        if (hasRect) {
            const int rr = static_cast<int>(t) / cols, cc = static_cast<int>(t) % cols;
            rect = rhi::StepRect{ cc * tw, rr * th, tw, th };
            if (t > 0 && !vpCams.empty()) tileCam = vpCams[(t - 1) % vpCams.size()];
            tileCam->setViewport(tw, th);   // 变更投影纵横比（同 legacy；相机为场景所有）
        }
        const Matrix tileVP = tileCam->GetVPMatrix();

        std::vector<std::shared_ptr<BaseDraw>> opaque, transparent;
        cullFor(tileCam, opaque, transparent);
        auto emitList = [&](std::vector<std::shared_ptr<BaseDraw>>& objs, rhi::StepSlot slot) {
            for (auto& obj : objs) {
                if (!obj->emitScenePacket(list, t, slot, device, tileVP, hasRect ? &rect : nullptr)) {
                    return true;   // true = 回退
                }
            }
            return false;
        };

        // ② 清屏 + 地面（每 tile：GL 走 scissor 裁剪清屏，VK 全清——各自与 legacy 对齐）
        {
            rhi::RenderStep& st = list.stepMutable(t, rhi::SS_Ground);
            st.clearColor = true;
            st.clearDepth = true;
            st.clearColorValue[0] = color::srgbToLinear(0.2f);
            st.clearColorValue[1] = color::srgbToLinear(0.3f);
            st.clearColorValue[2] = color::srgbToLinear(0.3f);
            st.clearColorValue[3] = 1.0f;
            if (hasRect) st.viewport = rect;
            emitGroundPacket(list, t, rhi::SS_Ground, device, tileVP, *settings);
        }
        // ③ 不透明（drawList 序 = 绘制序；块拆分由分发期的 secondary 承接）
        if (emitList(opaque, rhi::SS_Opaque)) return true;
        if (hasRect) {
            auto& op = list.stepMutable(t, rhi::SS_Opaque);
            op.viewport = rect;
            op.allowParallel = false;   // tile 步恒串行（legacy parallelSafe=false 同语义）
        }
        // ④ 天空（drawSkyPass 开关同 legacy；单包步，uViewMat/uProjMat 进 stepPush）
        if (settings->drawSkyPass) {
            if (auto sky = scene->GetSkyBox())
                sky->emitSkyPacket(list, t, rhi::SS_Sky, device,
                                   tileCam->GetViewMatrix(), tileCam->GetProjectMatrix());
        }
        // ⑤ 透明（排序已定；blend 变体由 emitScenePacket 的 opacity 判定走）
        {
            auto& tr = list.stepMutable(t, rhi::SS_Transparent);
            tr.allowParallel = false;   // blend 混合顺序敏感：串行
            if (hasRect) tr.viewport = rect;
        }
        if (emitList(transparent, rhi::SS_Transparent)) return true;
        // ⑥ 选中叠加（每 tile 一份，同 drawSceneTile 末段）
        if (settings->selectedId != 0 && settings->selectionStyle >= 1) {
            for (auto& obj : scene->GetObjs()) {
                if (obj->GetID() != settings->selectedId) continue;
                if (auto model = std::dynamic_pointer_cast<Model>(obj)) {
                    if (!model->emitSelectionPacket(list, t, rhi::SS_Selection, device, tileVP,
                                                    settings->selectionStyle)) {
                        return true;   // 未覆盖 → 整帧回退
                    }
                }
                break;   // 同 drawSelectionOverlay：只取第一个命中
            }
            if (hasRect) list.stepMutable(t, rhi::SS_Selection).viewport = rect;
        }
    }
    return true;
}
