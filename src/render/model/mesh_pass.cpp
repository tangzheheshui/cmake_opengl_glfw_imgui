//
//  pass.cpp
//  OpenglLearn
//
//  Created by liuhaifeng02 on 2024/1/22.
//

#include "mesh_pass.h"
#include <unordered_map>
#include <shared_mutex>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <set>
#include <mutex>
#include "RenderSystem.h"
#include "rhi/IRenderDevice.h"
#include "rhi/IDeviceContext.h"
#include "render/DrawUniforms.h"
#include "color/ColorSpace.h"
#include "Light.h"
#include "../scene.h"
#include "../Light.h"
#include "image.h"

static bool mathDataHasTexture(const std::shared_ptr<Material>& mat) {
    return mat && !mat->textures.empty();
}

MeshPass::MeshPass(std::shared_ptr<MeshData> meshData, std::shared_ptr<Material> matData) {
    m_mesh_data = meshData;
    m_material = matData;
    m_textured = mathDataHasTexture(matData);
}

// D5：线框颜色（深灰蓝，CAD 常见边线观感；线性空间直出）
static glm::vec4 wireColorOf() {
    return glm::vec4(0.13f, 0.14f, 0.18f, 1.0f);
}

// 悬停提示值（淡白蓝；选中对象不叠加悬停色）
static glm::vec4 hoverValueOf(uint32_t flags) {
    if (!(flags & DrawOption::DRAW_HOVER) || (flags & DrawOption::DRAW_HIGHLIGHT)) {
        return glm::vec4(0.0f, 0.0f, 0.0f, 0.0f);
    }
    const float strength = RenderSystem::getInstance().settings().hoverStrength;
    return glm::vec4(0.60f, 0.75f, 0.95f, strength);
}

// D8：高亮 push/uniform 值（选中 = 淡蓝 × 强度；未选中 = 全零即关闭）。
// style 3 = 呼吸：强度乘正弦脉冲（≈1.2Hz）。
static glm::vec4 highlightValueOf(uint32_t flags) {
    if (!(flags & DrawOption::DRAW_HIGHLIGHT)) {
        return glm::vec4(0.0f, 0.0f, 0.0f, 0.0f);
    }
    const auto& st = RenderSystem::getInstance().settings();
    float strength = st.highlightStrength;
    if (st.selectionStyle == 3) {
        const double t = std::chrono::duration<double>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        strength *= 0.45f + 0.55f * (0.5f + 0.5f * std::sin(static_cast<float>(t * 6.283) * 1.2f));
    }
    return glm::vec4(0.25f, 0.55f, 1.0f, strength);
}

bool MeshPass::draw(rhi::IDeviceContext* cmd, const std::vector<Matrix> &matModel, const Matrix &mtx, uint32_t flags,
                    int /*numViewpoit*/, float opacity) {
    // 去后端化：GL/VK 同一 RHI 路径。多视口由逐 tile viewport 重绘实现，
    // 旧着色器的 MULTI_VIEWPORT 标志在 RHI 路径不再需要。
    return drawImpl(cmd, matModel, mtx, flags & ~DrawOption::MULTI_VIEWPORT, opacity);
}

// ================= M4.2: RHI 绘制路径 =================
#include <glm/gtc/type_ptr.hpp>

// 多线程录制：惰性 GPU 资源首次创建的共享锁。
// 约定：快路径（资源已建）免锁；未建才加锁 + double-check。
// 阴影与主场景现在并发录同一批对象（阴影是普通任务进池子），
// 同一 MeshPass 的蒙皮/LOD/blend/阴影管线变体都可能被两条路径同时首次创建。
static std::mutex s_rhiResMutex;

void MeshPass::ensureGpuResources(rhi::IRenderDevice* device) {
    if (m_rhiBuilt) return;
    // 首次创建走共享缓存，加锁避免 s_geomCache/s_texCache 竞争
    std::lock_guard<std::mutex> lock(s_rhiResMutex);
    if (m_rhiBuilt) return;   // double-check
    // setPbrTexture 在构造之后才加贴图，这里按当前材质重新判断是否走贴图着色器
    m_textured = mathDataHasTexture(m_material);

    // 合批前置：同 MeshData 的几何资源全局共享（VB/IB/管线/纹理）。
    // 实例缓冲与绘制级 uniform block 是每对象状态，保持独立。
    // 键 = MeshData 指针（解析缓存保证同文件模型的 MeshData 稳定共享）。
    struct SharedRhiGeom {
        rhi::BufferHandle vb, ib;
        rhi::PipelineStateHandle pipeline;
        rhi::GraphicsPipelineDesc desc;
        bool valid = false;
    };
    static std::map<const MeshData*, SharedRhiGeom> s_geomCache;
    static std::map<std::string, rhi::TextureHandle> s_texCache;   // 材质纹理按文件路径共享

    auto it = s_geomCache.find(m_mesh_data.get());
    if (it != s_geomCache.end() && it->second.valid) {
        const SharedRhiGeom& g = it->second;
        m_rhiVB = g.vb;
        m_rhiIB = g.ib;
        m_rhiPipelineState = g.pipeline;
        _lastPipelineDesc = g.desc;
        m_rhiInstanceVB = device->createBuffer([] {
            rhi::BufferDesc instDesc;
            instDesc.size = 64 * 4;   // 初始 4 实例；超容由 ensureInstanceCapacity 扩（H1）
            instDesc.usage = rhi::BUF_CPU_WRITE;
            return instDesc;
        }());
        m_rhiBuilt = true;
        return;
    }

    // 交错顶点数据：pos(3) + normal(3) + uv(2)
    const auto& md = m_mesh_data;
    const size_t vn = md->positions.size();
    std::vector<float> verts;
    verts.reserve(vn * 8);
    for (size_t i = 0; i < vn; ++i) {
        const auto& p = md->positions[i];
        // 无法线/无 UV 的网格（如程序化生成的 character_rigged.glb 部分图元）
        // coords/normals 可短于 positions——越界即 Debug CRT 断言（首帧阴影路径必现）
        const glm::vec3 n = i < md->normals.size() ? md->normals[i] : glm::vec3(0, 1, 0);
        const glm::vec2 t = i < md->coords.size() ? md->coords[i] : glm::vec2(0);
        verts.push_back(p.x); verts.push_back(p.y); verts.push_back(p.z);
        verts.push_back(n.x); verts.push_back(n.y); verts.push_back(n.z);
        verts.push_back(t.x); verts.push_back(t.y);
    }

    rhi::GraphicsPipelineDesc desc;
    desc.shaders = {
        { rhi::ShaderStage::Vertex,   m_textured ? "vert_model" : "vert_model_color" },
        { rhi::ShaderStage::Fragment, m_textured ? "frag_model" : "frag_model_color" },
    };
    desc.vertexLayout.stride = 8 * sizeof(float);          // pos3+normal3+uv2
    desc.vertexLayout.instanceStride = sizeof(Matrix);     // 实例矩阵 mat4
    desc.vertexLayout.attributes = {
        { 0, rhi::VertexFormat::Float3, 0,  false },
        { 1, rhi::VertexFormat::Float3, 12, false },
        { 2, rhi::VertexFormat::Float2, 24, false },
        { 3, rhi::VertexFormat::Float4, 0,  true },    // 实例矩阵 4 行
        { 4, rhi::VertexFormat::Float4, 16, true },
        { 5, rhi::VertexFormat::Float4, 32, true },
        { 6, rhi::VertexFormat::Float4, 48, true },
    };
    desc.primitive = rhi::PrimitiveType::Triangles;
    desc.cull      = rhi::CullMode::Back;
    desc.depth     = { true, true };
    desc.attachment.samples = RenderSystem::mainTargetSamples(device);   // V3-15 契约：主帧缓冲管线采样数
    _lastPipelineDesc = desc;   // D3：blend 变体的复制母本（attachment 一并继承）
    m_rhiPipelineState = device->createPipelineState(desc);

    rhi::BufferDesc vbDesc;
    vbDesc.size = static_cast<uint32_t>(verts.size() * sizeof(float));
    vbDesc.usage = rhi::BUF_VERTEX;
    vbDesc.initialData = verts.data();
    m_rhiVB = device->createBuffer(vbDesc);

    // 实例缓冲：按当前实例数创建容量，每帧 updateBuffer 刷新
    rhi::BufferDesc instDesc;
    instDesc.size = 64 * 4;   // 初始 4 实例；超容由 ensureInstanceCapacity 扩（H1）
    instDesc.usage = rhi::BUF_CPU_WRITE;
    m_rhiInstanceVB = device->createBuffer(instDesc);

    rhi::BufferDesc ibDesc;
    ibDesc.size = static_cast<uint32_t>(md->indices.size() * sizeof(unsigned int));
    ibDesc.usage = rhi::BUF_INDEX;
    ibDesc.initialData = md->indices.data();
    m_rhiIB = device->createBuffer(ibDesc);

    m_rhiUniformBlock = device->createUniformBlock(256);

    SharedRhiGeom& g = s_geomCache[m_mesh_data.get()];
    g.vb = m_rhiVB;
    g.ib = m_rhiIB;
    g.pipeline = m_rhiPipelineState;
    g.desc = desc;
    g.valid = true;
    m_rhiBuilt = true;
}

// H1：实例缓冲按需容量——固定 256B 时超容直接不画（静默丢对象）。
// v1 契约 buffer 大小固定 → 超容时销毁重建（延迟销毁保证 GPU 安全）。
bool MeshPass::ensureInstanceCapacity(rhi::IRenderDevice* device, size_t instanceCount) {
    const uint32_t need = static_cast<uint32_t>(instanceCount * sizeof(Matrix));
    if (need <= m_instCapacity && m_rhiInstanceVB.valid()) return true;
    if (m_rhiInstanceVB.valid()) device->destroyBuffer(m_rhiInstanceVB);
    rhi::BufferDesc instDesc;
    instDesc.size = need;
    instDesc.usage = rhi::BUF_CPU_WRITE;
    m_rhiInstanceVB = device->createBuffer(instDesc);
    m_instCapacity  = need;
    return m_rhiInstanceVB.valid();
}

// E6 骨骼动画资源的独立惰性构建：第一次 ensure 常发生在阴影/拾取路径
// （此时骨骼矩阵尚未挂到 MeshPass 上，m_matBone 为空，只建了静态资源），
// 动画资源必须等 drawImpl 携带骨骼矩阵时再建，不能挂在 m_rhiBuilt 一次性开关里。
bool MeshPass::ensureAnimResources(rhi::IRenderDevice* device) {
    if (m_rhiPipelineStateAnim.valid() && m_rhiVBAnim.valid()) return true;
    // 多线程录制：阴影任务与不透明块任务并发首录同一模型（快路径免锁，未建才锁）
    std::lock_guard<std::mutex> lock(s_rhiResMutex);
    if (m_rhiPipelineStateAnim.valid() && m_rhiVBAnim.valid()) return true;   // double-check
    const auto& md = m_mesh_data;
    const size_t vn = md->positions.size();
    if (vn == 0 || md->indices.empty()) return false;

    // ---- 专用交错 VB（19 float/顶点）+ 专用管线 ----
    // 静态 VB 仍保留，供阴影/拾取走 bind pose。
    // 着色器按贴图/纯色分路：GL 侧 vert_model_anim 共用，VK 侧颜色路径有专属变体。
    // 纯色路径末尾带 COLOR_0 顶点色（缺省白），片元 frag_model_vcolor 以顶点色为 albedo。
    std::vector<float> av;
    av.reserve(vn * 19);
    for (size_t i = 0; i < vn; ++i) {
        const auto& p = md->positions[i];
        const glm::vec3 n = i < md->normals.size() ? md->normals[i] : glm::vec3(0, 1, 0);
        const glm::vec2 t = i < md->coords.size() ? md->coords[i] : glm::vec2(0);
        const glm::ivec4 id = i < md->boneIDs.size() ? md->boneIDs[i] : glm::ivec4(-1);
        const glm::vec4 w   = i < md->weights.size() ? md->weights[i] : glm::vec4(0);
        const glm::vec3 c   = i < md->colors.size() ? md->colors[i] : glm::vec3(1);
        const float vals[19] = {
            p.x, p.y, p.z, n.x, n.y, n.z, t.x, t.y,
            static_cast<float>(id.x), static_cast<float>(id.y),
            static_cast<float>(id.z), static_cast<float>(id.w),
            w.x, w.y, w.z, w.w,
            c.r, c.g, c.b,
        };
        av.insert(av.end(), vals, vals + 19);
    }

    rhi::GraphicsPipelineDesc adesc;
    adesc.shaders = {
        { rhi::ShaderStage::Vertex,   m_textured ? "vert_model_anim" : "vert_model_anim_color" },
        { rhi::ShaderStage::Fragment, m_textured ? "frag_model"       : "frag_model_vcolor" },
    };
    adesc.vertexLayout.stride = 19 * sizeof(float);   // pos3+normal3+uv2+boneId4+weight4+color3
    adesc.vertexLayout.instanceStride = sizeof(Matrix);
    adesc.vertexLayout.attributes = {
        { 0, rhi::VertexFormat::Float3, 0,  false },
        { 1, rhi::VertexFormat::Float3, 12, false },
        { 2, rhi::VertexFormat::Float2, 24, false },
        { 3, rhi::VertexFormat::Float4, 32, false },   // 骨骼 id（float 承载）
        { 4, rhi::VertexFormat::Float4, 48, false },   // 权重
        { 9, rhi::VertexFormat::Float3, 64, false },   // COLOR_0 顶点色（线性）
        { 5, rhi::VertexFormat::Float4, 0,  true },    // 实例矩阵 4 行
        { 6, rhi::VertexFormat::Float4, 16, true },
        { 7, rhi::VertexFormat::Float4, 32, true },
        { 8, rhi::VertexFormat::Float4, 48, true },
    };
    adesc.primitive = rhi::PrimitiveType::Triangles;
    adesc.cull      = rhi::CullMode::Back;
    adesc.depth     = { true, true };
    adesc.attachment.samples = RenderSystem::mainTargetSamples(device);   // V3-15 契约（动画线框变体从这里继承）
    _animPipelineDesc = adesc;
    m_rhiPipelineStateAnim = device->createPipelineState(adesc);

    rhi::BufferDesc avbDesc;
    avbDesc.size = static_cast<uint32_t>(av.size() * sizeof(float));
    avbDesc.usage = rhi::BUF_VERTEX;
    avbDesc.initialData = av.data();
    m_rhiVBAnim = device->createBuffer(avbDesc);
    ENGINE_LOG_INFO("[ANIM] skeletal pipeline ready (%zu verts, %zu bones%s)",
                    vn, m_matBone->size(), m_textured ? "" : ", color path");
    return m_rhiPipelineStateAnim.valid() && m_rhiVBAnim.valid();
}

bool MeshPass::drawImpl(rhi::IDeviceContext* cmd, const std::vector<Matrix> &matModel, const Matrix &mtx, uint32_t flags, float opacity) {
    auto& rs = RenderSystem::getInstance();
    auto* device = rs.rhiDevice();
    if (!device) return false;

    if (flags & (DrawOption::DRAW_SHADOW | DrawOption::DRAW_PICK)) {
        ENGINE_LOG_WARN_ONCE("[RHI] shadow/pick use dedicated entry points (drawShadow/drawPick)");
        return false;
    }

    const bool anim = hasBones();
    ensureGpuResources(device);
    if (!m_rhiPipelineState.valid() || !m_rhiVB.valid() || !m_rhiIB.valid()) return false;
    if (anim && !ensureAnimResources(device)) {
        ENGINE_LOG_WARN_ONCE("[ANIM] skeletal pipeline unavailable; skip animated mesh");
        return false;
    }
    const auto& md = m_mesh_data;

    // 绘制数据源：动画模型走专用交错 VB（含 boneIds/weights）+ 动画管线；
    // LOD（E4）只作用于静态网格（动画模型保持完整网格）。
    rhi::BufferHandle drawVB = anim ? m_rhiVBAnim : m_rhiVB;
    rhi::BufferHandle drawIB = m_rhiIB;
    uint32_t drawIndexCount = static_cast<uint32_t>(md->indices.size());
    {
        const auto& st = rs.settings();
        if (!anim && st.lodEnabled && !matModel.empty()) {
            const float* m0 = matModel[0].buffer();
            const glm::vec3 center(m0[12], m0[13], m0[14]);
            const glm::vec3 cam = rs.activeCameraPos();
            const glm::vec3 d = center - cam;
            const float dist = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
            if (dist > st.lodDistance
                && ensureLodGeometry(device)) {
                drawVB = m_rhiVB1;
                drawIB = m_rhiIB1;
                drawIndexCount = m_lod1Tris * 3;
            }
        }
    }

    // cmd 由调用方传入（多线程录制：每批对象录到各自的命令列表）

    // 实例矩阵刷新（H1：按需扩容，不再固定 256B 上限）
    if (!ensureInstanceCapacity(device, matModel.size())) {
        ENGINE_LOG_WARN_ONCE("[RHI] instance buffer alloc failed");
        return false;
    }

    // D5：显示模式（着色 / 线框 / 着色+边线）
    const int displayMode = rs.settings().displayMode;

    // D3：透明对象走 blend 变体（depthWrite 关 + srcAlpha 混合；管线惰性建，
    // 附件格式与 opaque 一致——B4 契约的 swapchain 兼容约束）。
    // E6：动画模型从动画 desc 建自己的 blend 变体。
    const bool transparent = (opacity < 0.999f);
    rhi::PipelineStateHandle pipe = ensureDrawPipeline(device, anim, transparent);

    if (displayMode != 0 && !anim && !m_rhiPipelineStateWire.valid()) {
        ensureWirePipeline(device, displayMode);
    }

    glm::mat4 vp = Matrix::toMatrix(mtx);

    if (displayMode == 1 && m_rhiPipelineStateWire.valid()) {
        recordWireframePass(cmd, vp, matModel);   // ---- 纯线框 ----
        return true;
    }

    cmd->bindPipeline(pipe);

    // uViewProj → push constant offset 0
    cmd->setUniform("uViewProj", rhi::UniformValue::fromMat4(glm::value_ptr(vp)));

    // D7：剖切平面 → push constant offset 64
    {
        const auto& settings = rs.settings();
        glm::vec4 clipPlane = settings.clipPlaneEnabled
            ? glm::vec4(settings.clipPlaneNormal[0], settings.clipPlaneNormal[1],
                        settings.clipPlaneNormal[2], settings.clipPlaneDistance)
            : glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
        cmd->setUniform("uClipPlane", rhi::UniformValue::fromVec4(glm::value_ptr(clipPlane)));
    }

    // D8：选中高亮 → push constant offset 80（B6 反射表按名定位）
    {
        const glm::vec4 hl = highlightValueOf(flags);
        cmd->setUniform("uHighlight", rhi::UniformValue::fromVec4(glm::value_ptr(hl)));
    }
    {
        const glm::vec4 hv = hoverValueOf(flags);
        cmd->setUniform("uHover", rhi::UniformValue::fromVec4(glm::value_ptr(hv)));
    }

    // 绘制级 uniform（灯光/材质/相机）
    engine::DrawUniforms du{};
    auto light = Light::GlobalLight();
    du.lightPosition_isOpen = glm::vec4(light.position,
                                        (flags & DrawOption::LIGHT_OPEN) ? 1.0f : 0.0f);
    du.lightDirection_cosTheta = glm::vec4(light.direction, light.cosTheta);
    du.lightAmbient = glm::vec4(light.ambient, 0);
    du.lightDiffuse = glm::vec4(light.diffuse, 0);
    du.lightSpecular = glm::vec4(light.specular, 0);
    auto camPos = Camera::GetCamera().getPossition();
    du.cameraPos = glm::vec4(camPos, 0);
    du.materialAmbient = m_material->ambient;      // Material 字段本身为 vec4
    du.materialDiffuse = m_material->diffuse;
    du.materialSpecular = m_material->specular;
    ensureTexBinds(device);
    // v4 SRB：静态材质纹理（槽 0..3）按管线变体创建一次、缓存复用
    rhi::ShaderBindingHandle srb{};
    {
        std::lock_guard<std::mutex> lk(m_srbMutex);   // MT：选中任务与主块任务并发进入
        auto srbIt = m_srbByPipe.find(pipe.id);
        if (srbIt == m_srbByPipe.end()) {
            rhi::ShaderBindingDesc sd{};
            for (const auto& tb : m_texBinds) {
                if (tb.slot < 4) {
                    sd.textures[tb.slot] = tb.th;
                    sd.textureCount = std::max(sd.textureCount, tb.slot + 1);
                }
            }
            srb = device->createShaderBinding(pipe, sd);
            m_srbByPipe[pipe.id] = srb;
        } else {
            srb = srbIt->second;
        }
    }
    const bool hasNormalTex = m_flagsNormal, hasMetalroughTex = m_flagsMetalrough, hasAoTex = m_flagsAo;
    du.materialParams = glm::vec4(m_material->metallic, m_material->roughness, 0, m_material->ao);
    // V3-19：阴影——光空间矩阵 + 采样开关（y=1 才采样，没阴影贴图时保持原样）
    const rhi::TextureHandle shadowTex = rs.shadowTexture();
    du.lightVP = Matrix::toMatrix(rs.shadowLightVP());
    du.misc = glm::vec4(opacity, shadowTex.valid() ? 1.0f : 0.0f, 0.0f, 0.0f);
    cmd->setDrawConstants(&du, sizeof(du));

    // v4 SRB：整包静态纹理绑定一次生效（槽 0..3；阴影槽 4 逐帧动态仍走 bindTexture）。
    // setShaderBinding 只写纹理槽（VK）或立即绑纹理（GL），不碰 draw constants——
    // 上面那次提交已够；历史上的"重提"是纯重复（VK 每绘制白耗 256B 环分配）。
    cmd->setShaderBinding(srb);

    // E6：骨骼矩阵整组上传（动画模型才有；GL 按 uniform 数组截断，VK 进帧内环）
    if (anim) {
        cmd->setBoneData(m_matBone->data(),
                         static_cast<uint32_t>(boneCount() * sizeof(glm::mat4)));
    }

    // V3-19：阴影贴图固定占槽 4（set5），材质纹理只用槽 0..3
    if (shadowTex.valid()) {
        cmd->bindTexture(shadowTex, 4, "uShadowMap");
    }

    cmd->bindVertexBuffer(drawVB);
    cmd->bindDynamicVertexBuffer(1, matModel.data(),
                                 static_cast<uint32_t>(matModel.size() * sizeof(Matrix)));
    cmd->bindIndexBuffer(drawIB);
    cmd->drawIndexed(drawIndexCount,
                     static_cast<uint32_t>(matModel.size()));

    // D5：着色+边线 —— 第二遍线框（深度偏移已在管线里，防止 z-fighting）。
    // E6：动画模型跳过（线框布局是静态的，会画出 bind pose）。
    if (displayMode == 2 && !anim && m_rhiPipelineStateWire.valid()) {
        recordWireframePass(cmd, vp, matModel);   // 实例缓冲已刷新，直接重画同 VB/IB
    }
    return true;
}

// ---- 惰性管线变体（多线程录制并发首建：加锁 + double-check）----

// D3：blend 变体（静态/动画共用逻辑，只是 base desc 与槽位不同）
static rhi::GraphicsPipelineDesc blendVariantOf(const rhi::GraphicsPipelineDesc& base) {
    rhi::GraphicsPipelineDesc bdesc = base;
    bdesc.blend.blendEnable = true;
    bdesc.depth.depthWrite  = false;
    return bdesc;
}

rhi::PipelineStateHandle MeshPass::ensureDrawPipeline(rhi::IRenderDevice* device, bool anim, bool transparent) {
    if (anim) {
        if (transparent && !m_rhiPipelineStateAnimBlend.valid()) {
            std::lock_guard<std::mutex> lock(s_rhiResMutex);
            if (!m_rhiPipelineStateAnimBlend.valid()) {   // double-check
                m_rhiPipelineStateAnimBlend = device->createPipelineState(blendVariantOf(_animPipelineDesc));
            }
        }
        return (transparent && m_rhiPipelineStateAnimBlend.valid())
                   ? m_rhiPipelineStateAnimBlend : m_rhiPipelineStateAnim;
    }
    if (transparent && !m_rhiPipelineStateBlend.valid()) {
        std::lock_guard<std::mutex> lock(s_rhiResMutex);
        if (!m_rhiPipelineStateBlend.valid()) {   // double-check
            m_rhiPipelineStateBlend = device->createPipelineState(blendVariantOf(_lastPipelineDesc));
            if (!m_rhiPipelineStateBlend.valid()) {
                ENGINE_LOG_WARN_ONCE("[RHI] blend pipeline creation failed; falls back to opaque");
            }
        }
    }
    if (transparent && m_rhiPipelineStateBlend.valid()) return m_rhiPipelineStateBlend;
    return m_rhiPipelineState;
}

// D5：线框管线（solid 着色器 + PolygonMode::Line）。仅静态布局（动画模型布局不同，不支持）。
void MeshPass::ensureWirePipeline(rhi::IRenderDevice* device, int displayMode) {
    std::lock_guard<std::mutex> lock(s_rhiResMutex);
    if (m_rhiPipelineStateWire.valid()) return;
    rhi::GraphicsPipelineDesc wdesc;
    wdesc.shaders = {
        { rhi::ShaderStage::Vertex,   "vert_wireframe_rhi" },
        { rhi::ShaderStage::Fragment, "frag_wireframe_rhi" },
    };
    wdesc.vertexLayout = _lastPipelineDesc.vertexLayout;   // 复用模型 VB 布局
    wdesc.primitive    = rhi::PrimitiveType::Triangles;
    wdesc.cull         = rhi::CullMode::None;              // 线框不剔除
    wdesc.depth        = { true, displayMode == 1 };       // 着色+边线：深度偏移写深度
    wdesc.blend        = { false };
    wdesc.raster.polygonMode            = rhi::PolygonMode::Line;
    wdesc.raster.depthBiasConstantFactor = (displayMode == 2) ? 2.0f : 0.0f;
    wdesc.raster.depthBiasSlopeFactor    = (displayMode == 2) ? 2.0f : 0.0f;
    wdesc.attachment.samples = RenderSystem::mainTargetSamples(device);   // V3-15 契约
    m_rhiPipelineStateWire = device->createPipelineState(wdesc);
    if (!m_rhiPipelineStateWire.valid()) {
        ENGINE_LOG_WARN_ONCE("[RHI] wireframe pipeline creation failed; falls back to shaded");
    }
}

// D5：线框一遍（bind 线框管线 + 同 VB/IB 重画）。纯线框与"着色+边线"第二遍共用。
// 恒用静态 VB（m_rhiVB）——LOD/动画的 drawVB 只属于着色路径。
void MeshPass::recordWireframePass(rhi::IDeviceContext* cmd, const glm::mat4& vp,
                                   const std::vector<Matrix>& matModel) {
    cmd->bindPipeline(m_rhiPipelineStateWire);
    cmd->setUniform("uViewProj", rhi::UniformValue::fromMat4(glm::value_ptr(vp)));
    const glm::vec4 wc = wireColorOf();
    cmd->setUniform("uColor", rhi::UniformValue::fromVec4(glm::value_ptr(wc)));
    cmd->bindVertexBuffer(m_rhiVB);
    cmd->bindDynamicVertexBuffer(1, matModel.data(),
                                 static_cast<uint32_t>(matModel.size() * sizeof(Matrix)));
    cmd->bindIndexBuffer(m_rhiIB);
    cmd->drawIndexed(static_cast<uint32_t>(m_mesh_data->indices.size()),
                     static_cast<uint32_t>(matModel.size()));
}

// ================= D2: RHI 拾取绘制 =================
// pick 管线（vert_pick_rhi/frag_pick_rhi）：ID 编码色经 push constant 直出，
// 无光照/纹理/FrameData。顶点布局与绘制管线一致（同一套 VB/IB/实例缓冲复用）。
// E4：顶点聚簇简化——按格子把顶点合并成一个代表点，去掉退化三角形。
// 输入输出都是 RHI 的交错布局（pos3+normal3+uv2）。
static void clusterDecimate(const MeshData& md, float gridScale,
                            std::vector<float>& outVerts,
                            std::vector<unsigned int>& outIndices) {
    const size_t vn = md.positions.size();
    outVerts.clear();
    outIndices.clear();
    if (vn == 0 || md.indices.empty()) return;

    glm::vec3 lo = md.positions[0], hi = md.positions[0];
    for (const auto& p : md.positions) {
        lo = glm::min(lo, p);
        hi = glm::max(hi, p);
    }
    const glm::vec3 extent = hi - lo;
    const float diag = std::sqrt(extent.x * extent.x + extent.y * extent.y + extent.z * extent.z);
    const float grid = std::max(diag * gridScale, 1e-5f);
    const float inv = 1.0f / grid;

    std::unordered_map<uint64_t, uint32_t> cellToNew;
    cellToNew.reserve(vn);
    std::vector<uint32_t> remap(vn, 0);

    auto cellKey = [inv](const glm::vec3& p, int32_t& x, int32_t& y, int32_t& z) {
        x = static_cast<int32_t>(std::floor(p.x * inv));
        y = static_cast<int32_t>(std::floor(p.y * inv));
        z = static_cast<int32_t>(std::floor(p.z * inv));
    };

    for (size_t i = 0; i < vn; ++i) {
        int32_t cx, cy, cz;
        cellKey(md.positions[i], cx, cy, cz);
        const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(cx) & 0x1FFFFF) << 42)
                           | (static_cast<uint64_t>(static_cast<uint32_t>(cy) & 0x1FFFFF) << 21)
                           | static_cast<uint64_t>(static_cast<uint32_t>(cz) & 0x1FFFFF);
        auto it = cellToNew.find(key);
        if (it != cellToNew.end()) {
            remap[i] = it->second;
            continue;
        }
        const uint32_t idx = static_cast<uint32_t>(outVerts.size() / 8);
        cellToNew.emplace(key, idx);
        remap[i] = idx;
        const glm::vec3& p = md.positions[i];
        const glm::vec3 n = i < md.normals.size() ? md.normals[i] : glm::vec3(0, 1, 0);
        const glm::vec2 t = i < md.coords.size() ? md.coords[i] : glm::vec2(0);
        outVerts.push_back(p.x); outVerts.push_back(p.y); outVerts.push_back(p.z);
        outVerts.push_back(n.x); outVerts.push_back(n.y); outVerts.push_back(n.z);
        outVerts.push_back(t.x); outVerts.push_back(t.y);
    }

    outIndices.reserve(md.indices.size());
    for (size_t i = 0; i + 2 < md.indices.size(); i += 3) {
        const uint32_t a = remap[md.indices[i]];
        const uint32_t b = remap[md.indices[i + 1]];
        const uint32_t c = remap[md.indices[i + 2]];
        if (a == b || b == c || a == c) continue;   // 退化三角形
        outIndices.push_back(a);
        outIndices.push_back(b);
        outIndices.push_back(c);
    }
}

bool MeshPass::ensureLodGeometry(rhi::IRenderDevice* device) {
    if (m_lodBuilt) return m_rhiVB1.valid() && m_rhiIB1.valid();
    std::lock_guard<std::mutex> lock(s_rhiResMutex);
    if (m_lodBuilt) return m_rhiVB1.valid() && m_rhiIB1.valid();   // double-check
    m_lodBuilt = true;
    const auto& md = m_mesh_data;
    if (!md || md->indices.empty()) return false;

    std::vector<float> verts;
    std::vector<unsigned int> idx;
    clusterDecimate(*md, RenderSystem::getInstance().settings().lodRatio, verts, idx);
    if (idx.empty() || verts.empty()) return false;

    rhi::BufferDesc vb;
    vb.size = static_cast<uint32_t>(verts.size() * sizeof(float));
    vb.usage = rhi::BUF_VERTEX;
    vb.initialData = verts.data();
    m_rhiVB1 = device->createBuffer(vb);

    rhi::BufferDesc ib;
    ib.size = static_cast<uint32_t>(idx.size() * sizeof(unsigned int));
    ib.usage = rhi::BUF_INDEX;
    ib.initialData = idx.data();
    m_rhiIB1 = device->createBuffer(ib);

    m_lod0Tris = static_cast<uint32_t>(md->indices.size() / 3);
    m_lod1Tris = static_cast<uint32_t>(idx.size() / 3);
    ENGINE_LOG_INFO("[LOD] mesh tris %u -> %u (%.0f%%)",
                    m_lod0Tris, m_lod1Tris,
                    m_lod0Tris ? (m_lod1Tris * 100.0f / m_lod0Tris) : 0.0f);
    return m_rhiVB1.valid() && m_rhiIB1.valid();
}

// R1：绑定清单重建——每帧重复的「槽位映射 + 共享缓存查找」只在这里做一次。
// 换贴图（invalidateTexBinds）或首次绘制时重建；其余帧直接用清单。
void MeshPass::ensureTexBinds(rhi::IRenderDevice* device) {
    if (m_texBindsBuilt) return;
    m_texBinds.clear();
    m_flagsNormal = m_flagsMetalrough = m_flagsAo = false;
    static std::map<std::string, rhi::TextureHandle> s_rhiTexShared;      // 路径→句柄（跨对象共享）
    static std::shared_mutex s_texSharedMutex;
    for (const auto& tex : m_material->textures) {
        int slot = -1;
        if (tex.name == "texture_diffuse0")       slot = 0;
        else if (tex.name == "texture_specular0" || tex.name == "texture_metalrough0") slot = 1;
        else if (tex.name == "texture_normal0")   slot = 2;
        else if (tex.name == "texture_ao0")       slot = 5;
        if (slot < 0) continue;
        if (tex.name == "texture_normal0" && m_mesh_data->tangents.empty()) continue;

        rhi::TextureHandle th;
        {
            std::shared_lock<std::shared_mutex> rlock(s_texSharedMutex);
            auto it = s_rhiTexShared.find(tex.filepath);
            if (it != s_rhiTexShared.end()) th = it->second;
        }
        if (!th.valid()) {
            std::unique_lock<std::shared_mutex> wlock(s_texSharedMutex);
            auto it = s_rhiTexShared.find(tex.filepath);
            if (it != s_rhiTexShared.end()) {
                th = it->second;
            } else {
                int tw = 0, thh = 0, ch = 0;
                ImageBuffer data = tex.data;
                if (!data || data->empty()) {
                    data = TextureMng::getInstance().getTextureData(tex.filepath, tw, thh, ch);
                } else {
                    tw = tex.width; thh = tex.height; ch = tex.format;
                }
                if (data && !data->empty() && tw > 0 && thh > 0) {
                    std::vector<unsigned char> rgba;
                    const size_t px = static_cast<size_t>(tw) * thh;
                    rgba.resize(px * 4);
                    for (int y = 0; y < thh; ++y) {
                        const int sy = thh - 1 - y;   // 纵向翻转：UV v=0 为底部
                        for (int x = 0; x < tw; ++x) {
                            const size_t so = (static_cast<size_t>(sy) * tw + x) * ch;
                            const size_t doo = (static_cast<size_t>(y) * tw + x) * 4;
                            if (ch == 4) {
                                rgba[doo+0] = (*data)[so+0]; rgba[doo+1] = (*data)[so+1];
                                rgba[doo+2] = (*data)[so+2]; rgba[doo+3] = (*data)[so+3];
                            } else if (ch == 3) {
                                rgba[doo+0] = (*data)[so+0]; rgba[doo+1] = (*data)[so+1];
                                rgba[doo+2] = (*data)[so+2]; rgba[doo+3] = 255;
                            } else {
                                rgba[doo+0] = rgba[doo+1] = rgba[doo+2] = 255; rgba[doo+3] = 255;
                            }
                        }
                    }
                    rhi::TextureDesc td;
                    td.width = tw; td.height = thh;
                    td.usage = rhi::TEX_SAMPLED;
                    const bool colorTex = tex.name.rfind("texture_diffuse", 0) == 0
                                       || tex.name.rfind("texture_specular", 0) == 0;
                    td.format = colorTex ? rhi::Format::RGBA8_SRGB : rhi::Format::RGBA8_UNorm;
                    td.initialData = rgba.data();
                    th = device->createTexture(td);
                    s_rhiTexShared[tex.filepath] = th;
                }
            }
        }
        if (th.valid()) {
            m_texBinds.push_back({ th, static_cast<uint32_t>(slot), tex.name });
            if (tex.name == "texture_normal0")     m_flagsNormal = true;
            if (tex.name == "texture_metalrough0") m_flagsMetalrough = true;
            if (tex.name == "texture_ao0")         m_flagsAo = true;
        }
    }
    m_texBindsBuilt = true;
}

// R1：材质纹理变化 → 失效绑定缓存（换贴图面板调用；下一次 DrawRHI 重建）
void MeshPass::invalidateTexBinds() {
    m_texBindsBuilt = false;
    m_texBinds.clear();
}

// ================= D8 扩展：选中效果叠加层 =================
// style 1 = 描边（inverted hull：法线外扩 + 只画背面，深度只读）；
// style 2 = 线框叠加（PolygonMode::Line，深度只读）。
// 颜色固定橙（PBR 贴图上依然醒目）；动画模型描边退化为线框（蒙皮描边未做）。
static glm::vec4 selectionColorOf() {
    return glm::vec4(1.0f, 0.55f, 0.1f, 1.0f);   // CAD 常见橙
}

bool MeshPass::drawSelection(rhi::IDeviceContext* cmd, const Matrix& viewProj,
                                const std::vector<Matrix>& matModel, int style) {
    auto* device = RenderSystem::getInstance().rhiDevice();
    if (!device || !cmd) return false;
    ensureGpuResources(device);
    if (!m_rhiVB.valid() || !m_rhiIB.valid()) return false;

    // H1：按需扩容
    if (!ensureInstanceCapacity(device, matModel.size())) return false;

    const bool anim = hasBones();
    const bool wireStyle = (style != 1) || anim;   // 动画模型一律线框
    glm::mat4 vp = Matrix::toMatrix(viewProj);
    const glm::vec4 selColor = selectionColorOf();

    if (!wireStyle) {
        // ---- 描边（inverted hull）----
        if (!m_rhiOutlinePipeline.valid()) {
            rhi::GraphicsPipelineDesc odesc;
            odesc.shaders = {
                { rhi::ShaderStage::Vertex,   "vert_outline_rhi" },
                { rhi::ShaderStage::Fragment, "frag_outline_rhi" },
            };
            odesc.vertexLayout = _lastPipelineDesc.vertexLayout;
            odesc.primitive = rhi::PrimitiveType::Triangles;
            odesc.cull      = rhi::CullMode::Front;          // 只画背面 → 轮廓
            odesc.depth     = { true, false };               // 深度只读：被遮挡处不出描边
            odesc.blend     = { false };
            odesc.attachment.samples = RenderSystem::mainTargetSamples(device);   // V3-15 契约
            m_rhiOutlinePipeline = device->createPipelineState(odesc);
            if (!m_rhiOutlinePipeline.valid()) {
                ENGINE_LOG_WARN_ONCE("[SEL] outline pipeline creation failed");
                return false;
            }
        }
        cmd->bindPipeline(m_rhiOutlinePipeline);
        cmd->setUniform("uViewProj", rhi::UniformValue::fromMat4(glm::value_ptr(vp)));
        const float outlineParams[4] = { 0.035f, 0.0f, 0.0f, 0.0f };   // x=描边宽度（世界单位）
        cmd->setUniform("uClipPlane", rhi::UniformValue::fromVec4(outlineParams));
        cmd->setUniform("uColor", rhi::UniformValue::fromVec4(glm::value_ptr(selColor)));
    } else {
        // ---- 线框叠加 ----
        if (anim && !m_rhiWirePipelineAnim.valid()) {
            if (!ensureAnimResources(device)) return false;
            rhi::GraphicsPipelineDesc wdesc = _animPipelineDesc;
            wdesc.shaders = {
                { rhi::ShaderStage::Vertex,   "vert_wireframe_rhi_anim" },
                { rhi::ShaderStage::Fragment, "frag_wireframe_rhi" },
            };
            wdesc.vertexLayout.stride = 16 * sizeof(float);
            wdesc.vertexLayout.attributes = {
                { 0, rhi::VertexFormat::Float3, 0,  false },
                { 1, rhi::VertexFormat::Float3, 12, false },
                { 2, rhi::VertexFormat::Float2, 24, false },
                { 3, rhi::VertexFormat::Float4, 32, false },
                { 4, rhi::VertexFormat::Float4, 48, false },
                { 5, rhi::VertexFormat::Float4, 0,  true },
                { 6, rhi::VertexFormat::Float4, 16, true },
                { 7, rhi::VertexFormat::Float4, 32, true },
                { 8, rhi::VertexFormat::Float4, 48, true },
            };
            wdesc.primitive = rhi::PrimitiveType::Triangles;
            wdesc.cull      = rhi::CullMode::None;
            wdesc.depth     = { true, false };
            wdesc.blend     = { false };
            wdesc.raster.polygonMode = rhi::PolygonMode::Line;
            m_rhiWirePipelineAnim = device->createPipelineState(wdesc);
            if (!m_rhiWirePipelineAnim.valid()) {
                ENGINE_LOG_WARN_ONCE("[SEL] anim wire pipeline creation failed");
                return false;
            }
        }
        if (!anim && !m_rhiSelWirePipeline.valid()) {
            rhi::GraphicsPipelineDesc wdesc;
            wdesc.shaders = {
                { rhi::ShaderStage::Vertex,   "vert_wireframe_rhi" },
                { rhi::ShaderStage::Fragment, "frag_wireframe_rhi" },
            };
            wdesc.vertexLayout = _lastPipelineDesc.vertexLayout;
            wdesc.primitive = rhi::PrimitiveType::Triangles;
            wdesc.cull      = rhi::CullMode::None;
            wdesc.depth     = { true, false };
            wdesc.blend     = { false };
            wdesc.raster.polygonMode = rhi::PolygonMode::Line;
            wdesc.attachment.samples = RenderSystem::mainTargetSamples(device);   // V3-15 契约
            m_rhiSelWirePipeline = device->createPipelineState(wdesc);
            if (!m_rhiSelWirePipeline.valid()) {
                ENGINE_LOG_WARN_ONCE("[SEL] wire pipeline creation failed");
                return false;
            }
        }
        const rhi::PipelineStateHandle wirePipe = anim ? m_rhiWirePipelineAnim : m_rhiSelWirePipeline;
        if (!wirePipe.valid()) return false;
        cmd->bindPipeline(wirePipe);
        cmd->setUniform("uViewProj", rhi::UniformValue::fromMat4(glm::value_ptr(vp)));
        cmd->setUniform("uColor", rhi::UniformValue::fromVec4(glm::value_ptr(selColor)));
    }

    if (anim) {
        if (!ensureAnimResources(device)) return false;
        cmd->setBoneData(m_matBone->data(),
                         static_cast<uint32_t>(boneCount() * sizeof(glm::mat4)));
        cmd->bindVertexBuffer(m_rhiVBAnim);
    } else {
        cmd->bindVertexBuffer(m_rhiVB);
    }
    cmd->bindDynamicVertexBuffer(1, matModel.data(),
                                  static_cast<uint32_t>(matModel.size() * sizeof(Matrix)));
    cmd->bindIndexBuffer(m_rhiIB);
    cmd->drawIndexed(static_cast<uint32_t>(m_mesh_data->indices.size()),
                     static_cast<uint32_t>(matModel.size()));
    return true;
}

// ================= v5：帧图 emit（Build 期；与上面两条录制路径逐段同源）=================

// drawImpl 的 Build 版：du 组装/LOD/SRB/骨骼逐行同源；差异仅在——
// uniform 进 arena（下标）、实例矩阵进 arena I 区（不建 legacy 实例缓冲）、
// 步级常量由 ScenePass 在步上 pack（此处不碰 [0,64)）。
bool MeshPass::emitScenePacket(rhi::DrawList& list, uint32_t tile, rhi::StepSlot slot,
                               rhi::IRenderDevice* device, const Matrix& viewProj,
                               const std::vector<Matrix>& matModel,
                               uint32_t flags, float opacity) {
    auto& rs = RenderSystem::getInstance();
    if (!device || matModel.empty()) return false;

    const bool anim = hasBones();
    ensureGpuResources(device);
    if (!m_rhiPipelineState.valid() || !m_rhiVB.valid() || !m_rhiIB.valid()) return false;
    if (anim && !ensureAnimResources(device)) return false;

    // LOD（E4）：与 drawImpl 同判据
    rhi::BufferHandle drawVB = anim ? m_rhiVBAnim : m_rhiVB;
    rhi::BufferHandle drawIB = m_rhiIB;
    uint32_t drawIndexCount = static_cast<uint32_t>(m_mesh_data->indices.size());
    {
        const auto& st = rs.settings();
        if (!anim && st.lodEnabled && !matModel.empty()) {
            const float* m0 = matModel[0].buffer();
            const glm::vec3 center(m0[12], m0[13], m0[14]);
            const glm::vec3 d = center - rs.activeCameraPos();
            if (std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z) > st.lodDistance
                && ensureLodGeometry(device)) {
                drawVB = m_rhiVB1;
                drawIB = m_rhiIB1;
                drawIndexCount = m_lod1Tris * 3;
            }
        }
    }

    const bool transparent = (opacity < 0.999f);
    rhi::PipelineStateHandle pipe = ensureDrawPipeline(device, anim, transparent);

    // D5：显示模式（着色 / 线框 / 着色+边线）——与 drawImpl 分支同源。
    // 线框管线仅静态布局（动画模型不建，恒着色）。
    const int displayMode = rs.settings().displayMode;
    if (displayMode != 0 && !anim && !m_rhiPipelineStateWire.valid()) {
        ensureWirePipeline(device, displayMode);
    }
    if (displayMode == 1 && m_rhiPipelineStateWire.valid()) {
        // ---- 纯线框（替代着色；恒静态 VB，同 recordWireframePass）----
        if (emitWireframePacket(list, tile, slot, device, viewProj, matModel)) {
            return true;
        }
        return false;   // 线框包失败 → 整帧回退
    }

    // ---- 绘制级 uniform（与 drawImpl 逐行同源）----
    engine::DrawUniforms du{};
    auto light = Light::GlobalLight();
    du.lightPosition_isOpen = glm::vec4(light.position,
                                        (flags & DrawOption::LIGHT_OPEN) ? 1.0f : 0.0f);
    du.lightDirection_cosTheta = glm::vec4(light.direction, light.cosTheta);
    du.lightAmbient  = glm::vec4(light.ambient, 0);
    du.lightDiffuse  = glm::vec4(light.diffuse, 0);
    du.lightSpecular = glm::vec4(light.specular, 0);
    du.cameraPos     = glm::vec4(Camera::GetCamera().getPossition(), 0);
    du.materialAmbient  = m_material->ambient;
    du.materialDiffuse  = m_material->diffuse;
    du.materialSpecular = m_material->specular;
    du.materialParams   = glm::vec4(m_material->metallic, m_material->roughness, 0, m_material->ao);
    const rhi::TextureHandle shadowTex = rs.shadowTexture();
    du.lightVP = Matrix::toMatrix(rs.shadowLightVP());
    du.misc    = glm::vec4(opacity, shadowTex.valid() ? 1.0f : 0.0f, 0.0f, 0.0f);

    ensureTexBinds(device);
    // SRB 查包（Build 期主线程；与 drawImpl 同缓存同锁）
    rhi::ShaderBindingHandle srb{};
    {
        std::lock_guard<std::mutex> lk(m_srbMutex);
        auto it = m_srbByPipe.find(pipe.id);
        if (it == m_srbByPipe.end()) {
            rhi::ShaderBindingDesc sd{};
            for (const auto& tb : m_texBinds) {
                if (tb.slot < 4) {
                    sd.textures[tb.slot] = tb.th;
                    sd.textureCount = std::max(sd.textureCount, tb.slot + 1);
                }
            }
            srb = device->createShaderBinding(pipe, sd);
            m_srbByPipe[pipe.id] = srb;
        } else {
            srb = it->second;
        }
    }

    rhi::DrawPacket p{};
    p.pipeline      = pipe;
    p.srb           = srb;
    p.dynTex        = shadowTex;                       // 槽 4：逐帧阴影贴图
    p.vb            = drawVB;
    p.ib            = drawIB;

    // 步级常量 uViewProj（mat4@0，幂等写入 stepPush）：同一相机同一步内所有
    // model 值相同，重复 pack 无害——这一步是"决定"在 Build 期的落点，缺失则
    // stepPush 全零、整个步的绘制用零投影矩阵（画出错位置/消失）。
    device->packStepUniform(pipe, "uViewProj",
                            rhi::UniformValue::fromMat4(glm::value_ptr(Matrix::toMatrix(viewProj))),
                            list.stepMutable(tile, slot));
    p.indexCount    = drawIndexCount;
    p.instanceCount = static_cast<uint32_t>(matModel.size());
    p.uniforms      = list.allocator.allocUniforms(&du, sizeof(du));
    p.instances     = list.allocator.allocInstances(matModel.data(),
                          static_cast<uint32_t>(matModel.size() * sizeof(Matrix)));
    if (anim) {
        p.bones = list.allocator.allocBones(m_matBone->data(),
                                         static_cast<uint32_t>(boneCount() * sizeof(glm::mat4)));
    }
    // 每对象 push 段 [64,128)：uClipPlane/uHighlight/uHover（与 drawImpl 同值同序）
    {
        uint8_t block[rhi::kPushObjectSize] = {};
        bool any = false;
        const auto& st = rs.settings();
        const glm::vec4 clipPlane = st.clipPlaneEnabled
            ? glm::vec4(st.clipPlaneNormal[0], st.clipPlaneNormal[1],
                        st.clipPlaneNormal[2], st.clipPlaneDistance)
            : glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
        if (device->packDrawUniform(pipe, "uClipPlane",
                                    rhi::UniformValue::fromVec4(glm::value_ptr(clipPlane)), block)) any = true;
        const glm::vec4 hl = highlightValueOf(flags);
        if (device->packDrawUniform(pipe, "uHighlight",
                                    rhi::UniformValue::fromVec4(glm::value_ptr(hl)), block)) any = true;
        const glm::vec4 hv = hoverValueOf(flags);
        if (device->packDrawUniform(pipe, "uHover",
                                    rhi::UniformValue::fromVec4(glm::value_ptr(hv)), block)) any = true;
        p.pushOff = any ? list.allocator.allocPush(block, sizeof(block)) : 0;
    }
    list.stepMutable(tile, slot).draws.push_back(std::move(p));
    // D5：着色+边线 —— 第二遍线框包（静态；深度偏移已在管线里，同 drawImpl）。
    // E6：动画模型跳过（线框布局是静态的，会画出 bind pose）。
    if (displayMode == 2 && !anim && m_rhiPipelineStateWire.valid()) {
        if (!emitWireframePacket(list, tile, slot, device, viewProj, matModel)) return false;
    }
    return true;
}

// recordWireframePass 的 Build 版（D5：纯线框与"着色+边线"第二遍共用）。
// 恒静态 VB（m_rhiVB）——LOD/动画的 drawVB 只属于着色路径，同 legacy。
// 返回 false = 资源不可用 → 调用方整帧回退。
bool MeshPass::emitWireframePacket(rhi::DrawList& list, uint32_t tile, rhi::StepSlot slot,
                                   rhi::IRenderDevice* device, const Matrix& viewProj,
                                   const std::vector<Matrix>& matModel) {
    if (!m_rhiPipelineStateWire.valid() || !m_rhiVB.valid() || !m_rhiIB.valid()) return false;
    if (matModel.empty()) return false;

    rhi::RenderStep& st = list.stepMutable(tile, slot);
    device->packStepUniform(m_rhiPipelineStateWire, "uViewProj",
                            rhi::UniformValue::fromMat4(glm::value_ptr(Matrix::toMatrix(viewProj))), st);

    rhi::DrawPacket p{};
    p.pipeline      = m_rhiPipelineStateWire;
    p.vb            = m_rhiVB;
    p.ib            = m_rhiIB;
    p.indexCount    = static_cast<uint32_t>(m_mesh_data->indices.size());
    p.instanceCount = static_cast<uint32_t>(matModel.size());
    p.instances     = list.allocator.allocInstances(matModel.data(),
                          static_cast<uint32_t>(matModel.size() * sizeof(Matrix)));
    {
        const glm::vec4 wc = wireColorOf();
        uint8_t block[rhi::kPushObjectSize] = {};
        if (device->packDrawUniform(m_rhiPipelineStateWire, "uColor",
                                    rhi::UniformValue::fromVec4(glm::value_ptr(wc)), block)) {
            p.pushOff = list.allocator.allocPush(block, sizeof(block));
        }
    }
    st.draws.push_back(std::move(p));
    return true;
}

// drawShadow 的 Build 版（uLightMat 是步级常量——由 ShadowPass pack 在步上）。
bool MeshPass::emitShadowPacket(rhi::DrawList& list, rhi::StepSlot slot, rhi::IRenderDevice* device,
                               rhi::PipelineStateHandle shadowPipeline, const Matrix& lightVP,
                               const std::vector<Matrix>& matModel) {
    (void)lightVP;
    if (!device || !shadowPipeline.valid() || matModel.empty()) return false;
    ensureGpuResources(device);
    if (!m_rhiVB.valid() || !m_rhiIB.valid()) return false;

    // E6：动画影子跟随（蒙皮深度管线；资源不可用退 bind pose——与 drawShadow 同）
    rhi::BufferHandle drawVB = m_rhiVB;
    if (hasBones() && ensureAnimResources(device) && !m_rhiShadowPipelineAnim.valid()) {
        std::lock_guard<std::mutex> lock(s_rhiResMutex);
        if (!m_rhiShadowPipelineAnim.valid()) {
            rhi::GraphicsPipelineDesc sdesc;
            sdesc.shaders = {
                { rhi::ShaderStage::Vertex,   "vert_shadow_rhi_anim" },
                { rhi::ShaderStage::Fragment, "frag_shadow_rhi" },
            };
            sdesc.vertexLayout.stride = 16 * sizeof(float);
            sdesc.vertexLayout.instanceStride = sizeof(Matrix);
            sdesc.vertexLayout.attributes = {
                { 0, rhi::VertexFormat::Float3, 0,  false },
                { 1, rhi::VertexFormat::Float3, 12, false },
                { 2, rhi::VertexFormat::Float2, 24, false },
                { 3, rhi::VertexFormat::Float4, 32, false },
                { 4, rhi::VertexFormat::Float4, 48, false },
                { 5, rhi::VertexFormat::Float4, 0,  true },
                { 6, rhi::VertexFormat::Float4, 16, true },
                { 7, rhi::VertexFormat::Float4, 32, true },
                { 8, rhi::VertexFormat::Float4, 48, true },
            };
            sdesc.primitive = rhi::PrimitiveType::Triangles;
            sdesc.cull      = rhi::CullMode::Back;
            sdesc.depth     = { true, true };
            sdesc.attachment.colorCount  = 0;
            sdesc.attachment.depthFormat = rhi::Format::Depth32F;
            m_rhiShadowPipelineAnim = device->createPipelineState(sdesc);
        }
    }
    const bool animShadow = hasBones() && m_rhiShadowPipelineAnim.valid();
    if (animShadow) {
        shadowPipeline = m_rhiShadowPipelineAnim;
        drawVB = m_rhiVBAnim;
        // uLightMat 的步级常量条目按「管线」登记（ShadowPass 只 pack 了静态影子
        // 管线）。VK 共享 pipelineLayout，步级 push 一次全管线生效；GL 的
        // glUniform 存在 program 对象上——动画影子管线必须有自己的条目，
        // 否则 GL 翻译器喂不到，影子蒙皮用零光空间矩阵（影子错位/自阴影错）。
        // 重复 pack 幂等（同字节写同偏移），VK 侧无感。
        device->packStepUniform(shadowPipeline, "uLightMat",
                                rhi::UniformValue::fromMat4(
                                    glm::value_ptr(Matrix::toMatrix(lightVP))),
                                list.stepMutable(slot));
    }

    rhi::DrawPacket p{};
    p.pipeline      = shadowPipeline;
    p.vb            = drawVB;
    p.ib            = m_rhiIB;
    p.indexCount    = static_cast<uint32_t>(m_mesh_data->indices.size());
    p.instanceCount = static_cast<uint32_t>(matModel.size());
    p.instances     = list.allocator.allocInstances(matModel.data(),
                          static_cast<uint32_t>(matModel.size() * sizeof(Matrix)));
    if (animShadow) {
        p.bones = list.allocator.allocBones(m_matBone->data(),
                                         static_cast<uint32_t>(boneCount() * sizeof(glm::mat4)));
    }
    list.stepMutable(slot).draws.push_back(std::move(p));
    return true;
}

// drawSelection 的 Build 版（管线/资源惰性创建与 drawSelection 逐行同款；
// uniform 进步常量/每对象块，实例/骨骼进 arena）。
bool MeshPass::emitSelectionPacket(rhi::DrawList& list, uint32_t tile, rhi::StepSlot slot,
                                   rhi::IRenderDevice* device, const Matrix& viewProj,
                                   const std::vector<Matrix>& matModel, int style) {
    if (!device) return false;
    ensureGpuResources(device);
    if (!m_rhiVB.valid() || !m_rhiIB.valid()) return false;
    if (matModel.empty()) return false;

    const bool anim = hasBones();
    const bool wireStyle = (style != 1) || anim;   // 动画模型一律线框（同 drawSelection）

    if (!wireStyle) {
        // ---- 描边（inverted hull）----
        if (!m_rhiOutlinePipeline.valid()) {
            rhi::GraphicsPipelineDesc odesc;
            odesc.shaders = {
                { rhi::ShaderStage::Vertex,   "vert_outline_rhi" },
                { rhi::ShaderStage::Fragment, "frag_outline_rhi" },
            };
            odesc.vertexLayout = _lastPipelineDesc.vertexLayout;
            odesc.primitive = rhi::PrimitiveType::Triangles;
            odesc.cull      = rhi::CullMode::Front;          // 只画背面 → 轮廓
            odesc.depth     = { true, false };               // 深度只读：被遮挡处不出描边
            odesc.blend     = { false };
            odesc.attachment.samples = RenderSystem::mainTargetSamples(device);   // V3-15 契约
            m_rhiOutlinePipeline = device->createPipelineState(odesc);
            if (!m_rhiOutlinePipeline.valid()) {
                ENGINE_LOG_WARN_ONCE("[SEL] outline pipeline creation failed");
                return false;
            }
        }
    } else {
        // ---- 线框叠加 ----
        if (anim && !m_rhiWirePipelineAnim.valid()) {
            if (!ensureAnimResources(device)) return false;
            rhi::GraphicsPipelineDesc wdesc = _animPipelineDesc;
            wdesc.shaders = {
                { rhi::ShaderStage::Vertex,   "vert_wireframe_rhi_anim" },
                { rhi::ShaderStage::Fragment, "frag_wireframe_rhi" },
            };
            wdesc.vertexLayout.stride = 16 * sizeof(float);
            wdesc.vertexLayout.attributes = {
                { 0, rhi::VertexFormat::Float3, 0,  false },
                { 1, rhi::VertexFormat::Float3, 12, false },
                { 2, rhi::VertexFormat::Float2, 24, false },
                { 3, rhi::VertexFormat::Float4, 32, false },
                { 4, rhi::VertexFormat::Float4, 48, false },
                { 5, rhi::VertexFormat::Float4, 0,  true },
                { 6, rhi::VertexFormat::Float4, 16, true },
                { 7, rhi::VertexFormat::Float4, 32, true },
                { 8, rhi::VertexFormat::Float4, 48, true },
            };
            wdesc.primitive = rhi::PrimitiveType::Triangles;
            wdesc.cull      = rhi::CullMode::None;
            wdesc.depth     = { true, false };
            wdesc.blend     = { false };
            wdesc.raster.polygonMode = rhi::PolygonMode::Line;
            m_rhiWirePipelineAnim = device->createPipelineState(wdesc);
            if (!m_rhiWirePipelineAnim.valid()) {
                ENGINE_LOG_WARN_ONCE("[SEL] anim wire pipeline creation failed");
                return false;
            }
        }
        if (!anim && !m_rhiSelWirePipeline.valid()) {
            rhi::GraphicsPipelineDesc wdesc;
            wdesc.shaders = {
                { rhi::ShaderStage::Vertex,   "vert_wireframe_rhi" },
                { rhi::ShaderStage::Fragment, "frag_wireframe_rhi" },
            };
            wdesc.vertexLayout = _lastPipelineDesc.vertexLayout;
            wdesc.primitive = rhi::PrimitiveType::Triangles;
            wdesc.cull      = rhi::CullMode::None;
            wdesc.depth     = { true, false };
            wdesc.blend     = { false };
            wdesc.raster.polygonMode = rhi::PolygonMode::Line;
            wdesc.attachment.samples = RenderSystem::mainTargetSamples(device);   // V3-15 契约
            m_rhiSelWirePipeline = device->createPipelineState(wdesc);
            if (!m_rhiSelWirePipeline.valid()) {
                ENGINE_LOG_WARN_ONCE("[SEL] wire pipeline creation failed");
                return false;
            }
        }
    }
    const rhi::PipelineStateHandle pipe = wireStyle
        ? (anim ? m_rhiWirePipelineAnim : m_rhiSelWirePipeline)
        : m_rhiOutlinePipeline;
    if (!pipe.valid()) return false;

    rhi::RenderStep& st = list.stepMutable(tile, slot);
    device->packStepUniform(pipe, "uViewProj",
                            rhi::UniformValue::fromMat4(glm::value_ptr(Matrix::toMatrix(viewProj))), st);

    rhi::DrawPacket p{};
    p.pipeline      = pipe;
    p.vb            = anim ? m_rhiVBAnim : m_rhiVB;
    p.ib            = m_rhiIB;
    p.indexCount    = static_cast<uint32_t>(m_mesh_data->indices.size());
    p.instanceCount = static_cast<uint32_t>(matModel.size());
    p.instances     = list.allocator.allocInstances(matModel.data(),
                          static_cast<uint32_t>(matModel.size() * sizeof(Matrix)));
    if (anim) {
        if (!ensureAnimResources(device)) return false;
        p.bones = list.allocator.allocBones(m_matBone->data(),
                                         static_cast<uint32_t>(boneCount() * sizeof(glm::mat4)));
    }
    {   // 每对象 push 段：描边宽度（uClipPlane 复用，同 drawSelection）+ 描边色
        const glm::vec4 selColor = selectionColorOf();
        uint8_t block[rhi::kPushObjectSize] = {};
        bool any = false;
        if (!wireStyle) {
            const float outlineParams[4] = { 0.035f, 0.0f, 0.0f, 0.0f };   // x=描边宽度（世界单位）
            any |= device->packDrawUniform(pipe, "uClipPlane",
                                           rhi::UniformValue::fromVec4(outlineParams), block);
        }
        any |= device->packDrawUniform(pipe, "uColor",
                                       rhi::UniformValue::fromVec4(glm::value_ptr(selColor)), block);
        if (any) p.pushOff = list.allocator.allocPush(block, sizeof(block));
    }
    st.draws.push_back(std::move(p));
    return true;
}

// drawPick 的 Build 版（ID 色直出进拾取 RT；sRGB 编码还原约定与 drawPick 一致）
bool MeshPass::emitPickPacket(rhi::DrawList& list, uint32_t tile, rhi::StepSlot slot,
                              rhi::IRenderDevice* device,
                              rhi::PipelineStateHandle pickPipeline, const Matrix& viewProj,
                              const std::vector<Matrix>& matModel, uint16_t pickID) {
    if (!device || !pickPipeline.valid()) return false;
    ensureGpuResources(device);
    if (!m_rhiVB.valid() || !m_rhiIB.valid()) return false;
    if (matModel.empty()) return false;

    rhi::RenderStep& st = list.stepMutable(tile, slot);
    device->packStepUniform(pickPipeline, "uViewProj",
                            rhi::UniformValue::fromMat4(glm::value_ptr(Matrix::toMatrix(viewProj))), st);

    rhi::DrawPacket p{};
    p.pipeline      = pickPipeline;
    p.vb            = m_rhiVB;
    p.ib            = m_rhiIB;
    p.indexCount    = static_cast<uint32_t>(m_mesh_data->indices.size());
    p.instanceCount = static_cast<uint32_t>(matModel.size());
    p.instances     = list.allocator.allocInstances(matModel.data(),
                          static_cast<uint32_t>(matModel.size() * sizeof(Matrix)));
    {   // ID 编码 → uPickColor（pick RT 为 sRGB 格式：byte→linear→byte 恒等）
        const float r = color::srgbToLinear(static_cast<float>(pickID & 0xFF) / 255.0f);
        const float g = color::srgbToLinear(static_cast<float>((pickID >> 8) & 0xFF) / 255.0f);
        const float pickColor[4] = { r, g, 0.0f, 1.0f };
        uint8_t block[rhi::kPushObjectSize] = {};
        if (device->packDrawUniform(pickPipeline, "uPickColor",
                                    rhi::UniformValue::fromVec4(pickColor), block)) {
            p.pushOff = list.allocator.allocPush(block, sizeof(block));
        }
    }
    st.draws.push_back(std::move(p));
    return true;
}

bool MeshPass::drawShadow(rhi::IDeviceContext* cmd, rhi::PipelineStateHandle shadowPipeline,
                             const Matrix& lightVP, const std::vector<Matrix>& matModel) {
    auto& rs = RenderSystem::getInstance();
    auto* device = rs.rhiDevice();
    if (!device || !cmd || !shadowPipeline.valid()) return false;

    ensureGpuResources(device);
    if (!m_rhiVB.valid() || !m_rhiIB.valid()) return false;
    const auto& md = m_mesh_data;

    // H1：按需扩容
    if (!ensureInstanceCapacity(device, matModel.size())) return false;

    // E6：动画模型影子跟随——蒙皮顶点进深度图（静态管线/静态 VB 只能出 bind pose）
    rhi::BufferHandle drawVB = m_rhiVB;
    if (hasBones() && !ensureAnimResources(device)) {
        // 蒙皮资源不可用：退回 bind pose（静态 VB），仍可投影
    } else if (hasBones()) {
        if (!m_rhiShadowPipelineAnim.valid()) {
            std::lock_guard<std::mutex> lock(s_rhiResMutex);
            if (!m_rhiShadowPipelineAnim.valid()) {   // double-check
                rhi::GraphicsPipelineDesc sdesc;
                sdesc.shaders = {
                    { rhi::ShaderStage::Vertex,   "vert_shadow_rhi_anim" },
                    { rhi::ShaderStage::Fragment, "frag_shadow_rhi" },
                };
                sdesc.vertexLayout.stride = 16 * sizeof(float);
                sdesc.vertexLayout.instanceStride = sizeof(Matrix);
                sdesc.vertexLayout.attributes = {
                    { 0, rhi::VertexFormat::Float3, 0,  false },
                    { 1, rhi::VertexFormat::Float3, 12, false },
                    { 2, rhi::VertexFormat::Float2, 24, false },
                    { 3, rhi::VertexFormat::Float4, 32, false },
                    { 4, rhi::VertexFormat::Float4, 48, false },
                    { 5, rhi::VertexFormat::Float4, 0,  true },
                    { 6, rhi::VertexFormat::Float4, 16, true },
                    { 7, rhi::VertexFormat::Float4, 32, true },
                    { 8, rhi::VertexFormat::Float4, 48, true },
                };
                sdesc.primitive = rhi::PrimitiveType::Triangles;
                sdesc.cull      = rhi::CullMode::Back;
                sdesc.depth     = { true, true };
                sdesc.attachment.colorCount  = 0;
                sdesc.attachment.depthFormat = rhi::Format::Depth32F;
                m_rhiShadowPipelineAnim = device->createPipelineState(sdesc);
            }
        }
        if (m_rhiShadowPipelineAnim.valid()) {
            shadowPipeline = m_rhiShadowPipelineAnim;
            drawVB = m_rhiVBAnim;
        }
    }

    cmd->bindPipeline(shadowPipeline);
    // 矩阵已在渲染侧做过 Reversed-Z 修正（与深度比较约定一致）
    glm::mat4 lvp = Matrix::toMatrix(lightVP);
    cmd->setUniform("uLightMat", rhi::UniformValue::fromMat4(glm::value_ptr(lvp)));

    // E6：动画模型影子跟随——骨骼矩阵与顶点一同上传
    const bool animShadow = hasBones() && m_rhiShadowPipelineAnim.valid();
    if (animShadow) {
        cmd->setBoneData(m_matBone->data(),
                         static_cast<uint32_t>(boneCount() * sizeof(glm::mat4)));
    }

    cmd->bindVertexBuffer(drawVB, 0);
    cmd->bindDynamicVertexBuffer(1, matModel.data(),
                                 static_cast<uint32_t>(matModel.size() * sizeof(Matrix)));
    cmd->bindIndexBuffer(m_rhiIB);
    cmd->drawIndexed(static_cast<uint32_t>(md->indices.size()),
                     static_cast<uint32_t>(matModel.size()));
    return true;
}

bool MeshPass::drawPick(rhi::IDeviceContext* cmd, rhi::PipelineStateHandle pickPipeline,
                           const Matrix& viewProj, const std::vector<Matrix>& matModel,
                           uint16_t pickID) {
    auto& rs = RenderSystem::getInstance();
    auto* device = rs.rhiDevice();
    if (!device || !cmd || !pickPipeline.valid()) return false;

    ensureGpuResources(device);
    if (!m_rhiVB.valid() || !m_rhiIB.valid()) return false;
    const auto& md = m_mesh_data;

    // 实例矩阵刷新（与 drawImpl 相同的容量保护）
    const uint32_t instBytes = static_cast<uint32_t>(matModel.size() * sizeof(Matrix));
    if (matModel.size() * sizeof(Matrix) > 64 * 4) {
        ENGINE_LOG_WARN_ONCE("[RHI] pick: instance count exceeds buffer capacity");
        return false;
    }

    cmd->bindPipeline(pickPipeline);

    // uViewProj → push constant offset 0
    glm::mat4 vp = Matrix::toMatrix(viewProj);
    cmd->setUniform("uViewProj", rhi::UniformValue::fromMat4(glm::value_ptr(vp)));

    // ID 编码 → uPickColor。pick RT 是 sRGB 格式（BGRA8_SRGB，与管线烘焙格式兼容），
    // 写入会做 linear→sRGB 编码：传 srgbToLinear(byte/255) 才能在 8bit 精度下
    // 精确还原（byte→linear→byte 恒等）；alpha 不编码，1.0 直存 255。
    const float r = color::srgbToLinear(static_cast<float>(pickID & 0xFF) / 255.0f);
    const float g = color::srgbToLinear(static_cast<float>((pickID >> 8) & 0xFF) / 255.0f);
    const float pickColor[4] = { r, g, 0.0f, 1.0f };
    cmd->setUniform("uPickColor", rhi::UniformValue::fromVec4(pickColor));

    cmd->bindVertexBuffer(m_rhiVB, 0);
    cmd->bindDynamicVertexBuffer(1, matModel.data(),
                                  static_cast<uint32_t>(matModel.size() * sizeof(Matrix)));
    cmd->bindIndexBuffer(m_rhiIB);
    cmd->drawIndexed(static_cast<uint32_t>(md->indices.size()),
                     static_cast<uint32_t>(matModel.size()));
    return true;
}
