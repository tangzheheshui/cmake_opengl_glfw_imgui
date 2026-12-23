//
//  IDeviceContext.h
//  RHI 抽象层 - 命令上下文接口（v4：Diligent 对齐）
//
//  使用模式（每帧）：
//    auto* cmd = device->commandList();
//    cmd->beginRenderPass(passDesc);          // 对应一个帧级 Pass（阴影/主渲染/拾取）
//      cmd->bindPipeline(pipe);               // 对应 Pass 内的绘制策略
//      cmd->setUniform("uMVP", value);        // bind 之后、draw 之前，任意多次
//      cmd->bindVertexBuffer(vb);
//      cmd->bindIndexBuffer(ib);
//      cmd->drawIndexed(indexCount);
//    cmd->endRenderPass();
//
#ifndef IDeviceContext_h
#define IDeviceContext_h

#include "RhiTypes.h"
#include "detail/FrameGraph.h"

namespace rhi {

class IDeviceContext {
public:
    virtual ~IDeviceContext() = default;

    // ---- v4 帧开始通知（每帧由 device 对每条上下文调用一次）----
    // 后端在此重置本槽位命令缓冲 / 归零帧内数据环 / 清空绑定缓存。
    // 语义：调用之后到 endFrame 之前，同一条上下文只应被一个线程录制。
    virtual void beginFrameSlot(uint32_t /*slot*/) {}

    // 本帧是否录入了内容。延迟提交后端据此过滤空命令缓冲；立即执行后端恒 true。
    virtual bool recordingHasContent() const { return true; }

    // ---- v4：deferred 收发（Diligent 语义）----
    // deferred：结束录制并封包（当帧必须调用——资源生命周期挂帧 fence）。
    // 返回自身（作为 executeCommandLists 的输入元素）。
    virtual IDeviceContext* finishCommandList() { return this; }
    // immediate：按数组顺序执行各 deferred 上下文本帧封包的命令。
    // GL 后端 no-op（deferred 即 immediate，命令已内联执行）。
    virtual void executeCommandLists(uint32_t /*count*/, IDeviceContext* const* /*lists*/) {}

    // ---- 渲染 Pass ----
    virtual void beginRenderPass(const RenderPassDesc& desc) = 0;
    virtual void endRenderPass() = 0;

    // ---- 管线与资源绑定 ----
    virtual void bindPipeline(PipelineStateHandle pipeline) = 0;

    // 按 GLSL uniform 名字更新数据块。
    // GL 后端：draw 时翻译为 glUniform*；
    // Vulkan 后端：攒入当前 draw 的 push constant / dynamic UBO。
    virtual void setUniform(const char* name, const UniformValue& value) = 0;

    virtual void bindVertexBuffer(BufferHandle buffer, uint32_t binding = 0) = 0;
    virtual void bindIndexBuffer(BufferHandle buffer) = 0;

    // ---- v4：绘制级常量块（原 setDrawUniforms；哑句柄参数废除）----
    // 一次绘制所需的 uniform 数据（灯光/材质/相机等）整块提交。
    // GL 后端：按约定字段名拆解为 glUniform*；
    // Vulkan 后端：追加进本上下文私有帧内环（set0 动态偏移）。
    virtual void setDrawConstants(const void* data, uint32_t size) = 0;

    // ---- 纹理绑定 ----
    // 绑定纹理到采样槽位（描述符槽 / GL 纹理单元）。
    // GL 后端：绑到 GL_TEXTURE0+slot；samplerName 非空时同步把该采样器 uniform
    //          指向 slot（GL 没有"描述符集"，采样器 unit 必须由 uniform 指定）。
    // Vulkan 后端：写入 combined image sampler 描述符集的对应 binding；
    //          samplerName 忽略（set 索引就是槽位）。
    virtual void bindTexture(TextureHandle texture, uint32_t slot = 0,
                             const char* samplerName = nullptr) = 0;

    // ---- v4：SRB 生效（一次生效整包静态资源绑定；创建见 IRenderDevice）----
    // 与逐条 bindTexture 的槽位语义一致；动态纹理（逐帧变化）仍走 bindTexture。
    virtual void setShaderBinding(ShaderBindingHandle binding) { (void)binding; }

    // ---- v4：缓冲更新进命令流 ----
    // GL：立即 glBufferSubData；VK：写进本上下文帧内 staging 并录 vkCmdCopyBuffer
    // ——不再是 host 直写（多线程录制下安全；v3 P0 根治）。
    // data 区间 [offset, offset+size) 必须 ≤ 创建时的大小。
    virtual void updateBuffer(BufferHandle buffer, const void* data,
                              uint32_t size, uint32_t offset = 0) = 0;

    // ---- v4：动态顶点/索引数据直通上下文帧内环（render pass 内安全）----
    // 数据写入本上下文私有帧内环并以偏移直接绑定为顶点/索引缓冲——无共享
    // 缓冲写入（每上下文私有；帧槽位复用由 fence 保护），生命周期 = 本帧。
    // 实例矩阵、UI/宽线展开数据等每帧动态数据走这两条；持久静态数据仍走
    // createBuffer + bindVertexBuffer/bindIndexBuffer。
    // 返回 false = 环满未绑定（该 draw 本帧跳过并告警一次）。
    virtual bool bindDynamicVertexBuffer(uint32_t binding, const void* data, uint32_t size) {
        (void)binding; (void)data; (void)size; return false;
    }
    virtual bool bindDynamicIndexBuffer(const void* data, uint32_t size) {
        (void)data; (void)size; return false;
    }

    virtual void setViewport(float x, float y, float w, float h) = 0;

    // 裁剪矩形（v2；C2 多视口用）。默认 = 整目标，后端在 C2 落地。
    virtual void setScissor(int x, int y, int w, int h) {
        (void)x; (void)y; (void)w; (void)h;
    }

    // 颜色空间写编码开关（GL：GL_FRAMEBUFFER_SRGB；VK 由附件格式驱动 → no-op）。
    // render 层不直接出现 gl*：场景 pass 默认编码（beginRenderPass 打开），
    // 宿主 UI（ImGui 保持 sRGB 字节外观）在 overlay 前关掉。
    virtual void setSrgbWrite(bool /*enabled*/) {}

    // 当前视口像素尺寸（最近一次 setViewport / beginRenderPass 的值）。
    // 屏幕空间展开类对象（宽线）据此换算像素→NDC，render 层不直接查 GL。
    virtual void viewportSize(uint32_t& w, uint32_t& h) const { w = 0; h = 0; }

    // 骨骼矩阵数组（骨骼动画，E6）。data = 连续 mat4 列主序数组。
    // GL：glUniformMatrix4fv 按 "uFinalBonesMatrices[0]" 整组上传；
    // VK：整块写入帧内 uniform 环（绑定 set0 binding1 动态偏移），
    //     着色器在 set0/binding1 声明 mat4 数组（数量固定，容量见 VulkanCommon kMaxBones）。
    // 没调用的绘制走默认零块（着色器骨骼混合以 id<0 判空，退化为原位）。
    virtual void setBoneData(const void* /*data*/, uint32_t /*size*/) {}

    // ---- v5：帧图执行（数据驱动录制；类型见 detail/FrameGraph.h）----
    // 三者只在 Build 完成的 FrameGraph 上由分发器调用：
    //   beginStep：按步开 render pass 实例（附件/load/store/首用屏障/步级 push），
    //              默认实现空 = 后端未接帧图（supportsFrameGraph 为 false）。
    //   executePackets：把包段翻译成命令。串行 = 录进当前上下文本体；
    //              VK 并行（后续阶段）= 录进 secondary。
    //   endStep：关 render pass 实例。
    virtual void beginStep(const RenderStep& step) { (void)step; }
    virtual void endStep() {}
    virtual void executePackets(const FrameGraph& graph, const DrawPacket* pkts, uint32_t count) {
        (void)graph; (void)pkts; (void)count;
    }

    // ---- v5 阶段 1b：secondary 并行翻译（VK secondary command buffer）----
    // deferred 上下文专用：beginSecondary 继承步的附件格式并开始录 secondary，
    // 随后 executePackets 录进该 secondary；primary（immediate）在自身 render pass
    // 实例内用 executeSecondary 按序拼接。GL 无 secondary 概念 → 全部 no-op。
    virtual void beginSecondary(const RenderStep& step) { (void)step; }
    virtual void endSecondary() {}
    virtual void executeSecondary(IDeviceContext* secondary) { (void)secondary; }

    // ---- 绘制 ----
    virtual void draw(uint32_t vertexCount, uint32_t firstVertex = 0) = 0;
    virtual void drawIndexed(uint32_t indexCount, uint32_t instanceCount = 1, uint32_t firstIndex = 0) = 0;

    // ---- 调试 ----
    // 插入调试标记（GL: glPushDebugGroup；Vulkan: vkCmdDebugMarkerBegin）
    // RenderDoc / Xcode GPU captures 中可见，排障时用。
    virtual void pushDebugLabel(const char* label) = 0;

    // 原生命令缓冲（第三方库如 ImGui Vulkan backend 在当前帧内渲染用）
    virtual uint64_t nativeCommandBuffer() const { return 0; }
    virtual void popDebugLabel() = 0;
};

} // namespace rhi

#endif /* IDeviceContext_h */
