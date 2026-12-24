//
//  PickPass.cpp
//  拾取 Pass 实现：ID 图渲染 + 回读解码。
//
#include "PickPass.h"
#include "render/scene.h"
#include "render/RenderSettings.h"
#include "render/model/model.h"
#include "render/camera/camera.h"
#include "core/math/matrix.h"
#include "core/log/LogMacros.h"
#include "rhi/IRenderDevice.h"
#include "rhi/IDeviceContext.h"
#include <cstdlib>
#include <algorithm>
#include <vector>
#include <map>
#include <cstdio>

void PickPass::setSizes(uint32_t frameW, uint32_t frameH, uint32_t windowW, uint32_t windowH) {
    m_frameW = frameW; m_frameH = frameH;
    m_windowW = windowW; m_windowH = windowH;
}

void PickPass::requestPick(double x, double y, bool isHover) {
    // 窗口逻辑坐标 → framebuffer 像素坐标（Retina 下两者不同）
    if (m_windowW <= 0 || m_windowH <= 0) return;
    const double sx = static_cast<double>(m_frameW) / m_windowW;
    const double sy = static_cast<double>(m_frameH) / m_windowH;
    m_pickReq.pending  = true;
    m_pickReq.rendered = false;
    m_pickReq.isHover  = isHover;
    m_pickReq.x = static_cast<uint32_t>(x * sx);
    m_pickReq.y = static_cast<uint32_t>(y * sy);
}

// ---- 惰性创建拾取管线 + RT ----
void PickPass::ensureResources(rhi::IRenderDevice* device) {
    if (m_pickPipeline.valid() && m_pickRT.valid()) return;
    if (!device) return;

    rhi::GraphicsPipelineDesc pd;
    pd.shaders = {
        { rhi::ShaderStage::Vertex,   "vert_pick_rhi" },
        { rhi::ShaderStage::Fragment, "frag_pick_rhi" },
    };
    // 顶点布局与模型绘制管线一致（复用同一套 VB/IB/实例缓冲）
    pd.vertexLayout.stride = 8 * sizeof(float);          // pos3+normal3+uv2
    pd.vertexLayout.instanceStride = sizeof(Matrix);     // 实例矩阵 mat4
    pd.vertexLayout.attributes = {
        { 0, rhi::VertexFormat::Float3, 0,  false },
        { 1, rhi::VertexFormat::Float3, 12, false },
        { 2, rhi::VertexFormat::Float2, 24, false },
        { 3, rhi::VertexFormat::Float4, 0,  true },
        { 4, rhi::VertexFormat::Float4, 16, true },
        { 5, rhi::VertexFormat::Float4, 32, true },
        { 6, rhi::VertexFormat::Float4, 48, true },
    };
    pd.primitive = rhi::PrimitiveType::Triangles;
    pd.cull      = rhi::CullMode::Back;
    pd.depth     = { true, true };
    m_pickPipeline = device->createPipelineState(pd);

    // RT 尺寸取设备帧缓冲尺寸（拾取点为 framebuffer 像素坐标）
    const auto fb = device->framebufferSize();
    int fbW = static_cast<int>(fb.width);
    int fbH = static_cast<int>(fb.height);
    if (fbW <= 0 || fbH <= 0) return;

    rhi::RenderTargetDesc rtd;
    rtd.width  = static_cast<uint32_t>(fbW);
    rtd.height = static_cast<uint32_t>(fbH);
    rtd.colorFormat = rhi::Format::BGRA8_SRGB;   // 与管线烘焙格式兼容（B4 契约）
    rtd.depthFormat = rhi::Format::Depth32F;
    rtd.hasDepth    = true;
    m_pickRT = device->createRenderTarget(rtd);
    if (m_pickRT.valid()) {
        ENGINE_LOG_INFO("[PICK] pick RT %dx%d + pipeline ready", fbW, fbH);
    }
}

// ---- 每帧：渲染 ID 图 → 回读解码 ----
// ---- 每帧入口：CPU 侧节流/自检（主线程）+ GPU 段产出为任务 ----
bool PickPass::appendTasks(std::vector<FrameTask>& out,
                           rhi::IRenderDevice* device, Scene* scene,
                           RenderSettings* settings) {
    const bool selfTest = settings->pickTest;
    if (!device) return true;

    // 回读节奏：上一帧渲染的 ID 图，本帧分发后回读（命令提交后才能同步回读）
    m_readbackArmed = m_pickReq.rendered;

    // settings.pickTest：第 40 帧自动在屏幕中心拾取一次（场景稳定后）
    if (selfTest && !m_pickReq.pending && !m_pickReq.rendered && ++m_selfTestFrame == 40) {
        requestPick(m_windowW / 2.0, m_windowH * 0.55);   // 鸭子群中心附近
    }
    // D8 悬停拾取（节流）：光标移动 ≥ 3px、冷却 ≥ 6 帧、无待处理拾取时请求
    if (settings->hoverEnabled && !m_pickReq.pending && !m_pickReq.rendered
        && m_hoverLastX > -1e8 && --m_hoverCooldown <= 0) {
        const double dx = m_hoverLastX - m_lastHoverX;
        const double dy = m_hoverLastY - m_lastHoverY;
        if (dx * dx + dy * dy > 9.0) {
            m_lastHoverX = m_hoverLastX;
            m_lastHoverY = m_hoverLastY;
            m_hoverCooldown = 6;
            requestPick(m_hoverLastX, m_hoverLastY, /*isHover=*/true);
        }
    }
    if (!m_pickReq.pending) return true;   // 无渲染需求：本帧不产任务

    // ---- GPU 任务：渲染 ID 图（回读在 collectResult，主线程、下一帧）----
    out.push_back([this, device, scene, settings](rhi::IDeviceContext* list) {
        if (!list) { m_pickReq.pending = false; return; }
        const Matrix mtxVP = scene->GetActiveCamera()
            ? scene->GetActiveCamera()->GetVPMatrix() : Matrix();
        ensureResources(device);
        if (!m_pickPipeline.valid() || !m_pickRT.valid()) {
            m_pickReq.pending = false;
            return;
        }
        rhi::RenderPassDesc rp;
        rp.renderTarget = m_pickRT;
        rp.clearColor   = true;
        rp.clearDepth   = true;
        rp.clearColorValue[0] = 0.0f;   // 清屏 = 无命中（a=0 与对象 a=1 区分）
        rp.clearColorValue[1] = 0.0f;
        rp.clearColorValue[2] = 0.0f;
        rp.clearColorValue[3] = 0.0f;
        list->beginRenderPass(rp);
        for (auto& obj : scene->GetObjs()) {
            auto model = std::dynamic_pointer_cast<Model>(obj);
            if (model) {
                model->drawPick(list, m_pickPipeline, mtxVP);
            }
        }
        list->endRenderPass();
        m_pickReq.pending  = false;
        m_pickReq.rendered = true;
    });
    return true;
}

// ---- v5 DrawList：appendTasks 的 Build 版（CPU 侧节流/自检逐行同源）----
// GPU 段 = SS_Pick 槽一个 render pass 实例（ID 图 RT + 清屏 0 + ID 色直出包）。
// 返回 false = 资源不可用 → 整帧回退闭包路径。
bool PickPass::emitSteps(rhi::DrawList& list, rhi::IRenderDevice* device, Scene* scene,
                         RenderSettings* settings) {
    const bool selfTest = settings->pickTest;
    if (!device) return false;

    // 回读节奏：上一帧渲染的 ID 图，本帧分发后回读（与 appendTasks 同契约）
    m_readbackArmed = m_pickReq.rendered;

    // settings.pickTest：第 40 帧自动在屏幕中心拾取一次（场景稳定后）
    if (selfTest && !m_pickReq.pending && !m_pickReq.rendered && ++m_selfTestFrame == 40) {
        requestPick(m_windowW / 2.0, m_windowH * 0.55);   // 鸭子群中心附近
    }
    // D8 悬停拾取（节流）：同 appendTasks
    if (settings->hoverEnabled && !m_pickReq.pending && !m_pickReq.rendered
        && m_hoverLastX > -1e8 && --m_hoverCooldown <= 0) {
        const double dx = m_hoverLastX - m_lastHoverX;
        const double dy = m_hoverLastY - m_lastHoverY;
        if (dx * dx + dy * dy > 9.0) {
            m_lastHoverX = m_hoverLastX;
            m_lastHoverY = m_hoverLastY;
            m_hoverCooldown = 6;
            requestPick(m_hoverLastX, m_hoverLastY, /*isHover=*/true);
        }
    }
    if (!m_pickReq.pending) return true;   // 无渲染需求：SS_Pick 留空槽（分发期跳过）

    ensureResources(device);
    if (!m_pickPipeline.valid() || !m_pickRT.valid()) {
        m_pickReq.pending = false;
        return false;
    }
    const Matrix mtxVP = scene->GetActiveCamera()
        ? scene->GetActiveCamera()->GetVPMatrix() : Matrix();

    rhi::RenderStep& st = list.stepMutable(rhi::SS_Pick);
    st.target       = m_pickRT;
    st.clearColor   = true;
    st.clearDepth   = true;
    st.clearColorValue[0] = 0.0f;   // 清屏 = 无命中（a=0 与对象 a=1 区分）
    st.clearColorValue[1] = 0.0f;
    st.clearColorValue[2] = 0.0f;
    st.clearColorValue[3] = 0.0f;
    for (auto& obj : scene->GetObjs()) {
        auto model = std::dynamic_pointer_cast<Model>(obj);
        if (model) {
            if (!model->emitPickPacket(list, rhi::SS_Pick, device, m_pickPipeline, mtxVP)) {
                return false;
            }
        }
    }
    m_pickReq.pending  = false;
    m_pickReq.rendered = true;
    return true;
}

// ---- stage 1: 回读 + 解码（主线程；renderFrame 在分发后调用）----
void PickPass::collectResult(rhi::IRenderDevice* device, Scene* scene, RenderSettings* settings) {
    const bool selfTest = settings->pickTest;
    if (!device) return;
    if (!m_readbackArmed) return;          // 本帧没渲染过 ID 图（旧契约：隔帧回读）
    m_readbackArmed = false;
    if (!m_pickReq.rendered) return;       // 防御：渲染任务失败时不误读
    m_pickReq.rendered = false;

    // settings.pickTest：全图扫描验证 渲染→回读→解码 全链路
    if (selfTest) {
        auto colorTex = device->renderTargetColorTexture(m_pickRT);
        const auto fb = device->framebufferSize();
        const int fbW = static_cast<int>(fb.width), fbH = static_cast<int>(fb.height);
        std::vector<unsigned char> img(static_cast<size_t>(fbW) * fbH * 4);
        rhi::ReadbackDesc rbFull;
        if (!device->readbackTexture(colorTex, img.data(), img.size(), rbFull)) {
            ENGINE_LOG_ERROR("[PICK] full readback failed");
            return;
        }
        std::map<uint16_t, size_t> idCount;
        size_t firstHit = SIZE_MAX;
        for (size_t i = 0; i < img.size(); i += 4) {
            if (img[i + 3] > 0) {
                const uint16_t id = static_cast<uint16_t>(img[i + 2] | (img[i + 1] << 8));
                idCount[id]++;
                if (firstHit == SIZE_MAX) firstHit = i / 4;
            }
        }
        ENGINE_LOG_INFO("[PICK][selftest] distinct IDs=%zu, first hit pixel index=%zu",
                        idCount.size(), firstHit == SIZE_MAX ? SIZE_MAX : firstHit);
        for (const auto& kv : idCount) {
            ENGINE_LOG_INFO("[PICK][selftest] id=%u pixels=%zu", kv.first, kv.second);
        }
        if (!idCount.empty()) {
            settings->selectedId = idCount.begin()->first;
            ENGINE_LOG_INFO("[HIGHLIGHT] auto-selected id=%u (strength=%.2f)",
                            settings->selectedId, settings->highlightStrength);
        }
        return;   // 自测已按全图扫描选中；不落到下方单点解码
    }

    auto colorTex = device->renderTargetColorTexture(m_pickRT);
    const auto fb = device->framebufferSize();
    const int fbH = static_cast<int>(fb.height);
    const int fbW = static_cast<int>(fb.width);

    // 回读单点（H2 契约：ReadbackDesc y = 目标左上原点，后端内部消化行序）
    auto readAt = [&](int x, int y, unsigned char out[4]) -> bool {
        rhi::ReadbackDesc r;
        r.x = static_cast<uint32_t>(x);
        r.y = static_cast<uint32_t>(y);
        r.width = 1; r.height = 1;
        return device->readbackTexture(colorTex, out, 4, r);
    };

    unsigned char px[4] = {0, 0, 0, 0};
    bool hit = readAt(static_cast<int>(m_pickReq.x), static_cast<int>(m_pickReq.y), px) && px[3] > 0;
    // 容错：中心没命中时，一次回读 21x21 邻域找最近命中
    if (!hit) {
        const int R = 10;
        const int cx = static_cast<int>(m_pickReq.x), cy = static_cast<int>(m_pickReq.y);
        const int x0 = std::max(0, cx - R), y0 = std::max(0, cy - R);
        const int x1 = std::min(fbW - 1, cx + R), y1 = std::min(fbH - 1, cy + R);
        const int rw = x1 - x0 + 1, rh = y1 - y0 + 1;
        std::vector<unsigned char> region(static_cast<size_t>(rw) * rh * 4);
        rhi::ReadbackDesc rr;
        rr.x = static_cast<uint32_t>(x0);
        rr.y = static_cast<uint32_t>(y0);   // H2 契约：左上原点
        rr.width = static_cast<uint32_t>(rw);
        rr.height = static_cast<uint32_t>(rh);
        if (device->readbackTexture(colorTex, region.data(), region.size(), rr)) {
            int best = 1 << 30;
            for (int ry = 0; ry < rh; ++ry) {
                for (int rx = 0; rx < rw; ++rx) {
                    const unsigned char* q = &region[(static_cast<size_t>(ry) * rw + rx) * 4];
                    if (q[3] == 0) continue;
                    const int dx = (x0 + rx) - cx;
                    const int dy = (y0 + ry) - cy;
                    const int d = dx * dx + dy * dy;
                    if (d < best) { best = d; px[0]=q[0]; px[1]=q[1]; px[2]=q[2]; px[3]=q[3]; hit = true; }
                }
            }
        }
    }
    if (!hit) {
        if (!m_pickReq.isHover) {
            ENGINE_LOG_INFO("[PICK] no hit at (%u,%u)", m_pickReq.x, m_pickReq.y);
            settings->lastPickResult = 0;
            settings->selectedId = 0;       // 点击空白 → 取消选中
            settings->selectedInstance = -1;
        }
        if (m_pickReq.isHover) {
            settings->hoverId = 0;
            settings->hoverInstance = -1;
        }
        return;
    }
    // BGRA 序：R=px[2]（ID 低字节） G=px[1]（ID 高字节）
    const uint16_t hitId = static_cast<uint16_t>(px[2] | (px[1] << 8));
    if (m_pickReq.isHover) {
        settings->hoverId = hitId;
        settings->hoverInstance = static_cast<int16_t>(px[3] - 1);
        return;
    }
    for (auto& obj : scene->GetObjs()) {
        auto model = std::dynamic_pointer_cast<Model>(obj);
        if (model && model->GetID() == hitId) {
            ENGINE_LOG_INFO("[PICK] HIT id=%u (Model) -> selected", hitId);
            settings->selectedId = hitId;
            settings->selectedInstance = static_cast<int16_t>(px[3] - 1);
            settings->lastPickResult = static_cast<int>(hitId);
            return;
        }
    }
    ENGINE_LOG_INFO("[PICK] HIT id=%u (unknown object)", hitId);
}

void PickPass::shutdown(rhi::IRenderDevice* device) {
    if (device && m_pickRT.valid()) {
        device->destroyRenderTarget(m_pickRT);
        m_pickRT = {};
    }
}
