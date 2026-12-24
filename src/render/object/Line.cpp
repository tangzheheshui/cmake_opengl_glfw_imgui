//
//  Line.cpp
//  OpenglLearn
//
//  Created by liuhaifeng02 on 2024/1/25.
//
//  M2: 增加 RHI 绘制路径（与原 GL 路径并存，调试面板 "Line 走 RHI" 开关切换）
#include "log/LogMacros.h"
//  对比原 GL 路径的两个差异：
//  1. 数据只在变化时上传（原路径 calculate() 每帧 glBufferData 重传）
//  2. 渲染状态由 Pipeline 描述符声明（LINES / 深度测试开 / 无裁剪）
//
//  D1: RHI 路径改为宽线（三角形展开）——VK 硬限 wideLines 不可用、GL glLineWidth
//  质量不可靠，改为 CPU 端把每条线段展开成 2 个三角形（4 顶点 6 索引），
//  顶点属性携带端点 A/B + 展开参数（端别/侧别/宽度像素）+ 像素→NDC 换算，
//  顶点着色器投影后在屏幕（像素）空间做法向扩展（详见 res/shaders/vert_line_rhi）。

#include "Line.h"
#include <glm/gtc/type_ptr.hpp>
#include "../RenderSystem.h"
#include "../scene.h"
#include "rhi/IRenderDevice.h"
#include "rhi/IDeviceContext.h"
#include "../camera/camera.h"

void Line::setData(const std::vector<glm::vec3> &points, const std::vector<unsigned int> &indices) {
    m_points = points;
    m_indices = indices;
    m_rhiDirty = true;   // RHI 路径：变化后由展开重建 + 上传
}

void Line::refreshViewport() {
    auto* device = RenderSystem::getInstance().rhiDevice();
    if (!device) return;
    // 两端统一：问当前命令列表的视口像素尺寸（C2 多视口时即当前 tile）。
    // 后端没记录时退回设置里的提示尺寸。
    if (auto* cmd = device->immediateContext()) {
        uint32_t vw = 0, vh = 0;
        cmd->viewportSize(vw, vh);
        if (vw > 0 && vh > 0) {
            m_rhiViewportW = vw;
            m_rhiViewportH = vh;
            return;
        }
    }
    const auto fb = device->framebufferSize();
    if (fb.width > 0 && fb.height > 0) {
        m_rhiViewportW = fb.width;
        m_rhiViewportH = fb.height;
        return;
    }
    // Vulkan：B0 契约未提供视口/交换链尺寸查询，宽度换算以提示宽度为绝对基准，
    // 高度按当前相机纵横比（GetProjectMatrix 的 P11/P00）动态修正——
    // 窗口纵横比变化时展开方向不失真，仅绝对宽度按 实际W/提示W 等比缩放。
    m_rhiViewportW = m_rhiViewportHintW;
    float aspect = static_cast<float>(m_rhiViewportHintW) / static_cast<float>(m_rhiViewportHintH);
    if (auto scene = RenderSystem::getInstance().GetCurScene()) {
        if (auto cam = scene->GetActiveCamera()) {
            const glm::mat4 proj = Matrix::toMatrix(cam->GetProjectMatrix());
            if (proj[0][0] != 0.0f && proj[1][1] != 0.0f) {
                aspect = proj[1][1] / proj[0][0];   // perspective: P00 = P11 / aspect
            }
        }
    }
    if (aspect > 0.0f) {
        const float h = glm::max(1.0f, static_cast<float>(m_rhiViewportHintW) / aspect);
        m_rhiViewportH = static_cast<uint32_t>(h + 0.5f);
    } else {
        m_rhiViewportH = m_rhiViewportHintH;
    }
}

void Line::rebuildExpandData() {
    buildExpandFor(m_rhiViewportW, m_rhiViewportH, m_rhiVerts, m_rhiIndices);
}

// 参数化展开（draw 的成员版本 / emit 的按-tile 版共用）：线段 → 三角形顶点/索引。
// 像素→NDC 换算（screenScale）按给定视口尺寸烘进顶点——多视口每 tile 各一份。
void Line::buildExpandFor(uint32_t vw, uint32_t vh,
                          std::vector<ExpandVertex>& verts,
                          std::vector<unsigned int>& indices) {
    verts.clear();
    indices.clear();
    const glm::vec2 screenScale(
        (vw > 0) ? 2.0f / static_cast<float>(vw) : 0.0f,
        (vh > 0) ? 2.0f / static_cast<float>(vh) : 0.0f);
    verts.reserve(m_indices.size() / 2 * 4);
    indices.reserve(m_indices.size() / 2 * 6);
    for (size_t i = 0; i + 1 < m_indices.size(); i += 2) {
        const unsigned int ia = m_indices[i];
        const unsigned int ib = m_indices[i + 1];
        if (ia >= m_points.size() || ib >= m_points.size()) continue;
        const glm::vec3 &A = m_points[ia];
        const glm::vec3 &B = m_points[ib];
        // 每段展开 4 顶点（端别 x 侧别），2 个三角形；cull=None，绕序无约束
        const unsigned int base = static_cast<unsigned int>(verts.size());
        const float sides[2] = { -1.0f, 1.0f };
        for (int end = 0; end < 2; ++end) {
            for (int s = 0; s < 2; ++s) {
                ExpandVertex v;
                v.posA = A;
                v.posB = B;
                v.meta = glm::vec4(static_cast<float>(end), sides[s], m_fWidth, 1.0f);   // D1 收尾：圆头端点
                v.screen = screenScale;
                verts.push_back(v);
            }
        }
        const unsigned int idx[6] = { base, base + 2, base + 1,   base + 1, base + 2, base + 3 };
        indices.insert(indices.end(), idx, idx + 6);
    }
}

void Line::uploadExpandData(rhi::IRenderDevice* device, rhi::IDeviceContext* ctx) {
    // v4：数据随 draw 经 bindDynamicVertexBuffer/IndexBuffer 直通上下文帧内环
    //（pass 内安全；每上下文私有环，帧槽位复用）——不再使用持久 VB/IB。
    (void)device; (void)ctx;
}

bool Line::draw(rhi::IDeviceContext* cmd, const Matrix &mtx) {
    auto* device = RenderSystem::getInstance().rhiDevice();
    if (!device || m_points.empty() || m_indices.empty()) {
        return false;
    }

    ensureGpuResources(device);

    // 展开数据重烘条件：数据/宽度变化，或视口尺寸变化（像素→NDC 换算烘在
    // 顶点属性里，随视口刷新；仅比较尺寸，无变化时零额外开销）。
    // 注意顺序：上传在句柄校验之前——首次绘制时 buffer 正是在此惰性创建
    refreshViewport();
    const bool needBake = m_rhiDirty
        || m_rhiBakedViewportW != m_rhiViewportW
        || m_rhiBakedViewportH != m_rhiViewportH;
    if (needBake) {
        rebuildExpandData();
        uploadExpandData(device, cmd);
        m_rhiBakedViewportW = m_rhiViewportW;
        m_rhiBakedViewportH = m_rhiViewportH;
        m_rhiDirty = false;
    }
    if (!m_rhiPipelineState.valid() || !m_rhiVB.valid() || !m_rhiIB.valid()) {
        return false;
    }

    // cmd 由调用方传入（多线程录制：每批对象录到各自的命令列表）
    // 注：Line 在 NormalPass / RhiScene 的 render pass 内部被调用（GL 下状态机可嵌套；
    // Vulkan 后端时这里变为向当前 pass 录制，不再单独 beginRenderPass）
    cmd->bindPipeline(m_rhiPipelineState);

    glm::mat4 vp = Matrix::toMatrix(mtx);
    cmd->setUniform("uMatrixMVP", rhi::UniformValue::fromMat4(glm::value_ptr(vp)));
    cmd->setUniform("uColor", rhi::UniformValue::fromVec3(&m_color.x));

    cmd->bindDynamicVertexBuffer(0, m_rhiVerts.data(),
                                 static_cast<uint32_t>(m_rhiVerts.size() * sizeof(ExpandVertex)));
    cmd->bindDynamicIndexBuffer(m_rhiIndices.data(),
                                static_cast<uint32_t>(m_rhiIndices.size() * sizeof(unsigned int)));
    cmd->drawIndexed(static_cast<uint32_t>(m_rhiIndices.size()));
    return true;
}

// ---- v5 DrawList：draw 的 Build 版 ----
// 与 draw() 的差异仅在数据通路：draw 走上下文动态环（每帧上传），emit 把展开
// 数据放进持久缓冲（脏时销毁重建——createBuffer 在 Build 期合法，ensure* 同例；
// 数据/视口稳定后零每帧开销）。烘焙/视口条件逐行同源。
bool Line::emitScenePacket(rhi::DrawList& list, uint32_t tile, rhi::StepSlot slot,
                           rhi::IRenderDevice* device, const Matrix& viewProj,
                           const rhi::StepRect* tileRect) {
    if (!device || m_points.empty() || m_indices.empty()) return false;
    ensureGpuResources(device);

    // 烘焙尺寸：tile 像素尺寸优先（多视口）；单视口走 refreshViewport 查询路径（同 draw）
    uint32_t w = 0, h = 0;
    if (tileRect && tileRect->w > 0 && tileRect->h > 0) {
        w = static_cast<uint32_t>(tileRect->w);
        h = static_cast<uint32_t>(tileRect->h);
    } else {
        refreshViewport();
        w = m_rhiViewportW;
        h = m_rhiViewportH;
    }

    if (m_rhiDirty) {   // 数据/宽度变化：全部烘焙缓存失效销毁
        for (auto& [key, b] : m_rhiBaked) {
            if (b.vb.valid()) device->destroyBuffer(b.vb);
            if (b.ib.valid()) device->destroyBuffer(b.ib);
        }
        m_rhiBaked.clear();
        m_rhiDirty = false;
    }
    const uint64_t key = (static_cast<uint64_t>(w) << 32) | h;
    auto it = m_rhiBaked.find(key);
    if (it == m_rhiBaked.end()) {
        Baked b;
        b.bw = w; b.bh = h;
        buildExpandFor(w, h, b.verts, b.indices);
        rhi::BufferDesc vbd;
        vbd.size  = static_cast<uint32_t>(b.verts.size() * sizeof(ExpandVertex));
        vbd.usage = rhi::BUF_VERTEX;
        vbd.initialData = b.verts.data();
        b.vb = device->createBuffer(vbd);
        rhi::BufferDesc ibd;
        ibd.size  = static_cast<uint32_t>(b.indices.size() * sizeof(unsigned int));
        ibd.usage = rhi::BUF_INDEX;
        ibd.initialData = b.indices.data();
        b.ib = device->createBuffer(ibd);
        if (!b.vb.valid() || !b.ib.valid()) return false;
        it = m_rhiBaked.emplace(key, std::move(b)).first;
    }
    Baked& baked = it->second;
    if (!m_rhiPipelineState.valid()) return false;

    rhi::RenderStep& st = list.stepMutable(tile, slot);
    device->packStepUniform(m_rhiPipelineState, "uMatrixMVP",
                            rhi::UniformValue::fromMat4(glm::value_ptr(Matrix::toMatrix(viewProj))), st);

    rhi::DrawPacket p{};
    p.pipeline    = m_rhiPipelineState;
    p.vb          = baked.vb;
    p.ib          = baked.ib;
    p.indexCount  = static_cast<uint32_t>(baked.indices.size());
    {   // uColor：每对象 push 段（Vec3 → vec4 w=1，与 setUniform 约定一致）
        uint8_t block[rhi::kPushObjectSize] = {};
        if (device->packDrawUniform(m_rhiPipelineState, "uColor",
                                    rhi::UniformValue::fromVec3(&m_color.x), block)) {
            p.pushOff = list.allocator.allocPush(block, sizeof(block));
        }
    }
    st.draws.push_back(std::move(p));
    return true;
}

void Line::ensureGpuResources(rhi::IRenderDevice* device) {
    // 管线：D1 宽线着色器（vert_line_rhi / frag_line_rhi，GL/VK 各自变体同名）。
    // 展开后为三角形图元；线是细长条带，任何绕序都可能出现 → 关闭裁剪
    if (!m_rhiPipelineState.valid()) {
        rhi::GraphicsPipelineDesc desc;
        desc.shaders = {
            { rhi::ShaderStage::Vertex,   "vert_line_rhi" },
            { rhi::ShaderStage::Fragment, "frag_line_rhi" },
        };
        desc.vertexLayout.stride = sizeof(ExpandVertex);   // 48B：posA3+posB3+meta4+screen2
        desc.vertexLayout.attributes = {
            { 0, rhi::VertexFormat::Float3,  0 },
            { 1, rhi::VertexFormat::Float3, 12 },
            { 2, rhi::VertexFormat::Float4, 24 },
            { 3, rhi::VertexFormat::Float2, 40 },
        };
        desc.primitive = rhi::PrimitiveType::Triangles;
        desc.cull      = rhi::CullMode::None;
        desc.depth     = { true, true };
        desc.blend     = { true };   // D1 收尾：边缘 AA 的 alpha 渐变需要混合
        desc.attachment.samples = RenderSystem::mainTargetSamples(device);   // V3-15 契约
        m_rhiPipelineState = device->createPipelineState(desc);
    }
}
