//
//  VulkanDevice.h
//  RHI Vulkan 后端 - 设备实现
//
//  M3 范围：
//  - instance（含 macOS portability 枚举）+ GLFW surface
//  - 物理设备/队列族选择 + logical device
//  - swapchain（FIFO/vsync）+ image views + framebuffers + render pass（无深度附件）
//  - 单命令缓冲逐帧录制，fence/semaphore 同步
//  - Buffer：HOST_VISIBLE 持久映射（小数据量够用，大缓冲 M4 换 staging 上传）
//  - Pipeline：SPIR-V（构建期 glslangValidator 编译 res/shaders_vk/）
//
#ifndef VkDevice_h
#define VkDevice_h

#include "../IRenderDevice.h"
#include "../detail/CommandUnitPool.h"
#include "../detail/DeletionQueue.h"
#include "../detail/HandleTable.h"
#include "VulkanDescriptors.h"
#include "VulkanFrames.h"
#include "VulkanPipelines.h"
#include "VulkanSwapchain.h"
#include "VulkanCommon.h"
#include "VulkanCaps.h"
#include <vector>
#include <string>
#include <functional>
#include <memory>
#include <thread>
#include <shared_mutex>
#include <mutex>

namespace rhi {

class VulkanCommandList;

class VulkanDevice final : public IRenderDevice {
public:
    // C1a：由 DeviceDesc 构造（RHI 不碰 GLFW）。surface 来源优先级
    // externalSurface → desc.createSurface(instance) → 按平台自建；
    // 失败原因写入 outError，工厂据此返回诊断信息。
    explicit VulkanDevice(const DeviceDesc& desc, std::string& outError);
    ~VulkanDevice() override;

    // 构造期有效性（instance/physicalDevice/device 建立成功）
    bool initialized() const { return _initialized; }
    bool deviceLost() const override { return _deviceLost; }

    Backend    backend() const override { return Backend::Vulkan; }
    DeviceInfo info() const override;
    DeviceCapabilities capabilities() const override;   // A3/B0: 结构化能力 + 运行时状态表

    BufferHandle   createBuffer(const BufferDesc& desc) override;
    TextureHandle  createTexture(const TextureDesc& desc) override;
    PipelineStateHandle createPipelineState(const GraphicsPipelineDesc& desc) override;
    UniformBlockHandle createUniformBlock(uint32_t size) override;

    // v2 对象级销毁（B0）：槽位保留为失效，句柄 id 不复用
    void destroyBuffer(BufferHandle) override;
    void destroyTexture(TextureHandle) override;
    void destroyPipelineState(PipelineStateHandle) override;
    void destroyUniformBlock(UniformBlockHandle) override;

    // V3-1：句柄有效性（HandleTable 的 id 范围 + gen 校验）
    bool alive(BufferHandle h)   const override;
    bool alive(TextureHandle h)  const override;
    bool alive(PipelineStateHandle h) const override;

    // v2 离屏渲染目标 + 同步回读（B4）
    RenderTargetHandle createRenderTarget(const RenderTargetDesc& desc) override;
    void destroyRenderTarget(RenderTargetHandle) override;
    TextureHandle renderTargetColorTexture(RenderTargetHandle) const override;
    TextureHandle renderTargetDepthTexture(RenderTargetHandle) const override;
    bool readbackTexture(TextureHandle, void* outData, size_t outSize,
                         const ReadbackDesc& = {}) override;

    bool beginFrame() override;
    void endFrame()   override;   // C1b 语义：录制提交（不再含 present）
    void waitIdle()   override;
    void onResize(int width, int height) override;

    // ---- C1a：尺寸查询 + 呈现（RHI 不回查窗口系统）----
    FramebufferSize framebufferSize() const override { return _size; }
    void present() override;   // vkQueuePresentKHR（离屏 no-op）

    IDeviceContext* immediateContext() override;
    IDeviceContext* createContext(bool deferred) override;
    void destroyContext(IDeviceContext*) override {}   // 上下文随设备存活（v4 缓存语义）
    // ---- v5：帧图（数据驱动录制）----
    bool supportsDrawList() const override { return true; }
    void bindFrameAllocator(FrameAllocator& arena) override;
    bool packStepUniform(PipelineStateHandle pipeline, const char* name,
                         const UniformValue& value, RenderStep& step) override;
    bool packDrawUniform(PipelineStateHandle pipeline, const char* name,
                         const UniformValue& value, uint8_t (&block)[kPushObjectSize]) override;
    // v4 SRB：轻量版——缓存静态纹理槽（槽位语义同 bindTexture 0..3）
    ShaderBindingHandle createShaderBinding(PipelineStateHandle pipeline,
                                            const ShaderBindingDesc& desc) override;
    void destroyShaderBinding(ShaderBindingHandle) override {}
    const TextureHandle* shaderBindingTextures(ShaderBindingHandle h, uint32_t& count) const;
    // v4：immediate 收编 deferred 命令缓冲（executeCommandLists 内部调用）
    void queuePendingCommandBuffer(VkCommandBuffer cb);
    // 设备级命令池（一次性提交用；命令列表各自持有私有池）
    VkCommandPool commandPool() const { return _commandPool; }
    uint32_t      queueFamily() const { return _queueFamily; }
    uint64_t nativeBuffer(BufferHandle h)   const override;
    uint64_t nativeTexture(TextureHandle h) const override;
    uint64_t nativePipeline(PipelineStateHandle h) const override;
    bool nativeHandles(NativeHandles& out) const override;

    // 内部访问（VulkanCommandList 使用）
    const std::string& shaderRootPath() const { return _shaderRootPath; }
    ::VkDevice           vkDeviceHandle() const { return _device; }
    VkExtent2D       swapchainExtent() const { return _swapchain.extent(); }
    VkFormat         swapchainFormat() const { return _swapchain.format(); }
    VkFormat         depthFormat() const { return _swapchain.depthFormat(); }
    bool             dynamicRendering() const { return _dynamicRendering; }
    PFN_vkCmdBeginRenderingKHR beginRenderingFn() const { return _vkBeginRendering; }
    PFN_vkCmdEndRenderingKHR   endRenderingFn() const { return _vkEndRendering; }

    // 后端内部资源访问（句柄 id = 下标+1，同 GL 后端约定）
    VulkanBufferRes   bufferRes(BufferHandle h) const { return _buffers.get(h.id); }   // v4 按值
    // v4：命令流 updateBuffer 用（staging 拷贝目标）
    VkBuffer  bufferVk(BufferHandle h)  const { return _buffers.get(h.id).buffer; }
    uint32_t  bufferSize(BufferHandle h) const { return _buffers.get(h.id).size; }
    VulkanPipelineRes pipelineRes(PipelineStateHandle h) const { return _pipelines.get(h.id); }   // v4 按值
    VulkanTextureRes  textureRes(TextureHandle h) const { return _textures.get(h.id); }   // v4 按值
    VkUniformBlockRes uniformBlockRes(UniformBlockHandle h) const { return _uniformBlocks.get(h.id); }   // v4 按值
    VulkanRenderTargetRes renderTargetRes(RenderTargetHandle h) const { return _renderTargets.get(h.id); }   // v4 按值
    VulkanTextureRes&       textureResMut(TextureHandle h) { return _textures.get(h.id); }
    UniformBlockHandle defaultUniformBlock() const { return _defaultUniformBlock; }
    VkPipelineLayout   pipelineLayout() const { return _descs.pipelineLayout(); }
    uint32_t           texSlotCount() const { return _descs.texSlotCount(); }

    // ---- V3-14：命令列表按帧槽位自持 uniform 环，设备只提供创建期资源 ----
    VulkanMemoryAllocator* memAllocator() { return &_memAlloc; }
    uint32_t           minUboAlignment() const { return _descs.minAlign(); }
    // ---- v5：帧图 arena（翻译器使用；单 buffer 四段 + per-slot set0）----
    VkDescriptorSet arenaFrameSet(uint32_t slot) const {
        return slot < _arena.size() ? _arena[slot].frameSet : VK_NULL_HANDLE;
    }
    VkBuffer arenaInstanceBuffer(uint32_t slot) const {
        return slot < _arena.size() ? _arena[slot].buffer : VK_NULL_HANDLE;
    }
    bool createFrameSet(VkBuffer ringBuffer, uint32_t tag, VkDescriptorSet& outSet) {
        return _descs.createFrameSet(ringBuffer, tag, outSet);
    }
    VkDescriptorSet fallbackTextureSet(uint32_t slot) const { return _descs.fallbackSet(slot); }
    // 纹理的采样描述符集。上传还没执行（帧内创建 → 延迟到下一帧，布局仍是
    // UNDEFINED）时返回空，让命令列表退到白纹理兜底——否则会拿未转换布局的
    // image 出图（VUID-vkCmdDraw-None-09600，画面也是未定义内容）。
    VkDescriptorSet textureSet(TextureHandle h) const {
        if (!_textures.alive(h)) return VK_NULL_HANDLE;
        const VulkanTextureRes& t = _textures.get(h.id);
        if (t.layout == VK_IMAGE_LAYOUT_UNDEFINED) return VK_NULL_HANDLE;
        return t.set;
    }

    // B1：dynamic rendering 下由 command list 调用的布局屏障与附件视图
    VkImageView currentColorView() const;          // 当前 swapchain image view
    VkImageView depthImageView() const { return _swapchain.depthView(); }
    // V3-15：主帧缓冲 MSAA
    uint32_t    msaaSamples() const { return _swapchain.msaaSamples(); }
    VkImageView msaaColorView() const { return _swapchain.msaaColorView(); }
    VkImageView msaaDepthView() const { return _swapchain.msaaDepthView(); }
    void recordMsaaBeginBarriers(VkCommandBuffer cb) { _swapchain.recordMsaaBeginBarriers(cb); }
    // beginRenderPass 前的图像布局屏障（color → COLOR_ATTACHMENT / depth 首帧转换）
    void recordBeginPassBarriers(VkCommandBuffer cb, const RenderPassDesc& desc);
    // B4：离屏 RT 的布局屏障（命令列表在 RT 分支调用）
    void recordRenderTargetBeginBarriers(VkCommandBuffer cb, RenderTargetHandle rt);
    void recordRenderTargetEndBarriers(VkCommandBuffer cb, RenderTargetHandle rt);
    // endFrame 提交前的 color → PRESENT_SRC 转换（dynamic rendering 无自动 finalLayout）
    void recordPresentBarrier(VkCommandBuffer cb);
    VkCommandBuffer commandBuffer() const;   // 主列表本帧的命令缓冲（定义在 .cpp）
    uint32_t currentImageIndex() const { return _imageIndex; }
    void bindInstanceVertexBuffer(VkCommandBuffer cb, BufferHandle h) const;

private:
    friend class VulkanCommandList;
    bool createInstance();   // 失败返回 false（外层置 outError → 触发 GL 自动回退）
    bool createSurface(std::string& outError);   // C1a：externalSurface → 回调 → 平台自建
    void pickPhysicalDevice();
    void createLogicalDevice();
    void createSwapchainObjects();   // swapchain + views + depth（B1：无 renderpass/framebuffer）
    void destroySwapchainObjects();
    void createCommandObjects();
    IDeviceContext* createUnitList();   // 单元池工厂：建一条可独立录制的列表
    void setupUnitPool();               // 把工厂挂到 _units（初始化期调用一次）
    void createSyncObjects();
    void createDescriptorObjects();  // 描述符布局/池 + 帧 uniform 环（委托 VulkanDescriptors）
    // A1: Validation Layer + Debug Utils
    void setupDebugValidation(std::vector<const char*>& exts, std::vector<const char*>& layers);
    void createDebugMessenger();
    static VKAPI_ATTR VkBool32 VKAPI_CALL debugCallback(
        VkDebugUtilsMessageSeverityFlagBitsEXT severity,
        VkDebugUtilsMessageTypeFlagsEXT type,
        const VkDebugUtilsMessengerCallbackDataEXT* data, void* userData);
    void setObjName(VkObjectType type, uint64_t handle, const char* name);   // 对象命名（RenderDoc/capture 可读）
    void deferGpuWork(std::function<void(VkCommandBuffer)> fn, std::function<void()> onComplete = nullptr);
    void drainDeferredGpuWork();
    void createWhiteFallbackTexture();
    VkFormat findDepthFormat() const;
    // v5：帧图 arena（per-slot 单 buffer 四段 + set0；init 期一次建好）
    void createFrameAllocator();
    // v5：packStep/packDraw 共用的 名字→偏移/类型 解析 + 写块（反射表同源 setUniform）
    bool packUniformResolve(PipelineStateHandle pipeline, const char* name,
                            const UniformValue& value, uint32_t& outOffset, uint32_t& outSize,
                            bool& outIsMat4);
    // 一次性提交：临时命令缓冲上执行录制回调并等待完成（纹理上传等初始化用）
    void submitOneTime(std::function<void(VkCommandBuffer)> record, std::function<void()> onComplete = nullptr);

    // --dump-frame=N：整帧回读导出 PPM（一次性调试设施，同步等待；endFrame 末尾调用）
    void dumpFrameReadback();

    bool beginFrameInternal();       // 失败（swapchain 过期）返回 false，本帧跳过

    // C1a：RHI 不持有窗口——desc 保存宿主窗口描述与 surface 来源，
    // _size 为帧缓冲像素尺寸（onResize 推送）
    DeviceDesc   _desc;
    std::string  _shaderRootPath;
    FramebufferSize _size;
    bool         _initialized = false;
    // V3-16：设备丢失（驱动重置/TDR）。置位后停止一切 GPU 工作，等上层重建。
    bool         _deviceLost = false;
    bool         _surfaceOwned = false;   // true = RHI 负责销毁 surface

    VkInstance       _instance       = VK_NULL_HANDLE;
    VkSurfaceKHR     _surface        = VK_NULL_HANDLE;
    VkPhysicalDevice _physicalDevice = VK_NULL_HANDLE;
    ::VkDevice           _device         = VK_NULL_HANDLE;
    uint32_t         _queueFamily    = 0;
    VkQueue          _queue          = VK_NULL_HANDLE;

    // V3-3：交换链 + 深度附件 + per-image 信号量都归 VulkanSwapchain
    VulkanSwapchain _swapchain;

    VkCommandPool _commandPool = VK_NULL_HANDLE;
    // V3-4：每槽位 命令缓冲 + fence + image-available 信号量
    VulkanFrames _frames;

    // v5：帧图 arena —— 每帧槽一份持久映射大 buffer（U/B/I/P 四段）+ 指向它的 set0。
    // 替代"每命令列表每槽 1MB 环"：全帧动态数据集中一处，描述符经济 1/N。
    // 生命周期与设备同；Build 期脏写安全由槽位轮转保证（fence 已等的槽才可写）。
    struct ArenaSlot {
        VkBuffer        buffer    = VK_NULL_HANDLE;
        VulkanMemAlloc  mem;
        void*           mapped    = nullptr;
        VkDescriptorSet frameSet  = VK_NULL_HANDLE;   // set0：binding0=绘制数据/binding1=骨骼
        uint32_t        totalBytes = 0;
    };
    std::vector<ArenaSlot> _arena;   // 下标 = 帧槽位

    // A3: 物理设备能力（初始化时探测一次）
    VulkanCaps _caps;
    // V3-3：管线创建 + 管线缓存归 VulkanPipelines
    VulkanPipelines _pipes;

    // E1：内存子分配器（页内 first-fit + 大额专用），替换逐资源 vkAllocateMemory
    VulkanMemoryAllocator _memAlloc;

    // V3-3：描述符与绑定资源（布局/池/帧 uniform 环）归 VulkanDescriptors
    VulkanDescriptors _descs;
    // A1: 验证层与调试工具
    bool                  _validationEnabled = false;
    bool                  _descriptorIndexing = false;
    bool                  _debugUtilsEnabled = false;
    VkDebugUtilsMessengerEXT _debugMessenger = VK_NULL_HANDLE;
    PFN_vkSetDebugUtilsObjectNameEXT _setNameFn = nullptr;
    PFN_vkCreateDebugUtilsMessengerEXT _createDebugMessengerFn = nullptr;
    PFN_vkDestroyDebugUtilsMessengerEXT _destroyDebugMessengerFn = nullptr;
    detail::HandleTable<VulkanTextureRes> _textures;
    TextureHandle _whiteTex;
    TextureHandle _whiteCubeTex;
    detail::HandleTable<VulkanRenderTargetRes> _renderTargets;   // B4：离屏渲染目标
    detail::HandleTable<VkUniformBlockRes> _uniformBlocks;
    UniformBlockHandle _defaultUniformBlock;   // 未显式持有 block 的绘制使用

    // 每槽位 image-available / in-flight fence → 归 VulkanFrames
    // 每个 swapchain image 一个 render-done semaphore → 归 VulkanSwapchain

    uint32_t _imageIndex     = 0;
    bool     _frameActive    = false;
    bool     _frameSkipped   = false;

    bool     _frameSubmitted = false;   // C1b 语义：endFrame 已提交，present 可执行
    // V3-0：帧号（非 swapchain image 下标）。延迟销毁队列的时基：
    // destroy* 登记 _frameCount + deleteLagFrames()，beginFrame 在 fence 等待后 flush。
    uint64_t _frameCount     = 0;
    detail::DeletionQueue _delQueue;

    // 删除登记的滞后帧数。硬规则：lag ≥ 帧在飞数（第 N 帧登记，第 N+lag 帧
    // 的 beginFrame 等的是第 N+lag-槽数 帧的 fence，lag = 槽数时刚好保证 GPU 用完）。
    // 取 max(槽数, kLagFrames)：槽数 2 时与旧常量等价；将来 3 帧在飞
    // （Metal 风格）自动跟随；shutdown 期 _frames 已回收（槽数 0）时回落
    // 常量，不早于旧值。
    uint64_t deleteLagFrames() const {
        const uint64_t slots = _frames.slotCount();
        const uint64_t lag   = detail::DeletionQueue::kLagFrames;
        return slots > lag ? slots : lag;
    }

    detail::HandleTable<VulkanBufferRes>   _buffers;
    detail::HandleTable<VulkanPipelineRes> _pipelines;
    // V3-13：延迟纹理上传回调里的句柄占位（分配完成后回填，避免预测 id）
    std::vector<std::shared_ptr<TextureHandle>> _deferredTexHandles;

    // 帧内请求的一次性 GPU 工作（纹理上传等）：render pass 活跃时提交会触发
    // DEVICE_LOST（MoltenVK），统一延迟到下一帧 beginFrame 执行
    struct DeferredGpuWork {
        std::function<void(VkCommandBuffer)> record;
        std::function<void()> onComplete;   // 提交并等待完成后执行（如 staging 销毁）
    };
    std::vector<DeferredGpuWork> _deferredGpu;

    // B1：Dynamic Rendering（VK_KHR_dynamic_rendering；Vulkan 1.3 core）。
    // 管线不再绑定 renderPass → resize 重建 swapchain 无需重建 PSO。
    // 1.2 设备走扩展 + KHR 函数指针；1.3 设备走 core 特性（函数仍用 KHR 别名，
    // 已提升扩展在驱动中保留 KHR 入口点）。
    bool _dynamicRendering = false;
    uint32_t _deviceApiVersion = 0;
    PFN_vkCmdBeginRenderingKHR _vkBeginRendering = nullptr;
    PFN_vkCmdEndRenderingKHR   _vkEndRendering = nullptr;

    std::unique_ptr<VulkanCommandList> _commandList;
    // v4：immediate.executeCommandLists 登记的待提交缓冲（任务号序 = 提交序）；
    // endFrame 消费（补 present 屏障后一次 vkQueueSubmit）。
    std::vector<VkCommandBuffer> _pendingCmdBuffers;
    // v4 SRB：绑定包缓存（随设备存活，槽位不复用）
    struct ShaderBindingRes { TextureHandle textures[4]; uint32_t count = 0; };
    std::vector<ShaderBindingRes> _shaderBindings;
    mutable std::shared_mutex _srbMutex;   // v4：SRB 表跨 worker 并发（首帧惰性创建）
    // v3：录制单元池（簿记与将来的 Metal/D3D12 共用，见 detail/CommandUnitPool.h）
    detail::CommandUnitPool _units;

    // 资源创建锁：稳态下资源都在主线程建；但首帧的新对象可能由录制 worker
    // 惰性创建（画到才建），而 VulkanMemoryAllocator / 句柄表不加锁 → 必须串行化。
    // 只有创建期付代价（每资源一次），绘制期零开销。recursive：createRenderTarget
    // 内部会调 createTexture。
    std::recursive_mutex _createMutex;

    std::string _adapterName;
};

} // namespace rhi

#endif /* VkDevice_h */
