//
//  IRenderDevice.h
//  RHI 抽象层 - 设备接口（资源创建 + 帧循环控制 + 上下文/SRB 工厂）
//  v4：接口命名与语义对齐 Diligent（IRenderDevice/IDeviceContext/PipelineState/
//  SRB/FinishCommandList/ExecuteCommandLists）；句柄模型与帧循环保留自研。
//
#ifndef IRenderDevice_h
#define IRenderDevice_h

#include "RhiTypes.h"
#include "detail/DrawList.h"
#include <cstddef>
#include <memory>
#include <vector>

namespace rhi {

class IDeviceContext;

class IRenderDevice {
public:
    virtual ~IRenderDevice() = default;

    virtual Backend    backend() const = 0;
    virtual DeviceInfo info() const = 0;

    // 结构化设备能力（调试面板展示 + 启动日志 + 上层路径选择）。
    virtual DeviceCapabilities capabilities() const { return {}; }

    // ---- v2 对象级销毁（B0 冻结）----
    // 句柄 id 不复用：销毁后槽位保留为失效，访问返回空对象。
    // GL/VK 均在 B0 实现 buffer/texture/pipeline；uniform block 随 device 回收（E1 细化）。
    virtual void destroyBuffer(BufferHandle) {}
    virtual void destroyTexture(TextureHandle) {}
    virtual void destroyPipelineState(PipelineStateHandle) {}
    virtual void destroyUniformBlock(UniformBlockHandle) {}

    // ---- V3-1：句柄有效性查询 ----
    // 默认只做 valid()（id != 0）；后端接入 HandleTable 后覆写，
    // 增加 id 范围 + gen 代际校验，访问已销毁/越界句柄返回 false 而非静默误用。
    virtual bool alive(BufferHandle h)   const { return h.valid(); }
    virtual bool alive(TextureHandle h)  const { return h.valid(); }
    virtual bool alive(PipelineStateHandle h) const { return h.valid(); }
    virtual bool alive(SamplerHandle h)  const { return h.valid(); }

    // ---- v2 采样器（B2 GL / B3 VK 生效；默认不支持）----
    virtual SamplerHandle createSampler(const SamplerDesc&) { return {}; }
    virtual void destroySampler(SamplerHandle) {}

    // ---- v2 离屏渲染目标（B4 实现；默认不支持）----
    virtual RenderTargetHandle createRenderTarget(const RenderTargetDesc&) { return {}; }
    virtual void destroyRenderTarget(RenderTargetHandle) {}
    virtual TextureHandle renderTargetColorTexture(RenderTargetHandle) const { return {}; }
    // 离屏目标的深度纹理（纯深度目标 / 可采样深度时有效）。V3-17 阴影贴图用。
    virtual TextureHandle renderTargetDepthTexture(RenderTargetHandle) const { return {}; }

    // ---- v2 同步回读（B4 实现；outSize 必须 ≥ 区域字节数）----
    virtual bool readbackTexture(TextureHandle, void* /*outData*/, size_t /*outSize*/,
                                 const ReadbackDesc& = {}) { return false; }

    // ---- 资源生命周期 ----
    // v1：句柄由后端内部表管理；对象级销毁在 M2 补齐（当前随 device 析构统一回收）。
    virtual BufferHandle   createBuffer(const BufferDesc& desc) = 0;
    virtual TextureHandle  createTexture(const TextureDesc& desc) = 0;
    virtual PipelineStateHandle createPipelineState(const GraphicsPipelineDesc& desc) = 0;

    // 绘制级 uniform 块：每个绘制对象独立一块（避免共享 UBO 的逐帧覆盖问题）。
    // GL 后端返回哑句柄（数据经 setDrawUniforms 按名直传）；Vulkan 后端为
    // HOST_VISIBLE UBO + 独立描述符集（binding0=UBO，1..4=白色兜底采样器）。
    virtual UniformBlockHandle createUniformBlock(uint32_t size) = 0;

    // ---- 帧循环 ----
    // GL 后端：执行延迟销毁队列（V3-0 DeletionQueue），恒返回 true
    // Vulkan 后端：beginFrame = 等待 fence + acquire image；endFrame = submit + present
    // 返回 false = 本帧无法开始（swapchain 过期重建中/窗口最小化），上层必须
    // 跳过全部命令录制（此前返回 void 时失败被内部吞掉，上层会录制一个
    // 不会提交的帧——V3-0 止血项）
    virtual bool beginFrame() = 0;
    virtual void endFrame()   = 0;

    // 窗口尺寸变化通知（Vulkan 后端重建 swapchain；GL 后端保存尺寸）
    virtual void onResize(int width, int height) { (void)width; (void)height; }

    // ---- C1a：尺寸查询与呈现（RHI 永不回查窗口系统）----
    struct FramebufferSize {
        uint32_t width  = 0;
        uint32_t height = 0;
    };
    // 默认帧缓冲/离屏目标的像素尺寸（GL：构造/onResize 保存的值；
    // VK：swapchain extent）
    virtual FramebufferSize framebufferSize() const { return {}; }

    // 呈现当前帧。GL：调用 NativeWindow::swapBuffers 回调（宿主拥有窗口）；
    // VK：vkQueuePresentKHR；离屏：no-op。
    // C1b 起由 RenderSystem::renderFrame 统一调用。
    virtual void present() {}

    // ---- v4：录制上下文（Diligent 语义：每条上下文单线程录制）----
    // immediate 恒 1 条（主线程：串行内联 + executeCommandLists + 帧收尾）；
    // deferred 按段常驻（分发层每段指派一条、段数 == 池线程数，同一帧内
    // 每条至多录一段），由 finishCommandList / immediate 的
    // executeCommandLists 显式收发。
    // GL 后端：deferred 返回主上下文（立即执行，串行语义不变）。
    // 纪律（对齐 Diligent，契约级）：
    //   · 一条上下文同一时刻只允许一个线程录制；
    //   · deferred 的命令必须当帧 finishCommandList 并执行（资源生命周期挂帧 fence）；
    //   · 多线程共享资源需显式状态管理——单元尾部屏障由后端自动插入。
    // 生命周期：上下文由设备持有、跨帧复用；上层不得每帧新建。
    virtual IDeviceContext* immediateContext() = 0;
    virtual IDeviceContext* createContext(bool /*deferred*/) { return immediateContext(); }
    virtual void destroyContext(IDeviceContext*) {}

    // ---- v4：着色器资源绑定包（SRB，Diligent 模式）----
    // 管线创建期已反射资源变量；把静态资源集（材质纹理）与管线绑定成可缓存
    // 对象，绘制时 setShaderBinding 一次生效。逐帧变化的动态纹理仍走
    // bindTexture（低层通道）。绑定对象随设备存活（缓存性质，槽位不复用）。
    virtual ShaderBindingHandle createShaderBinding(PipelineStateHandle pipeline,
                                                    const ShaderBindingDesc& desc) { (void)pipeline; (void)desc; return {}; }
    virtual void destroyShaderBinding(ShaderBindingHandle) {}

    // ---- 原生句柄（app 层接入第三方库用，如 ImGui Vulkan backend）----
    struct NativeHandles {
        uint64_t instance       = 0;   // VkInstance
        uint64_t physicalDevice = 0;   // VkPhysicalDevice
        uint64_t device         = 0;   // VkDevice
        uint64_t queue          = 0;   // VkQueue
        uint64_t renderPass     = 0;   // B1 后恒为 0（dynamic rendering；ImGui 用 UseDynamicRendering）
        uint32_t queueFamily    = 0;
        uint32_t minImageCount  = 2;
        uint32_t imageCount     = 2;
        // B1 追加（契约"只加不改"）：默认渲染目标附件格式（VkFormat 原始值），
        // 供宿主侧构建 PipelineRenderingCreateInfo / 兼容附件
        uint32_t colorFormat    = 0;   // swapchain 图像格式（VkFormat）
        uint32_t depthFormat    = 0;   // 深度附件格式（VkFormat）
        // V3-15：主帧缓冲采样数。宿主接 ImGui 时必须把它填进
        // ImGui_ImplVulkan_InitInfo::MSAASamples，否则每帧都会报采样数不匹配。
        uint32_t msaaSamples    = 1;
    };
    virtual bool nativeHandles(NativeHandles& out) const { (void)out; return false; }

    // 等待 GPU 完成（调试/销毁前用；GL: glFinish；Vulkan: vkDeviceWaitIdle）
    virtual void waitIdle() = 0;

    // ---- v5：帧图（数据驱动录制；见 detail/DrawList.h）----
    // 支持声明：false = 后端未接帧图，分发器整帧回退闭包路径（GL 现状）。
    virtual bool supportsDrawList() const { return false; }
    // 每帧 Build 前调用一次：把本帧槽位的 arena 后备（VK=持久映射）与
    // 各区配置（对齐/零块/定长块）绑给图。后端持有存储，图持有游标。
    virtual void bindFrameAllocator(FrameAllocator& arena) { (void)arena; }
    // Build 期 uniform 打包（主线程；录制的 setUniform 的 Build 版）：
    //   packStepUniform：解析名字→偏移/类型，写入 step.stepPush（步级常量，
    //     如 uViewProj/uLightMat/uViewMat——本步所有绘制共用一份）。
    //   packDrawUniform：写入调用方的 64B 每对象块（emit 侧随后整块进 arena P 区）。
    // 两者的名字→偏移解析与录制期 setUniform 同源（VK=SPIR-V 反射表；
    // Reversed-Z 修正规则一致：名字含 Proj/MVP 才修正）。返回 false = 管线未用该名。
    virtual bool packStepUniform(PipelineStateHandle pipeline, const char* name,
                                 const UniformValue& value, RenderStep& step) {
        (void)pipeline; (void)name; (void)value; (void)step; return false;
    }
    virtual bool packDrawUniform(PipelineStateHandle pipeline, const char* name,
                                 const UniformValue& value, uint8_t (&block)[kPushObjectSize]) {
        (void)pipeline; (void)name; (void)value; (void)block; return false;
    }
    // 设备丢失（驱动重置/TDR）：true 后渲染停止，上层应保存现场并重建设备。
    virtual bool deviceLost() const { return false; }

    // ---- 逃生舱（按类型拆分，消除 nativeHandle(RhiHandle) 的跨类型歧义）----
    // 返回后端原生句柄：GL → GLuint；Vulkan → VkBuffer/VkImage/VkPipeline 等。
    // 用于过渡期与旧 GL 代码 / 第三方库互操作；正式路径不要依赖。
    // 默认返回 0，后端按支持的类型覆写。
    virtual uint64_t nativeBuffer(BufferHandle h)   const { (void)h; return 0; }
    virtual uint64_t nativeTexture(TextureHandle h) const { (void)h; return 0; }
    virtual uint64_t nativeSampler(SamplerHandle h) const { (void)h; return 0; }
    virtual uint64_t nativePipeline(PipelineStateHandle h) const { (void)h; return 0; }
};

} // namespace rhi

#endif /* IRenderDevice_h */
