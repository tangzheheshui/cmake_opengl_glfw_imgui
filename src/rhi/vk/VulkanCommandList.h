//
//  VulkanCommandList.h
//  RHI Vulkan 后端 - 命令录制实现（直译器）
//
#ifndef VulkanCommandList_h
#define VulkanCommandList_h

#include "../IDeviceContext.h"
#include "../detail/FrameUniformRing.h"
#include "VulkanCommon.h"
#include <thread>

namespace rhi {

class VulkanDevice;

// 每帧槽的 secondary 数量（一帧最多几个拆批步各用一段；不够会触发告警并回退串行）
constexpr uint32_t kSecondaryPerSlot = 8;

class VulkanCommandList final : public IDeviceContext {
public:
    explicit VulkanCommandList(VulkanDevice* device, bool deferred = false);
    ~VulkanCommandList() override;

    void beginRenderPass(const RenderPassDesc& desc) override;
    void endRenderPass() override;

    void bindPipeline(PipelineStateHandle pipeline) override;
    void setUniform(const char* name, const UniformValue& value) override;
    void setDrawConstants(const void* data, uint32_t size) override;
    // ---- v4：命令流 updateBuffer / deferred 收发 / SRB ----
    void updateBuffer(BufferHandle buffer, const void* data,
                      uint32_t size, uint32_t offset = 0) override;
    bool bindDynamicVertexBuffer(uint32_t binding, const void* data, uint32_t size) override;
    bool bindDynamicIndexBuffer(const void* data, uint32_t size) override;
    IDeviceContext* finishCommandList() override;
    void executeCommandLists(uint32_t count, IDeviceContext* const* lists) override;
    void setShaderBinding(ShaderBindingHandle binding) override;
    void bindVertexBuffer(BufferHandle buffer, uint32_t binding = 0) override;
    void bindIndexBuffer(BufferHandle buffer) override;
    void bindTexture(TextureHandle texture, uint32_t slot = 0,
                     const char* samplerName = nullptr) override;
    void setViewport(float x, float y, float w, float h) override;
    void viewportSize(uint32_t& w, uint32_t& h) const override { w = _vpW; h = _vpH; }
    void setBoneData(const void* data, uint32_t size) override;   // 骨骼动画（E6）
    void setScissor(int x, int y, int w, int h) override;   // C2：VK 帧缓冲即左上原点，直接透传

    void draw(uint32_t vertexCount, uint32_t firstVertex = 0) override;
    void drawIndexed(uint32_t indexCount, uint32_t instanceCount = 1, uint32_t firstIndex = 0) override;

    // ---- v5：帧图执行（beginStep/endStep/executePackets；详录见 IDeviceContext.h）----
    void beginStep(const RenderStep& step) override;
    void endStep() override;
    void executePackets(const FrameGraph& graph, const DrawPacket* pkts, uint32_t count) override;
    // ---- v5 阶段 1b：secondary 并行翻译 ----
    void beginSecondary(const RenderStep& step) override;
    void endSecondary() override;
    void executeSecondary(IDeviceContext* secondary) override;
    // primary 拼接用：取本帧最近录好的 secondary（endSecondary 之后仍可访问）
    VkCommandBuffer secondaryCommandBuffer() const {
        if (_slot >= _secondaryUsed.size() || _secondaryUsed[_slot] == 0) return VK_NULL_HANDLE;
        return _secondaryCmdBuffers[_slot * kSecondaryPerSlot + _secondaryUsed[_slot] - 1];
    }
    // 本帧是否还有可用的 secondary 槽（池耗尽则回退串行）
    bool secondaryAvailable() const {
        return _slot < _secondaryUsed.size() && _secondaryUsed[_slot] < kSecondaryPerSlot;
    }

    void pushDebugLabel(const char* label) override;   // M3: no-op（需 debug 扩展）
    void popDebugLabel() override;
    uint64_t nativeCommandBuffer() const override;

    // V3-6：命令缓冲按帧槽位各一份（两帧在飞时不能共用）。
    // 设备在命令池就绪后调用一次；失败返回 false，该列表不可用。
    bool initCommandBuffers(uint32_t slots);
    // 每帧开头：重置并开始录制本槽位命令缓冲，同时把绑定缓存/uniform 偏移/
    // 采样槽按帧归零（新命令缓冲里旧绑定不再有效）。
    void beginFrameSlot(uint32_t slot) override;
    // 本帧是否录过东西（没录过的单元不提交）
    bool used() const { return _used; }
    bool recordingHasContent() const override { return _used; }
    // 单元尾部内存屏障：让本单元全部写入对本 submit 内后续单元/主列表以及
    // 同队列后续提交可见（Vulkan 同 submit 内命令缓冲按序执行但没有隐式
    // 内存依赖——跨单元读写如 阴影→地面、块→UI 需要显式屏障）。
    void recordEndBarrier();
    bool isDeferred() const { return _deferred; }
    void markUsed() { _used = true; }
    uint32_t slot() const { return _slot; }
    VkCommandBuffer commandBuffer() const {
        // 阶段 1b：录 secondary 时返回 secondary，否则 primary
        if (_activeSecondary) return _activeSecondary;
        return _slot < _cmdBuffers.size() ? _cmdBuffers[_slot] : VK_NULL_HANDLE;
    }

private:
    void applyPushConstants();
    // 拆分绑定：set0（动态偏移，每绘制必绑）+ set1..N（纹理槽，变化才绑）
    void bindDescriptorState();
    // V3-12：记录本 Pass 实际附件格式（beginRenderPass 时算一次，bindPipeline 比对）
    void recordPassFormats(bool hasColor, Format colorFormat, bool hasDepth, Format depthFormat,
                           uint32_t samples);

    VulkanDevice* _device = nullptr;

    // pipeline layout 由 VulkanDevice 持有（所有管线共用，固定 push 布局），
    // 通过 _device->pipelineLayout() 访问

    // V3-14：每条列表自己的命令池。Vulkan 规定同一个命令池不能跨线程并发录制，
    // 多线程录制的前提就是"一线程一列表一命令池"。
    VkCommandPool _pool = VK_NULL_HANDLE;
    std::vector<VkCommandBuffer> _cmdBuffers;   // 下标 = 帧槽位（primary）
    // v5 阶段 1b：secondary 池——每槽 kSecondaryPerSlot 个（一帧多个拆批步各用一段；
    // 帧内 executeCommands 后到 submit 前内容仍被引用，不能重置，故按槽轮转）。
    std::vector<VkCommandBuffer> _secondaryCmdBuffers;  // [slot * kSecondaryPerSlot + i]
    std::vector<uint32_t>        _secondaryUsed;        // 每槽本帧已用数（beginFrameSlot 归零）
    VkCommandBuffer _activeSecondary = VK_NULL_HANDLE;  // 非空 = executePackets 录它而非 primary
    // V3-14：每条列表自己按帧槽位持有一条 uniform 环 + 对应的 set0。
    // 这是多线程录制的前提——两条列表各写各的环，不抢游标。
    std::vector<detail::FrameUniformRing> _rings;
    std::vector<VkDescriptorSet> _frameSets;
    uint32_t _slot = 0;
    bool     _used = false;
    uint32_t _vpW = 0, _vpH = 0;   // 最近一次视口（viewportSize 查询）

    // 调试期线程归属检查：一条列表同时只能被一个线程录制
    std::thread::id _ownerThread;
    bool _deferred = false;            // v4：deferred 上下文（createContext(true) 创建）
    ShaderBindingHandle _boundBinding; // v4：当前 SRB（setShaderBinding 写，draw 消费）
    bool            _ownerSet = false;
    void claimThread();

    PipelineStateHandle _curPipeline;
    BufferHandle   _curVertexBuffer;
    BufferHandle   _curIndexBuffer;
    bool           _inRenderPass = false;
    RenderTargetHandle _curRenderTarget;   // B4：当前离屏 RT（invalid = swapchain）

    // ---- V3-2 绑定状态 ----
    // 采样槽：bindTexture 只记录，draw 时解析成纹理各自的描述符集
    TextureHandle _texSlots[kMaxTexSlots];
    // 当前绘制数据块在帧内环里的偏移（setDrawConstants 更新）
    uint32_t      _uniformOffset = 0;
    // 骨骼矩阵块偏移（E6；setBoneData 更新，未用时指零块）
    uint32_t      _boneOffset = 0;
    // 去重缓存：和上次绑定完全一致就跳过 vkCmdBindDescriptorSets
    VkDescriptorSet _lastSets[1 + kMaxTexSlots] = {};
    uint32_t        _lastOffset = UINT32_MAX;
    uint32_t        _lastBoneOffset = UINT32_MAX;

    // V3-12：本 Pass 实际附件格式 + 与当前管线不匹配时跳过绘制
    bool   _passHasColor = false;
    bool   _passHasDepth = false;
    Format _passColorFormat = Format::BGRA8_SRGB;
    Format _passDepthFormat = Format::Depth32F;
    uint32_t _passSamples   = 1;
    bool   _formatMismatch  = false;
    // v5：本帧默认帧缓冲是否已被某个 step 打开过（首用布局转换判定——
    // 对应 legacy ScenePass rpClear.firstDefaultTargetUse 的职责，帧图路径由
    // 上下文自己簿记，业务层不再传）。beginFrameSlot 归零。
    bool   _defaultTargetUsed = false;
    // v5 阶段 1b：本步是否经 secondary 提供内容（beginStep 设，beginRenderPass 读 ri.flags）
    bool   _secondaryContents = false;

    float _pushData[32] = {};   // 128B push constant 填充区
    bool  _pushDirty    = false;
};

} // namespace rhi

#endif /* VulkanCommandList_h */
