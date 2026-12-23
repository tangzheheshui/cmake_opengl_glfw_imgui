//
//  GLDeviceResources.cpp -- GL 后端资源创建/销毁（buffer/texture/pipeline/
//  sampler/renderTarget/readback）。帧生命周期与设备信息见 GLDevice.cpp；
//  与 VK 后端的 VulkanDeviceResources/Texture 分文件约定对齐。
//
#include "GLDevice.h"
#include "GLCommandList.h"
#include "rhi/FormatInfo.h"
#include "log/LogMacros.h"
#include "GLDeviceInternal.h"
#include <algorithm>
#include <memory>
#include <string>

namespace rhi {

static GLenum glWrapOf(WrapMode m) {
    switch (m) {
        case WrapMode::Repeat:      return GL_REPEAT;
        case WrapMode::ClampToEdge: return GL_CLAMP_TO_EDGE;
        case WrapMode::Mirror:      return GL_MIRRORED_REPEAT;
    }
    return GL_REPEAT;
}

// B2：minFilter × mipFilter 组合成 GL 四档 mipmap 过滤（与 VK 端
// minFilter/mipmapMode 两字段一一对应；无 mip 链的纹理请勿使用 *MIPMAP* 档，
// 否则纹理按"不完整"处理采样为黑）
static GLenum glMinFilterOf(FilterMode minF, FilterMode mipF) {
    const bool nearestLevel = (minF == FilterMode::Nearest);
    const bool nearestMip   = (mipF == FilterMode::Nearest);
    if (nearestLevel && nearestMip) return GL_NEAREST_MIPMAP_NEAREST;
    if (!nearestLevel && nearestMip) return GL_LINEAR_MIPMAP_NEAREST;
    if (nearestLevel && !nearestMip) return GL_NEAREST_MIPMAP_LINEAR;
    return GL_LINEAR_MIPMAP_LINEAR;
}

static std::string shaderFileOf(const GraphicsPipelineDesc& desc, ShaderStage stage) {
    for (const auto& s : desc.shaders) {
        if (s.stage == stage) return s.path;
    }
    return "";
}
BufferHandle GLDevice::createBuffer(const BufferDesc& desc) {
    GLBuffer buf;
    buf.size  = desc.size;
    buf.usage = desc.usage;
    glGenBuffers(1, &buf.id);
    glBindBuffer(GL_ARRAY_BUFFER, buf.id);
    GLenum target = (desc.usage & BUF_INDEX) ? GL_ELEMENT_ARRAY_BUFFER : GL_ARRAY_BUFFER;
    // GL 的 target 只影响绑定槽位，数据本身与 target 无关，这里统一用 ARRAY_BUFFER 创建
    glBufferData(GL_ARRAY_BUFFER, desc.size, desc.initialData,
                 (desc.usage & BUF_CPU_WRITE) ? GL_DYNAMIC_DRAW : GL_STATIC_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    (void)target;

    RhiHandle base = _buffers.alloc(std::move(buf));
    BufferHandle h; h.id = base.id; h.gen = base.gen;
    return h;
}

TextureHandle GLDevice::createTexture(const TextureDesc& desc) {
    GLTexture tex;
    glGenTextures(1, &tex.id);

    const FormatInfo& fi = FormatInfo::of(desc.format);
    const GLenum internalFmt = static_cast<GLenum>(fi.glInternalFormat());
    const GLenum dataFmt     = static_cast<GLenum>(fi.glDataFormat());
    const GLenum dataType    = static_cast<GLenum>(fi.glDataType());

    // V3-0：上传逐字节假定紧排（R8 / 非 4 倍数宽度会错位）。GL 默认
    // GL_UNPACK_ALIGNMENT=4，只对本 Width*4 对齐安全。入口设 1，出口恢复。
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

    const GLenum target = desc.cubemap ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;
    glBindTexture(target, tex.id);
    tex.width  = desc.width;    // B4：readback/RT 需要
    tex.height = desc.height;
    tex.format = desc.format;

    if (desc.cubemap) {
        // 立方体贴图：6 面连续存放
        const uint32_t bpp = FormatInfo::of(desc.format).bytesPerPixel();
        const size_t faceBytes = static_cast<size_t>(desc.width) * desc.height * bpp;
        const unsigned char* base = static_cast<const unsigned char*>(desc.initialData);
        for (int face = 0; face < 6; ++face) {
            glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + face, 0, internalFmt,
                         desc.width, desc.height, 0, dataFmt, dataType,
                         base ? base + face * faceBytes : nullptr);
        }
        tex.cubemap = true;
    } else {
        glTexImage2D(GL_TEXTURE_2D, 0, internalFmt, desc.width, desc.height, 0,
                     dataFmt, dataType, desc.initialData);
    }

    // B3c：mipmap（generateMips / mipLevels==0 语义与 VK 对齐）
    const bool wantMips = desc.generateMips || desc.mipLevels == 0;
    if (wantMips) {
        glGenerateMipmap(target);
    }

    // B3：采样参数由 TextureDesc::sampler 驱动（GL 侧在纹理对象上烘焙）
    const SamplerDesc& sd = desc.sampler;
    GLenum minFilter;
    if (wantMips) {
        minFilter = (sd.mipFilter == FilterMode::Nearest) ? GL_NEAREST_MIPMAP_NEAREST
                                                          : GL_LINEAR_MIPMAP_LINEAR;
    } else {
        minFilter = (sd.minFilter == FilterMode::Nearest) ? GL_NEAREST : GL_LINEAR;
    }
    const GLenum magFilter = (sd.magFilter == FilterMode::Nearest) ? GL_NEAREST : GL_LINEAR;
    glTexParameteri(target, GL_TEXTURE_MIN_FILTER, minFilter);
    glTexParameteri(target, GL_TEXTURE_MAG_FILTER, magFilter);
    glTexParameteri(target, GL_TEXTURE_WRAP_S, glWrapOf(sd.wrapU));
    glTexParameteri(target, GL_TEXTURE_WRAP_T, glWrapOf(sd.wrapV));
    if (desc.cubemap) {
        // GL 与 VK 一致：立方体采样禁用 REPEAT（天空盒用 ClampToEdge）
        glTexParameteri(target, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
    } else {
        glTexParameteri(target, GL_TEXTURE_WRAP_R, glWrapOf(sd.wrapW));
    }
    glTexParameterf(target, GL_TEXTURE_MIN_LOD, sd.minLod);
    glTexParameterf(target, GL_TEXTURE_MAX_LOD, sd.maxLod);
    glBindTexture(target, 0);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);   // V3-0：恢复默认紧排假设

    RhiHandle base = _textures.alloc(std::move(tex));
    TextureHandle h; h.id = base.id; h.gen = base.gen;
    return h;
}

PipelineStateHandle GLDevice::createPipelineState(const GraphicsPipelineDesc& desc) {
    GLPipeline pipe;
    // L0：RHI 自有 GLSL 编译器（GLProgram）。编译失败不再 assert 中止进程——
    // 返回 invalid 句柄（上层绘制自然跳过），行为改进见 ARCHITECTURE_INTERFACES §4.1
    auto prog = std::make_unique<GLProgram>();
    const std::string vertPath = _shaderRootPath + shaderFileOf(desc, ShaderStage::Vertex);
    const std::string fragPath = _shaderRootPath + shaderFileOf(desc, ShaderStage::Fragment);
    if (!prog->compile(vertPath, fragPath)) {
        ENGINE_LOG_ERROR("[GL] pipeline creation failed (shader compile); returns invalid handle");
        return {};
    }
    pipe.program = std::move(prog);
    pipe.desc    = desc;

    RhiHandle base = _pipelines.alloc(std::move(pipe));
    PipelineStateHandle h; h.id = base.id; h.gen = base.gen;
    return h;
}

UniformBlockHandle GLDevice::createUniformBlock(uint32_t /*size*/) {
    // GL 后端：uniform 数据经 setDrawUniforms 按名直传，无独立块对象；返回哑句柄
    UniformBlockHandle h; h.id = 1;
    return h;
}

void GLDevice::updateBuffer(BufferHandle buffer, const void* data,
                            uint32_t size, uint32_t offset) {
    if (!buffer.valid() || !data) return;
    const GLBuffer& buf = this->buffer(buffer);
    if (offset + size > buf.size) {
        // 越界保护：v1 不支持扩容，超出创建时大小直接拒绝
        return;
    }
    glBindBuffer(GL_ARRAY_BUFFER, buf.id);
    glBufferSubData(GL_ARRAY_BUFFER, offset, size, data);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
}

// ---- v2 独立采样器（B2）----
// 与 createTexture 的"烘焙到纹理对象"路径并存：既有纹理不受影响（参数仍烘在
// glTexParameteri），只有显式 createSampler + attachSampler 的纹理在
// bindTexture 时改走 glBindSampler（GL 采样器对象优先级高于纹理对象参数）。
SamplerHandle GLDevice::createSampler(const SamplerDesc& desc) {
    GLSampler s;
    glGenSamplers(1, &s.id);
    if (!s.id) {
        ENGINE_LOG_ERROR("[GL] createSampler: glGenSamplers failed");
        return {};
    }
    s.desc = desc;

    // 过滤：min = minFilter×mipFilter 四档组合（对应 VK minFilter+mipmapMode），
    // mag = magFilter
    glSamplerParameteri(s.id, GL_TEXTURE_MIN_FILTER, glMinFilterOf(desc.minFilter, desc.mipFilter));
    glSamplerParameteri(s.id, GL_TEXTURE_MAG_FILTER,
                        (desc.magFilter == FilterMode::Nearest) ? GL_NEAREST : GL_LINEAR);

    // 地址模式（S/T/R）。注意 GL 采样器是跨纹理复用的：立方体贴图要求
    // Clamp 类地址模式（REPEAT 采样 cube 违规），由调用方按用途设置
    //（与 VK 端 createTexture 内对 cubemap 强制 CLAMP_TO_EDGE 的差异点）。
    glSamplerParameteri(s.id, GL_TEXTURE_WRAP_S, glWrapOf(desc.wrapU));
    glSamplerParameteri(s.id, GL_TEXTURE_WRAP_T, glWrapOf(desc.wrapV));
    glSamplerParameteri(s.id, GL_TEXTURE_WRAP_R, glWrapOf(desc.wrapW));

    // LOD 区间
    glSamplerParameterf(s.id, GL_TEXTURE_MIN_LOD, desc.minLod);
    glSamplerParameterf(s.id, GL_TEXTURE_MAX_LOD, desc.maxLod);

    // 各向异性过滤：需要 GL_EXT_texture_filter_anisotropic；上限按硬件 clamp
    if (desc.maxAnisotropy > 1.0f) {
        if (glHasExtension("GL_EXT_texture_filter_anisotropic")) {
            GLfloat maxAniso = 1.0f;
            glGetFloatv(GL_MAX_TEXTURE_MAX_ANISOTROPY, &maxAniso);
            glSamplerParameterf(s.id, GL_TEXTURE_MAX_ANISOTROPY,
                                std::min(desc.maxAnisotropy, maxAniso));
        } else {
            ENGINE_LOG_WARN_ONCE("[GL] sampler anisotropy requested but "
                                 "GL_EXT_texture_filter_anisotropic missing");
        }
    }

    // 深度比较采样（阴影 PCF 预留）：比较函数与 VK 对齐取 GREATER
    //（Reversed-Z 时代约定，见 VkDevice.cpp compareOp 注释）
    glSamplerParameteri(s.id, GL_TEXTURE_COMPARE_MODE,
                        desc.compareEnable ? GL_COMPARE_REF_TO_TEXTURE : GL_NONE);
    glSamplerParameteri(s.id, GL_TEXTURE_COMPARE_FUNC, GL_GREATER);

    RhiHandle base = _samplers.alloc(std::move(s));
    SamplerHandle h; h.id = base.id; h.gen = base.gen;
    ENGINE_LOG_INFO("[GL] sampler %u created (aniso=%.1f, compare=%d)",
                    h.id, desc.maxAnisotropy, desc.compareEnable ? 1 : 0);
    return h;
}

void GLDevice::destroySampler(SamplerHandle h) {
    if (!_samplers.alive(h)) return;
    GLSampler& s = _samplers.get(h.id);
    if (s.id) {
        glDeleteSamplers(1, &s.id);
        // 清理纹理上的悬空引用
        _textures.forEach([&](GLTexture& t) {
            if (t.sampler.id == h.id) t.sampler = SamplerHandle{};
        });
    }
    _samplers.free(h.id);
}

void GLDevice::attachSampler(TextureHandle tex, SamplerHandle s) {
    if (!_textures.alive(tex)) return;
    if (s.valid() && !_samplers.alive(s)) {
        ENGINE_LOG_WARN("[GL] attachSampler: sampler %u invalid", s.id);
        return;
    }
    GLTexture& t = _textures.get(tex.id);
    if (!t.id) return;   // 已销毁的纹理不记录
    t.sampler = s;       // s invalid = 解除关联
}

// ---- v2 对象级销毁（B0）----
// V3-0：销毁走 DeletionQueue 延迟到下一帧 beginFrame（帧在飞的资源不得立即删；
// GL 命令可能在 GPU 上仍在执行）。摘句柄立即生效（id 不复用），真删除到期批量。
void GLDevice::destroyBuffer(BufferHandle h) {
    if (!_buffers.alive(h)) return;
    GLuint id = _buffers.get(h.id).id;
    if (!id) return;
    _buffers.free(h.id);                        // 摘句柄（清 value + gen++）
    _commandList->invalidateVAOForBuffer(id);   // VAO 持属性指针，源 buffer 先摘引用
    _delQueue.push(_frameCount + detail::DeletionQueue::kLagFrames,
                   [id] { glDeleteBuffers(1, &id); });
}

void GLDevice::destroyTexture(TextureHandle h) {
    if (!_textures.alive(h)) return;
    GLuint id = _textures.get(h.id).id;
    if (!id) return;
    _textures.free(h.id);
    _delQueue.push(_frameCount + detail::DeletionQueue::kLagFrames,
                   [id] { glDeleteTextures(1, &id); });
}
// ---- B4：离屏渲染目标 ----
RenderTargetHandle GLDevice::createRenderTarget(const RenderTargetDesc& desc) {
    if (desc.width == 0 || desc.height == 0) {
        ENGINE_LOG_ERROR("[GL] createRenderTarget: zero-sized target");
        return {};
    }
    GLRenderTarget rt;
    rt.width  = desc.width;
    rt.height = desc.height;

    // 颜色纹理：复用 createTexture（可采样、可回读；GL 下附件绑定到 FBO）
    if (desc.hasColor) {
        TextureDesc td;
        td.width  = desc.width;
        td.height = desc.height;
        td.format = desc.colorFormat;
        td.usage  = TEX_SAMPLED | TEX_COLOR_ATTACHMENT;
        td.mipLevels = desc.mipLevels;
        td.sampler.wrapU = td.sampler.wrapV = td.sampler.wrapW = WrapMode::ClampToEdge;
        rt.colorTex = createTexture(td);
        if (!rt.colorTex.valid()) return {};
    }

    glGenFramebuffers(1, &rt.fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, rt.fbo);

    // V3-22：MSAA——颜色改成多采样 renderbuffer，另建 resolve 纹理/FBO
    const uint32_t wantSamples = desc.samples > 0 ? desc.samples : 1;
    if (desc.hasColor && wantSamples > 1) {
        GLint maxSamples = 0;
        glGetIntegerv(GL_MAX_SAMPLES, &maxSamples);
        const GLsizei s = static_cast<GLsizei>(
            std::min<uint32_t>(wantSamples, maxSamples > 0 ? static_cast<uint32_t>(maxSamples) : 1));
        const GLenum internalFmt = static_cast<GLenum>(FormatInfo::of(desc.colorFormat).glInternalFormat());
        glGenRenderbuffers(1, &rt.colorRbo);
        glBindRenderbuffer(GL_RENDERBUFFER, rt.colorRbo);
        glRenderbufferStorageMultisample(GL_RENDERBUFFER, s, internalFmt, desc.width, desc.height);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                  GL_RENDERBUFFER, rt.colorRbo);

        TextureDesc td;
        td.width  = desc.width;
        td.height = desc.height;
        td.format = desc.colorFormat;
        td.usage  = TEX_SAMPLED | TEX_COLOR_ATTACHMENT;
        td.sampler.wrapU = td.sampler.wrapV = td.sampler.wrapW = WrapMode::ClampToEdge;
        rt.resolveTex = createTexture(td);
        if (!rt.resolveTex.valid()) {
            ENGINE_LOG_ERROR("[GL] MSAA RT resolve texture create failed");
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glDeleteRenderbuffers(1, &rt.colorRbo);
            glDeleteFramebuffers(1, &rt.fbo);
            return {};
        }
        glGenFramebuffers(1, &rt.resolveFbo);
        glBindFramebuffer(GL_FRAMEBUFFER, rt.resolveFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, texture(rt.resolveTex).id, 0);
        const GLenum resolveStatus = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        if (resolveStatus != GL_FRAMEBUFFER_COMPLETE) {
            ENGINE_LOG_ERROR("[GL] MSAA resolve FBO incomplete (0x%x)", resolveStatus);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            destroyTexture(rt.resolveTex);
            glDeleteFramebuffers(1, &rt.resolveFbo);
            glDeleteRenderbuffers(1, &rt.colorRbo);
            glDeleteFramebuffers(1, &rt.fbo);
            return {};
        }
        glBindFramebuffer(GL_FRAMEBUFFER, rt.fbo);
        rt.multisample = true;
        rt.samples = static_cast<uint32_t>(s);
        ENGINE_LOG_INFO("[GL] MSAA RT %ux%u samples=%u", desc.width, desc.height, rt.samples);
    }

    if (rt.colorTex.valid()) {
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, texture(rt.colorTex).id, 0);
    }

    if (desc.hasDepth) {
        if (rt.multisample) {
            // V3-22：MSAA 深度用多采样 renderbuffer
            GLint maxSamples = 0;
            glGetIntegerv(GL_MAX_SAMPLES, &maxSamples);
            const GLsizei s = static_cast<GLsizei>(
                std::min<uint32_t>(rt.samples, maxSamples > 0 ? static_cast<uint32_t>(maxSamples) : 1));
            GLenum depthInternal = GL_DEPTH_COMPONENT32F;
            if (desc.depthFormat == Format::D24S8) depthInternal = GL_DEPTH24_STENCIL8;
            glGenRenderbuffers(1, &rt.depthRbo);
            glBindRenderbuffer(GL_RENDERBUFFER, rt.depthRbo);
            glRenderbufferStorageMultisample(GL_RENDERBUFFER, s, depthInternal, desc.width, desc.height);
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                      GL_RENDERBUFFER, rt.depthRbo);
        } else if (!desc.hasColor) {
            // V3-17：纯深度目标（阴影贴图）——深度用纹理，事后可采样
            TextureDesc dd;
            dd.width  = desc.width;
            dd.height = desc.height;
            dd.format = desc.depthFormat;
            dd.usage  = TEX_DEPTH_ATTACHMENT | TEX_SAMPLED;
            dd.sampler.minFilter = FilterMode::Nearest;
            dd.sampler.magFilter = FilterMode::Nearest;
            dd.sampler.wrapU = dd.sampler.wrapV = dd.sampler.wrapW = WrapMode::ClampToEdge;
            rt.depthTex = createTexture(dd);
            if (!rt.depthTex.valid()) {
                glBindFramebuffer(GL_FRAMEBUFFER, 0);
                glDeleteFramebuffers(1, &rt.fbo);
                return {};
            }
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                   GL_TEXTURE_2D, texture(rt.depthTex).id, 0);
        } else {
            GLenum depthInternal = GL_DEPTH_COMPONENT32F;
            if (desc.depthFormat == Format::D24S8) depthInternal = GL_DEPTH24_STENCIL8;
            glGenRenderbuffers(1, &rt.depthRbo);
            glBindRenderbuffer(GL_RENDERBUFFER, rt.depthRbo);
            glRenderbufferStorage(GL_RENDERBUFFER, depthInternal, desc.width, desc.height);
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                      GL_RENDERBUFFER, rt.depthRbo);
        }
    }
    if (!rt.colorTex.valid()) {
        // 纯深度 FBO：不写颜色
        glDrawBuffer(GL_NONE);
        glReadBuffer(GL_NONE);
    }

    const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        ENGINE_LOG_ERROR("[GL] createRenderTarget: incomplete FBO (0x%x)", status);
        if (rt.colorTex.valid()) destroyTexture(rt.colorTex);
        if (rt.depthTex.valid()) destroyTexture(rt.depthTex);
        if (rt.resolveTex.valid()) destroyTexture(rt.resolveTex);
        if (rt.depthRbo)  glDeleteRenderbuffers(1, &rt.depthRbo);
        if (rt.colorRbo)  glDeleteRenderbuffers(1, &rt.colorRbo);
        if (rt.resolveFbo) glDeleteFramebuffers(1, &rt.resolveFbo);
        glDeleteFramebuffers(1, &rt.fbo);
        return {};
    }

    const GLuint fbo = rt.fbo;
    RhiHandle base = _renderTargets.alloc(std::move(rt));
    RenderTargetHandle h; h.id = base.id; h.gen = base.gen;
    ENGINE_LOG_INFO("[GL] render target %ux%u created (id=%u, fbo=%u, depth=%d)",
                    desc.width, desc.height, h.id, fbo, desc.hasDepth ? 1 : 0);
    return h;
}

void GLDevice::destroyRenderTarget(RenderTargetHandle h) {
    if (!_renderTargets.alive(h)) return;
    GLRenderTarget& rt = _renderTargets.get(h.id);
    if (rt.fbo) {
        if (rt.colorTex.valid()) destroyTexture(rt.colorTex);
        if (rt.depthTex.valid()) destroyTexture(rt.depthTex);
        if (rt.resolveTex.valid()) destroyTexture(rt.resolveTex);
        GLuint fbo = rt.fbo, rbo = rt.depthRbo, crbo = rt.colorRbo, rfbo = rt.resolveFbo;
        // FBO/RBO 同走延迟队列（Pass 可能仍在帧内引用）
        _delQueue.push(_frameCount + detail::DeletionQueue::kLagFrames, [fbo, rbo, crbo, rfbo] {
            if (rbo)  glDeleteRenderbuffers(1, &rbo);
            if (crbo) glDeleteRenderbuffers(1, &crbo);
            if (rfbo) glDeleteFramebuffers(1, &rfbo);
            glDeleteFramebuffers(1, &fbo);
        });
    }
    _renderTargets.free(h.id);   // 标记 dead + gen++（槽位可复用）
}
// B4：同步回读。glGetTexImage 直接把整级读出（mipLevel 参数原生支持），
// 再裁出区域；GL 是即时语义，无需额外同步。
bool GLDevice::readbackTexture(TextureHandle tex, void* outData, size_t outSize,
                               const ReadbackDesc& rb) {
    if (!_textures.alive(tex) || !outData) return false;
    const GLTexture& t = _textures.get(tex.id);

    const uint32_t bpp = FormatInfo::of(t.format).bytesPerPixel();
    if (bpp == 0) return false;
    const uint32_t mipW = std::max(1u, t.width  >> rb.mipLevel);
    const uint32_t mipH = std::max(1u, t.height >> rb.mipLevel);
    const uint32_t w = rb.width  ? std::min(rb.width,  mipW) : mipW;
    const uint32_t h = rb.height ? std::min(rb.height, mipH) : mipH;
    const size_t bytes = static_cast<size_t>(w) * h * bpp;
    if (outSize < bytes) {
        ENGINE_LOG_WARN("[GL] readback: outSize %zu < %zu bytes", outSize, bytes);
        return false;
    }
    if (t.cubemap || rb.arrayLayer != 0) {
        ENGINE_LOG_WARN_ONCE("[GL] readback: cubemap/array readback not supported yet");
        return false;
    }

    const FormatInfo& fi = FormatInfo::of(t.format);
    const GLenum internalFmt = static_cast<GLenum>(fi.glInternalFormat());
    const GLenum dataFmt     = static_cast<GLenum>(fi.glDataFormat());
    const GLenum dataType    = static_cast<GLenum>(fi.glDataType());

    // core profile 无 glGetTexImage（compat-only）：临时 FBO 挂接纹理后
    // glReadPixels 直接区域回读（顺带省掉整图缓冲）
    GLuint fbo = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                           GL_TEXTURE_2D, t.id, static_cast<int>(rb.mipLevel));
    const GLenum status = glCheckFramebufferStatus(GL_READ_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
        glDeleteFramebuffers(1, &fbo);
        ENGINE_LOG_WARN("[GL] readback: incomplete read FBO (0x%x)", status);
        return false;
    }
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    // H2 契约：ReadbackDesc 的 y = 目标左上原点（row0 = 画面顶），与 VK 一致。
    // GL FBO 原点在左下 → y 翻转换算；读出后行序再翻一次，输出 row0 = 画面顶。
    const GLint glY = static_cast<GLint>(mipH) - static_cast<GLint>(rb.y) - static_cast<GLint>(h);
    glReadPixels(static_cast<GLint>(rb.x), glY, static_cast<GLsizei>(w),
                 static_cast<GLsizei>(h), dataFmt, dataType, outData);
    {
        // 行序翻转（就地，首尾行交换）
        std::vector<unsigned char> row(static_cast<size_t>(w) * bpp);
        auto* base = static_cast<unsigned char*>(outData);
        for (uint32_t yTop = 0, yBot = h - 1; yTop < yBot; ++yTop, --yBot) {
            const size_t a = static_cast<size_t>(yTop) * w * bpp;
            const size_t b2 = static_cast<size_t>(yBot) * w * bpp;
            std::memcpy(row.data(), base + a, static_cast<size_t>(w) * bpp);
            std::memcpy(base + a, base + b2, static_cast<size_t>(w) * bpp);
            std::memcpy(base + b2, row.data(), static_cast<size_t>(w) * bpp);
        }
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &fbo);
    return true;
}

void GLDevice::destroyPipelineState(PipelineStateHandle h) {
    if (!_pipelines.alive(h)) return;
    if (_pipelines.get(h.id).program) {
        // V3-0：先清 VAO 缓存（VAO 固化了管线的属性布局指针），再删 program。
        // glDeleteProgram 自带"在用即标记删除"语义（帧在飞安全），无需入队。
        _commandList->invalidateVAOForPipeline(h.id);
    }
    _pipelines.free(h.id);   // 重置 unique_ptr<GLProgram>（glDeleteProgram）+ desc
}
}  // namespace rhi
