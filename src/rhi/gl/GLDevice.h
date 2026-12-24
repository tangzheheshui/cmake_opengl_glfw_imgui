//
//  GLDevice.h
//  RHI OpenGL 后端 - 设备实现
//
//  定位：把 Vulkan 语义的显式调用"翻译"回 GL 状态机。
//  GLSL 编译由 rhi/gl/GLProgram 承载（L0 内聚，不再依赖 render 层）。
//
#ifndef GLDevice_h
#define GLDevice_h

#include "../IRenderDevice.h"
#include "../detail/DeletionQueue.h"
#include "../detail/HandleTable.h"
#include "GLProgram.h"
#include <memory>
#include <string>
#include <vector>

#include <glad/glad.h>

namespace rhi {

class GLCommandList;

// 后端内部资源表
struct GLBuffer {
    GLuint   id = 0;
    uint32_t usage = 0;
    uint32_t size = 0;
};

struct GLTexture {
    GLuint id = 0;
    bool   cubemap = false;   // 立方体贴图（绑定时用 GL_TEXTURE_CUBE_MAP 目标）
    // B4：readback 需要的尺寸/格式（回读按创建格式选取 glGetTexImage 参数）
    uint32_t width  = 0;
    uint32_t height = 0;
    Format   format = Format::RGBA8_UNorm;
    // B2：显式关联的独立采样器（attachSampler 设置；默认 invalid 时
    // bindTexture 保持既有行为——只依赖纹理对象上烘焙的 glTexParameteri 参数）
    SamplerHandle sampler;
};

// B4：离屏渲染目标（FBO + 颜色纹理 + 深度 RBO）。
// 颜色纹理复用 GLTexture（createTexture），采样/回读通用。
struct GLRenderTarget {
    GLuint         fbo = 0;
    TextureHandle  colorTex;
    TextureHandle  depthTex;    // 可采样深度（纯深度目标/阴影贴图）
    // V3-22：MSAA——颜色/深度用多采样 renderbuffer，Pass 结束 blit 到 resolveTex
    GLuint         colorRbo   = 0;
    GLuint         resolveFbo = 0;
    TextureHandle  resolveTex;
    uint32_t       samples    = 1;
    bool           multisample = false;
    GLuint         depthRbo = 0;
    uint32_t       width  = 0;
    uint32_t       height = 0;
    bool           alive  = true;
};

// B2：独立采样器对象（glGenSamplers + glSamplerParameter*）。
// 与纹理对象解耦：同一采样器可复用到多个纹理单元；绑定单元后覆盖该单元
// 所绑纹理的烘焙采样参数（GL 采样器对象语义）。
struct GLSampler {
    GLuint      id = 0;
    SamplerDesc desc;   // 留档（调试/对比 VK 端 sampler 一致性）
};

// v5 DrawList（GL）：push 块布局条目。GLSL 无 push_constant 块可反射，GL 侧按
// Build 期首次 pack 调用顺序分配偏移——emit 侧打包顺序与 GLSL 声明顺序一致，
// 分配结果与 VK SPIR-V 反射表逐字段对齐（uViewProj@0 / uClipPlane@64 / uHighlight@80…）。
// 步级/每对象双游标分区，语义同 VK packStepUniform/packDrawUniform 的 [0,64)/[64,128) 纪律。
struct GLPushEntry {
    std::string name;
    GLint       loc        = -1;
    uint32_t    offset     = 0;     // push 块内绝对偏移（0..127）
    uint32_t    floats     = 4;     // glUniform 分量数（mat4=16）
    bool        isMat4     = false;
    bool        isVec3     = false; // 写 3 分量 + w=1（与 UniformValue Vec3 约定一致）
    bool        isInt      = false;
    bool        stepRegion = false; // true = 步级常量区（packStepUniform 分配）
};

struct GLPipeline {
    std::unique_ptr<GLProgram> program;   // L0：RHI 自有 GLSL 编译器（原 render/shader.h）
    GraphicsPipelineDesc desc;
    std::vector<GLPushEntry> pushTable;
    uint32_t stepCursor = 0;   // 步级常量区游标（sky 双 mat4 用满整块 128B）
    uint32_t objCursor  = 64;  // 每对象区游标（[64,128)）
};

class GLDevice final : public IRenderDevice {
public:
    // C1a：宿主已创建 GL 上下文并 current；RHI 不创建窗口/上下文。
    // desc.window.swapBuffers 由宿主提供（present 用）。
    explicit GLDevice(const DeviceDesc& desc);
    ~GLDevice() override;

    Backend    backend() const override { return Backend::OpenGL; }
    DeviceInfo info() const override;

    // B2：结构化设备能力（glGetIntegerv/glGetString 惰性查询，启动时不打印；
    // 与 VK 端 VulkanCaps::toCapabilities 同风格的中文 details 表）
    DeviceCapabilities capabilities() const override;

    BufferHandle   createBuffer(const BufferDesc& desc) override;
    UniformBlockHandle createUniformBlock(uint32_t size) override;
    TextureHandle  createTexture(const TextureDesc& desc) override;
    PipelineStateHandle createPipelineState(const GraphicsPipelineDesc& desc) override;
    // v4：内部辅助（非契约）——GLCommandList::updateBuffer 的立即实现体
    void updateBuffer(BufferHandle buffer, const void* data,
                      uint32_t size, uint32_t offset = 0);

    // v2 对象级销毁（B0）：槽位保留为失效，句柄 id 不复用
    void destroyBuffer(BufferHandle) override;
    void destroyTexture(TextureHandle) override;
    void destroyPipelineState(PipelineStateHandle) override;

    // V3-1：句柄有效性（HandleTable 的 id 范围 + gen 校验）
    bool alive(BufferHandle h)   const override;
    bool alive(TextureHandle h)  const override;
    bool alive(PipelineStateHandle h) const override;
    bool alive(SamplerHandle h)  const override;

    // ---- v2 独立采样器（B2；接口在 IRenderDevice，此前 GL 返回空实现）----
    SamplerHandle createSampler(const SamplerDesc& desc) override;
    void destroySampler(SamplerHandle h) override;
    // 把显式创建的独立采样器关联到纹理（B2：GL 后端内部扩展，不在冻结契约内；
    // 关联后 GLCommandList::bindTexture 对该纹理优先 glBindSampler，
    // 未关联的纹理保持既有行为——只用纹理对象上烘焙的 glTexParameteri）。
    // sampler invalid = 解除关联。
    void attachSampler(TextureHandle texture, SamplerHandle sampler);

    // v2 离屏渲染目标 + 同步回读（B4）
    RenderTargetHandle createRenderTarget(const RenderTargetDesc& desc) override;
    void destroyRenderTarget(RenderTargetHandle) override;
    TextureHandle renderTargetColorTexture(RenderTargetHandle) const override;
    TextureHandle renderTargetDepthTexture(RenderTargetHandle) const override;
    bool readbackTexture(TextureHandle, void* outData, size_t outSize,
                         const ReadbackDesc& = {}) override;

    bool beginFrame() override;   // V3-0：帧号推进 + 延迟销毁队列 flush
    void endFrame()   override;
    void waitIdle()   override;

    // ---- C1a：尺寸推送 + 呈现（RHI 不回查窗口系统）----
    void onResize(int width, int height) override;
    FramebufferSize framebufferSize() const override { return _size; }
    void present() override;   // 调 desc.window.swapBuffers（宿主回调）

    IDeviceContext* immediateContext() override;
    IDeviceContext* createContext(bool deferred) override;   // GL：deferred 即主上下文（立即执行）
    void destroyContext(IDeviceContext*) override {}
    // v4 SRB：轻量版——缓存静态纹理槽
    ShaderBindingHandle createShaderBinding(PipelineStateHandle pipeline,
                                            const ShaderBindingDesc& desc) override;
    void destroyShaderBinding(ShaderBindingHandle) override {}
    const TextureHandle* shaderBindingTextures(ShaderBindingHandle h, uint32_t& count) const;

    // ---- v5 DrawList（GL = CPU arena + 立即翻译；串行，能力门禁恒不并行）----
    bool supportsDrawList() const override { return true; }
    void bindFrameAllocator(FrameAllocator& arena) override;
    bool packStepUniform(PipelineStateHandle pipeline, const char* name,
                         const UniformValue& value, RenderStep& step) override;
    bool packDrawUniform(PipelineStateHandle pipeline, const char* name,
                         const UniformValue& value, uint8_t (&block)[kPushObjectSize]) override;

    uint64_t nativeBuffer(BufferHandle h)   const override;
    uint64_t nativeTexture(TextureHandle h) const override;
    uint64_t nativeSampler(SamplerHandle h) const override;
    uint64_t nativePipeline(PipelineStateHandle h) const override;

    // 内部访问（GLCommandList 使用）
    const GLBuffer&   buffer(BufferHandle h) const;
    const GLTexture&  texture(TextureHandle h) const;   // 注意：GL 的 buffer/texture 是独立 id 空间，不可混用
    const GLSampler&  sampler(SamplerHandle h) const;
    const GLPipeline& pipeline(PipelineStateHandle h) const;
    const GLRenderTarget& renderTarget(RenderTargetHandle h) const;
    // B2：设备上是否存在显式创建的独立采样器。false 时 bindTexture 完全
    // 不触碰 GL_SAMPLER_BINDING 状态，保证遗留路径行为零变化。
    bool hasSamplers() const { return _samplers.size() != 0; }

    // C1a：构造期有效性（上下文缺失/非法 desc 时 false，工厂据此报错）
    bool initialized() const { return _initialized; }

    // V3-15：主帧缓冲采样数（GL 由上下文决定，创建时校验；RT 恒为 1）
    uint32_t msaaSamples() const { return _msaaSamples; }

    // V3-0：销毁走延迟队列（帧在飞的资源不得立即删）。供析构兜底 flushAll。
    detail::DeletionQueue& deletionQueue() { return _delQueue; }

private:
    // v5 DrawList：按名查/建 push 块布局条目（GL 无反射源，首次 pack 顺序分配；
    // 返回表内下标，-1 = 管线未用该名）。仅 Build 期主线程调用。
    int packResolve(PipelineStateHandle pipeline, const char* name,
                    const UniformValue& value, bool stepCall);
    GLPipeline& pipelineMutable(PipelineStateHandle h);

    // C1a：RHI 不持有窗口——尺寸与交换回调来自 DeviceDesc（宿主职责）
    std::string _shaderRootPath;
    FramebufferSize _size;
    NativeWindow    _window;      // 宿主交换回调（present 用；非 GLFW 类型）
    bool _initialized = false;
    uint32_t _msaaSamples = 1;   // 来自 DeviceDesc，须与上下文 GL_SAMPLES 一致
    bool     _probe     = false; // --probe：第 N 帧回读采样点打印
    int      _dumpFrame = 0;     // --dump-frame=N：第 N 帧导出整帧 PPM
    std::vector<std::pair<float, float>> _pixelProbePoints;  // --pixel-probe 屏幕点
    int      _probeFrame = 30;   // --probe-frame=N：探针/采样帧号
    // V3-0：GL 无 fence，帧号由 beginFrame 推进（GL 路径 RenderSystem 每帧调用；
    // 遗留叠加路径的多次调用幂等无副作用）
    uint64_t _frameCount = 0;
    detail::DeletionQueue _delQueue;

    // 句柄表：id = 槽下标 + 1（0 保留为 invalid），gen 校验销毁后复用（V3-1）
    detail::HandleTable<GLBuffer>   _buffers;
    detail::HandleTable<GLTexture>  _textures;
    detail::HandleTable<GLSampler>  _samplers;   // B2 独立采样器
    detail::HandleTable<GLPipeline> _pipelines;
    detail::HandleTable<GLRenderTarget> _renderTargets;   // B4

    std::unique_ptr<GLCommandList> _commandList;
    // v4 SRB：绑定包缓存（随设备存活，槽位不复用）
    struct GLShaderBinding { TextureHandle tex[4]; uint32_t count = 0; };
    std::vector<GLShaderBinding> _shaderBindings;
};

} // namespace rhi

#endif /* GLDevice_h */
