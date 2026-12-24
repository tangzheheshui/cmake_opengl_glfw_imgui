//
//  GLDevice.cpp
//
#include "GLDevice.h"
#include <cstring>
#include <filesystem>
#include <cstdio>
#include "GLCommandList.h"
#include "fs/FilePathUtil.h"
#include "GLDeviceInternal.h"
#include "rhi/FormatInfo.h"
#include "log/LogMacros.h"
#include <algorithm>
#include <cstring>
#include <iostream>
#include <vector>

namespace rhi {


// C1a：宿主已把 GL 上下文设为 current 后调用。RHI 不创建窗口/上下文，
// 只保存尺寸与宿主交换回调。
GLDevice::GLDevice(const DeviceDesc& desc)
    : _shaderRootPath(desc.shaderRootPath)
    , _size{desc.width, desc.height}
    , _window(desc.window)
    , _probe(desc.probe)
    , _dumpFrame(desc.dumpFrame)
    , _pixelProbePoints(desc.pixelProbePoints)
    , _probeFrame(desc.probeFrame) {
    if (!_window.valid() || !_window.swapBuffers) {
        ENGINE_LOG_ERROR("[GL] DeviceDesc.window invalid or missing swapBuffers callback "
                         "(host owns window/swap, see docs ARCHITECTURE_INTERFACES §3.2)");
        return;   // _initialized 保持 false，工厂报错
    }
    // V3-15：MSAA——GL 的默认帧缓冲采样数由上下文创建时决定，这里只做校验。
    // 声明值与实际不一致时明确报错（不静默按实际采样数出图，避免"设置没生效"的错觉）。
    _msaaSamples = desc.msaaSamples > 1 ? desc.msaaSamples : 1;
    {
        GLint actual = 0;
        glGetIntegerv(GL_SAMPLES, &actual);
        // 请求 1 时上下文没有多采样缓冲（0）是正常情况，只在请求多采样时校验
        if (_msaaSamples > 1 && static_cast<uint32_t>(actual) != _msaaSamples) {
            ENGINE_LOG_ERROR("[GL] MSAA mismatch: requested %u, context has %d "
                             "(GL 的默认帧缓冲采样数由宿主/上下文创建决定)",
                             _msaaSamples, actual);
        }
    }
    _initialized = true;
    // V3-13：句柄表槽位复用自检（分配→释放→再分配应复用同槽、旧句柄失效）
    if (!_buffers.debugSelfCheck()) {
        ENGINE_LOG_ERROR("[GL] HandleTable reuse self-check FAILED");
    }
    _commandList = std::make_unique<GLCommandList>(this);
}

GLDevice::~GLDevice() {
    waitIdle();
    // V3-0：渲染目标的 FBO/RBO 此前析构不释放（泄漏）；颜色纹理在下方
    // _textures 循环统一删除。手动 destroyRenderTarget 过的槽位 fbo 已为 0。
    _renderTargets.forEach([&](GLRenderTarget& rt) {
        if (rt.depthRbo) glDeleteRenderbuffers(1, &rt.depthRbo);
        if (rt.fbo)      glDeleteFramebuffers(1, &rt.fbo);
    });
    _buffers.forEach([&](GLBuffer& b) { if (b.id) glDeleteBuffers(1, &b.id); });
    _textures.forEach([&](GLTexture& t) { if (t.id) glDeleteTextures(1, &t.id); });
    _samplers.forEach([&](GLSampler& s) { if (s.id) glDeleteSamplers(1, &s.id); });
    // GLPipeline 持有 unique_ptr<GLProgram>，其析构负责 glDeleteProgram
    _delQueue.flushAll();   // V3-0：延迟销毁兜底（waitIdle 后执行安全）
}

DeviceInfo GLDevice::info() const {
    DeviceInfo di;
    di.backend     = Backend::OpenGL;
    di.backendName = "OpenGL";
    const GLubyte* renderer = glGetString(GL_RENDERER);
    const GLubyte* version  = glGetString(GL_VERSION);
    di.adapterName = renderer ? reinterpret_cast<const char*>(renderer) : "unknown";
    di.apiVersion  = version  ? reinterpret_cast<const char*>(version)  : "unknown";
    return di;
}

// B2：结构化设备能力，与 VK 端（VulkanDevice::capabilities + VulkanCaps）对齐。
// 惰性查询：调用时才 glGetIntegerv/glGetString（要求当前线程有本上下文），
// 启动时不打印——调试面板「设备能力」折叠区按需展示。
DeviceCapabilities GLDevice::capabilities() const {
    DeviceCapabilities caps;
    char buf[128];

    // 数值版本号（GL 3.0+）
    GLint major = 0, minor = 0;
    glGetIntegerv(GL_MAJOR_VERSION, &major);
    glGetIntegerv(GL_MINOR_VERSION, &minor);

    // ---- limits ----
    GLint maxTexSize = 0, maxUnits = 0, maxUboRange = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxTexSize);
    glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &maxUnits);
    glGetIntegerv(GL_MAX_UNIFORM_BLOCK_SIZE, &maxUboRange);
    caps.maxTexture2D           = static_cast<uint32_t>(std::max(0, maxTexSize));
    caps.maxSampledImagesPerSet = static_cast<uint32_t>(std::max(0, maxUnits));   // 全阶段合计纹理单元
    caps.maxUniformBufferRange  = static_cast<uint32_t>(std::max(0, maxUboRange));
    // GL 无 push constant 对应物（uniform 按名直传）；GL 也查不到显存大小
    caps.maxPushConstantSize = 0;
    caps.deviceMemoryBytes   = 0;

    // ---- 特性 ----
    // VK 专属的路径开关对 GL 不适用，语义上保持 false：
    caps.dynamicRendering   = false;   // GL 没有 render pass 对象，本来就是直接渲染
    caps.synchronization2   = false;
    caps.timelineSemaphore  = false;
    caps.descriptorIndexing = false;   // 3.3 core 无 bindless texture
    caps.memoryBudget       = false;

    // 宽线（D1 CAD 边线质量）：核心上下文里 glLineWidth>1 通常受限，按实际范围判定
    GLfloat lineWidthRange[2] = {1.0f, 1.0f};
    glGetFloatv(GL_ALIASED_LINE_WIDTH_RANGE, lineWidthRange);
    caps.wideLines = lineWidthRange[1] > 1.0f;

    // 几何着色器：GL 3.2 起核心支持（macOS GL 4.1 有；MoltenVK 不支持只是 VK 侧限制）
    caps.geometryShader = (major > 3) || (major == 3 && minor >= 2);

    // 各向异性过滤：GL_EXT_texture_filter_anisotropic
    //（glad 头里 GL_MAX_TEXTURE_MAX_ANISOTROPY = 0x84FF，与 EXT 名同值）
    const bool hasAniso = glHasExtension("GL_EXT_texture_filter_anisotropic");
    GLfloat maxAniso = 1.0f;
    if (hasAniso) {
        glGetFloatv(GL_MAX_TEXTURE_MAX_ANISOTROPY, &maxAniso);
    }
    caps.samplerAnisotropy = hasAniso && maxAniso > 1.0f;

    // sRGB 默认帧缓冲（等价 VK 的 sRGB 交换链）：GL 3.0 起核心提供
    // GL_FRAMEBUFFER_SRGB 写入编码开关（B3c 线性工作流依赖它）。
    // 注意 macOS 上 GLFW 不报告 GLFW_SRGB_CAPABLE（见 app/main.cpp B3c 注释），
    // GL_BACK 的 COLOR_ENCODING 查询也实测报 linear——按核心版本能力报告。
    caps.sRGBSwapchain = (major >= 3);

    // ---- v3 录制模型：GL 只有一个执行上下文，命令调用即执行 ----
    // 这三项是渲染层判断"能否拆批"的唯一依据（不再看 Backend 枚举）：
    //   maxParallelRecordings = 1 → 恒内联串行；deferredSubmit = false →
    //   上层不得假设"录了还能改"，也不能把录制搬到别的线程。
    caps.maxParallelRecordings = 1;
    caps.framesInFlight        = 1;
    caps.deferredSubmit        = false;
    {   // GL_MAX_SAMPLES：颜色附件最大采样数
        GLint s = 0;
        glGetIntegerv(GL_MAX_SAMPLES, &s);
        caps.maxColorSamples = (s > 0) ? static_cast<uint32_t>(s) : 0;
    }
    caps.inlineDynamicBytes    = 0;   // uniform 走 glUniform 直传，无需环/内联块

    // 诊断值：默认帧缓冲附件编码（保留 main.cpp 启动诊断的同一信息；
    // 查询前后恢复 GL_FRAMEBUFFER_BINDING，状态中性）
    GLint defaultEnc = GL_LINEAR, prevFbo = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prevFbo);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    // 注意：附件名必须用 GL_BACK_LEFT（GL_BACK 在本查询非法，驱动报 GL_INVALID_ENUM，
    // app/main.cpp 的启动诊断即踩过此坑——错误被忽略后 encoding 恒为 0）
    glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_BACK_LEFT,
                                          GL_FRAMEBUFFER_ATTACHMENT_COLOR_ENCODING,
                                          &defaultEnc);
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(prevFbo));

    // ---- details 人类可读表（风格与 VK 端 VulkanCaps::toCapabilities 一致）----
    const GLubyte* renderer = glGetString(GL_RENDERER);
    const GLubyte* vendor   = glGetString(GL_VENDOR);
    const GLubyte* version  = glGetString(GL_VERSION);
    const GLubyte* glsl     = glGetString(GL_SHADING_LANGUAGE_VERSION);
    auto add = [&caps](const std::string& n, const std::string& v) {
        caps.details.push_back({n, v});
    };
    auto yesNo = [](bool b) { return b ? "yes" : "no"; };
    add("设备", renderer ? reinterpret_cast<const char*>(renderer) : "unknown");
    add("厂商", vendor ? reinterpret_cast<const char*>(vendor) : "unknown");
    std::snprintf(buf, sizeof(buf), "%s (%d.%d)",
                  version ? reinterpret_cast<const char*>(version) : "unknown", major, minor);
    add("API 版本", buf);
    add("GLSL 版本", glsl ? reinterpret_cast<const char*>(glsl) : "unknown");
    std::snprintf(buf, sizeof(buf), "%u", caps.maxTexture2D);
    add("最大 2D 纹理", buf);
    std::snprintf(buf, sizeof(buf), "%u", caps.maxSampledImagesPerSet);
    add("纹理单元（combined）", buf);
    std::snprintf(buf, sizeof(buf), "%u B", caps.maxUniformBufferRange);
    add("UBO 范围上限", buf);
    add("push constants 上限", "不支持（uniform 按名直传）");
    add("显存堆", "不可查询（GL）");
    std::snprintf(buf, sizeof(buf), "%.1f..%.1f", lineWidthRange[0], lineWidthRange[1]);
    add("线宽范围", buf);
    add("wideLines", yesNo(caps.wideLines));
    add("geometryShader", yesNo(caps.geometryShader));
    std::snprintf(buf, sizeof(buf), "%s (max %.1f)", yesNo(caps.samplerAnisotropy), maxAniso);
    add("samplerAnisotropy", buf);
    add("sRGB 帧缓冲", yesNo(caps.sRGBSwapchain));
    add("默认帧缓冲编码", defaultEnc == GL_SRGB ? "sRGB" : "linear");
    return caps;
}



TextureHandle GLDevice::renderTargetDepthTexture(RenderTargetHandle h) const {
    if (!_renderTargets.alive(h)) return {};
    return _renderTargets.get(h.id).depthTex;
}

TextureHandle GLDevice::renderTargetColorTexture(RenderTargetHandle h) const {
    if (!_renderTargets.alive(h)) return {};
    const GLRenderTarget& rt = _renderTargets.get(h.id);
    // V3-22：MSAA 目标对外给 resolve 纹理（单采样、可采样）
    return rt.multisample ? rt.resolveTex : rt.colorTex;
}


void GLDevice::waitIdle() {
    glFinish();
}

// V3-0：帧号推进 + 到期延迟销毁。GL 路径 RenderSystem 每帧调用一次；
// 遗留叠加路径（drawSmokeTriangle 等）的额外调用幂等（flush 空队列无副作用）。
void GLDevice::endFrame() {
    // 帧号推进与到期延迟销毁在 beginFrame 里做；本函数无其它帧末工作。
}

bool GLDevice::beginFrame() {
    ++_frameCount;
    _delQueue.flush(_frameCount);
    return true;
}

// ---- C1a：尺寸推送 + 呈现 ----
void GLDevice::onResize(int width, int height) {
    if (width > 0 && height > 0) {
        _size.width  = static_cast<uint32_t>(width);
        _size.height = static_cast<uint32_t>(height);
    }
}

void GLDevice::present() {
    // --probe / --dump-frame=N（第 N 帧回读验证）：设备描述驱动，不读环境变量。
    // 必须在 swap 之前读，交换后默认帧缓冲内容不可靠。
    const bool probeEnabled = _probe;
    const bool dumpEnabled  = _dumpFrame > 0;
    const bool pixelProbeEnabled = !_pixelProbePoints.empty();
    const int  probeFrameTarget = dumpEnabled ? _dumpFrame
                                  : (pixelProbeEnabled ? _probeFrame : 30);
    static int probeFrame = 0;
    if ((probeEnabled || dumpEnabled || pixelProbeEnabled) && ++probeFrame == probeFrameTarget) {
        const int w = static_cast<int>(_size.width);
        const int h = static_cast<int>(_size.height);
        if (w > 0 && h > 0) {
            if (pixelProbeEnabled) {
                glPixelStorei(GL_PACK_ALIGNMENT, 1);
                for (size_t i = 0; i < _pixelProbePoints.size(); ++i) {
                    const auto& pt = _pixelProbePoints[i];
                    // 归一化左上原点 → GL 像素坐标（GL 原点在左下，翻 y）
                    const int px = std::clamp(static_cast<int>(pt.first * w), 0, w - 1);
                    const int py = h - 1 - std::clamp(static_cast<int>(pt.second * h), 0, h - 1);
                    unsigned char p[4] = {0, 0, 0, 0};
                    float depth = 0.f;
                    glReadPixels(px, py, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, p);
                    glReadPixels(px, py, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &depth);
                    ENGINE_LOG_INFO("[PIXELPROBE] #%-2d 屏(%d,%d) 归一(%.3f,%.3f) RGBA=%d,%d,%d,%d 深度=%.4f",
                                    static_cast<int>(i), px, h - 1 - py, pt.first, pt.second,
                                    p[0], p[1], p[2], p[3], depth);
                }
                std::fflush(stdout);
            }
            if (probeEnabled) {
                char line[256]; int off = 0;
                off += std::snprintf(line + off, sizeof(line) - off, "[GLPROBE] srgb=%d",
                                     glIsEnabled(GL_FRAMEBUFFER_SRGB) ? 1 : 0);
                for (int i = 1; i <= 6; ++i) {
                    const int y = h * i / 8;
                    unsigned char p[4] = {0, 0, 0, 0};
                    glReadPixels(w / 2, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, p);
                    off += std::snprintf(line + off, sizeof(line) - off,
                                         " y%d=%d,%d,%d", y, p[0], p[1], p[2]);
                }
                ENGINE_LOG_INFO("%s", line);
            }
            if (dumpEnabled) {
                std::vector<unsigned char> pix(static_cast<size_t>(w) * h * 4);
                glPixelStorei(GL_PACK_ALIGNMENT, 1);
                glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, pix.data());
                std::error_code ec;
                auto tmpDir = std::filesystem::temp_directory_path(ec);
                if (ec) tmpDir = ".";
                FILE* fp = engine::fs::openWrite(tmpDir / "frame_gl.ppm");
                if (fp) {
                    std::fprintf(fp, "P6\n%d %d\n255\n", w, h);
                    for (int y = h - 1; y >= 0; --y) {   // GL 原点左下，翻转行序
                        const unsigned char* row = pix.data() + static_cast<size_t>(y) * w * 4;
                        for (int x = 0; x < w; ++x) fwrite(row + x * 4, 1, 3, fp);
                    }
                    std::fclose(fp);
                }
            }
            std::fflush(stdout);
        }
    }
    // 宿主拥有窗口与交换时机策略（vsync 等）；RHI 只转发回调
    if (_window.swapBuffers) {
        _window.swapBuffers(_window.swapUser);
    }
}

IDeviceContext* GLDevice::immediateContext() {
    return _commandList.get();
}

// v4：GL 无独立录制实体——deferred 即主上下文（命令内联执行，串行语义）
IDeviceContext* GLDevice::createContext(bool deferred) {
    (void)deferred;
    return _commandList.get();
}

// ---- v4 SRB（轻量版）：缓存静态纹理槽；随设备存活，槽位不复用 ----
ShaderBindingHandle GLDevice::createShaderBinding(PipelineStateHandle pipeline,
                                                  const ShaderBindingDesc& desc) {
    (void)pipeline;
    GLShaderBinding r{};
    for (uint32_t i = 0; i < 4 && i < desc.textureCount; ++i) r.tex[i] = desc.textures[i];
    r.count = desc.textureCount > 4 ? 4 : desc.textureCount;
    _shaderBindings.push_back(r);
    ShaderBindingHandle h;
    h.id  = static_cast<uint32_t>(_shaderBindings.size());
    h.gen = 1;
    return h;
}

const TextureHandle* GLDevice::shaderBindingTextures(ShaderBindingHandle h, uint32_t& count) const {
    if (!h.valid() || h.id == 0 || h.id > _shaderBindings.size()) return nullptr;
    count = _shaderBindings[h.id - 1].count;
    return _shaderBindings[h.id - 1].tex;
}

uint64_t GLDevice::nativeBuffer(BufferHandle h) const {
    return _buffers.alive(h) ? _buffers.get(h.id).id : 0;
}
uint64_t GLDevice::nativeTexture(TextureHandle h) const {
    return _textures.alive(h) ? _textures.get(h.id).id : 0;
}
uint64_t GLDevice::nativeSampler(SamplerHandle h) const {
    return _samplers.alive(h) ? _samplers.get(h.id).id : 0;
}
uint64_t GLDevice::nativePipeline(PipelineStateHandle h) const {
    return (_pipelines.alive(h) && _pipelines.get(h.id).program)
        ? _pipelines.get(h.id).program->id() : 0;
}

const GLBuffer& GLDevice::buffer(BufferHandle h) const {
    return _buffers.get(h.id);
}

const GLTexture& GLDevice::texture(TextureHandle h) const {
    return _textures.get(h.id);
}

const GLSampler& GLDevice::sampler(SamplerHandle h) const {
    return _samplers.get(h.id);
}

const GLPipeline& GLDevice::pipeline(PipelineStateHandle h) const {
    return _pipelines.get(h.id);
}

const GLRenderTarget& GLDevice::renderTarget(RenderTargetHandle h) const {
    return _renderTargets.get(h.id);
}

// V3-1：句柄有效性（id 范围 + gen 代际校验）
bool GLDevice::alive(BufferHandle h)   const { return _buffers.alive(h); }
bool GLDevice::alive(TextureHandle h)  const { return _textures.alive(h); }
bool GLDevice::alive(PipelineStateHandle h) const { return _pipelines.alive(h); }
bool GLDevice::alive(SamplerHandle h)  const { return _samplers.alive(h); }

// ================= v5 DrawList（GL = CPU arena + 立即翻译；串行）=================

GLPipeline& GLDevice::pipelineMutable(PipelineStateHandle h) {
    return _pipelines.get(h.id);
}

// GL 无映射后备：arena 走 CPU 模式（host vector，bindBacking 内部自管）。
// 四区容量/零块/定长块配置与 VK bindFrameAllocator 逐项一致（U=256 定长块、
// B=6400 定长块、I/P 对齐 64）——两条路径的包在同一 emit 代码下语义相同。
void GLDevice::bindFrameAllocator(FrameAllocator& arena) {
    FrameAllocator::RegionCfg u{}, b{}, i{}, p{};
    u.capBytes = 2u * 1024 * 1024; u.align = 256; u.zeroBytes = 256;  u.blockBytes = 256;   // kDrawUniformsSize
    b.capBytes = 256 * 1024;       b.align = 256; b.zeroBytes = 6400; b.blockBytes = 6400;  // kBoneDataSize = kMaxBones*64
    i.capBytes = 512 * 1024;       i.align = 64;  i.zeroBytes = 64;
    p.capBytes = 256 * 1024;       p.align = 64;  p.zeroBytes = 64;
    arena.bindBacking(nullptr, u.capBytes + b.capBytes + i.capBytes + p.capBytes, u, b, i, p);
}

// 按名查/建 push 块布局条目。GLSL 无 push_constant 块可反射：首次 pack 调用
// 顺序分配（stepCall ? 步级游标 : 每对象游标，16B 对齐）——emit 侧打包顺序与
// GLSL 声明顺序一致，结果与 VK SPIR-V 反射表逐字段对齐。location 缓存在条目里
// （program 对象随管线常驻，location 稳定）。仅 Build 期主线程调用，无锁。
int GLDevice::packResolve(PipelineStateHandle pipeline, const char* name,
                          const UniformValue& value, bool stepCall) {
    if (!pipeline.valid()) return -1;
    GLPipeline& pipe = pipelineMutable(pipeline);
    if (!pipe.program || !pipe.program->valid()) return -1;
    for (size_t k = 0; k < pipe.pushTable.size(); ++k)
        if (pipe.pushTable[k].name == name) return static_cast<int>(k);
    const GLint loc = pipe.program->locationOf(name);
    if (loc < 0) return -1;   // 管线未用该名（与 VK 反射表未命中同语义：静默跳过）

    GLPushEntry e;
    e.name    = name;
    e.loc     = loc;
    e.isMat4  = (value.type == UniformValue::Type::Mat4);
    e.isVec3  = (value.type == UniformValue::Type::Vec3);
    e.isInt   = (value.type == UniformValue::Type::Int);
    e.floats  = e.isMat4 ? 16u : (e.isVec3 ? 3u : (value.type == UniformValue::Type::Float ||
                                                 value.type == UniformValue::Type::Int ? 1u : 4u));
    const uint32_t sizeBytes = e.isMat4 ? 64u : 16u;
    uint32_t off;
    if (stepCall) {
        off = (pipe.stepCursor + 15u) & ~15u;
        if (off + sizeBytes > kPushBlockSize) return -1;   // 布局溢出：按未用处理
        pipe.stepCursor = off + sizeBytes;
    } else {
        off = (pipe.objCursor + 15u) & ~15u;
        if (off + sizeBytes > kPushBlockSize) return -1;   // 每对象区越界：按未用处理
        pipe.objCursor = off + sizeBytes;
    }
    e.offset     = off;
    e.stepRegion = stepCall;
    pipe.pushTable.push_back(std::move(e));
    return static_cast<int>(pipe.pushTable.size()) - 1;
}

// 把 UniformValue 写进 push 块字节（GL 无 Reversed-Z 修正——GL 深度语义由
// GLCommandList 在 Pass 边界处理，与 VK pack 的 needsReversedZFix 不同源）。
static void glWritePushValue(float* dst, const GLPushEntry& e, const UniformValue& v) {
    if (e.isMat4) {
        std::memcpy(dst, v.data, 16 * sizeof(float));
    } else if (e.isVec3) {
        std::memcpy(dst, v.data, 3 * sizeof(float));
        dst[3] = 1.0f;                     // 与 setUniform 的 Vec3 约定一致
    } else {
        std::memcpy(dst, v.data, e.floats * sizeof(float));
    }
}

bool GLDevice::packStepUniform(PipelineStateHandle pipeline, const char* name,
                               const UniformValue& value, RenderStep& step) {
    const int idx = packResolve(pipeline, name, value, true);
    if (idx < 0) return false;
    const GLPushEntry& e = pipelineMutable(pipeline).pushTable[static_cast<size_t>(idx)];
    glWritePushValue(reinterpret_cast<float*>(step.stepPush + e.offset), e, value);
    return true;
}

bool GLDevice::packDrawUniform(PipelineStateHandle pipeline, const char* name,
                               const UniformValue& value, uint8_t (&block)[kPushObjectSize]) {
    const int idx = packResolve(pipeline, name, value, false);
    if (idx < 0) return false;
    const GLPushEntry& e = pipelineMutable(pipeline).pushTable[static_cast<size_t>(idx)];
    if (e.offset < kPushStepConstSize) return false;   // [0,64) 是步级常量区，emit 侧误用
    glWritePushValue(reinterpret_cast<float*>(block + (e.offset - kPushStepConstSize)), e, value);
    return true;
}

} // namespace rhi
