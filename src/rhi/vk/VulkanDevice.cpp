//
//  VulkanDevice.cpp
//
#include "log/LogMacros.h"
#include "VulkanDevice.h"
#include "VulkanDeviceInternal.h"
#include "VulkanCommandList.h"
#include "rhi/FormatInfo.h"
#include <fstream>
#include <cstring>
#include <cstdlib>
#include <algorithm>
#include <filesystem>
#include "fs/FilePathUtil.h"
#include "VulkanShaderReflect.h"

// C1a：平台 surface 建面宏由 CMake 注入（VK_USE_PLATFORM_*）。公共头不出现
// Vk 类型；此处是全库唯一允许平台分支的位置（后端内部实现细节）。
#if defined(VK_USE_PLATFORM_WIN32_KHR)
#include <windows.h>
#include <vulkan/vulkan_win32.h>
#endif
#if defined(VK_USE_PLATFORM_METAL_EXT)
#include <vulkan/vulkan_metal.h>
#endif
#if defined(VK_USE_PLATFORM_XLIB_KHR)
#include <X11/Xlib.h>
#include <vulkan/vulkan_xlib.h>
#endif
#if defined(VK_USE_PLATFORM_XCB_KHR)
#include <xcb/xcb.h>
#include <vulkan/vulkan_xcb.h>
#endif
#if defined(VK_USE_PLATFORM_WAYLAND_KHR)
#include <wayland-client.h>
#include <vulkan/vulkan_wayland.h>
#endif

namespace rhi {

// C1a：按 NativeWindowType 推导实例扩展（宿主未提供 instanceExtensions 时）。
// 返回 false = 该窗口类型无对应平台 surface 扩展（无法自建面）。


// ---- 工具：读取 SPIR-V 文件 ----
// A4: 路径按 UTF-8 解释（Windows 上宽字符打开，中文安装路径可用）
// 深度附件格式：按支持度依次尝试

static uint32_t findMemoryType(VkPhysicalDevice pd, uint32_t typeBits, VkMemoryPropertyFlags props) {
    VkPhysicalDeviceMemoryProperties mem;
    vkGetPhysicalDeviceMemoryProperties(pd, &mem);
    for (uint32_t i = 0; i < mem.memoryTypeCount; ++i) {
        if ((typeBits & (1u << i)) && (mem.memoryTypes[i].propertyFlags & props) == props) {
            return i;
        }
    }
    return UINT32_MAX;
}

// 完整 mip 链级数（TextureDesc::mipLevels == 0 的语义）

// blit 能力（mipmap 生成依赖；可选特性，运行时探测，不支持则回退单级）

// ============================================================
// 创建 / 销毁
// ============================================================
// C1a：由 DeviceDesc 构造。早期初始化失败写入 outError 并保持 _initialized=false
//（工厂转译为 nullptr + 诊断信息）；深度失败（资源路径 VK_CHECK）仍 abort，
// V3-1 引入 Result<T> 后收口。






// C1a：surface 来源优先级 externalSurface（宿主持有，RHI 不销毁）
// → createSurface 回调（RHI 接管）→ 平台自建（RHI 接管）。







// ============================================================
// A3: Pipeline Cache 持久化
// ============================================================
// 缓存文件头校验：跨驱动/跨设备的缓存可能不兼容。规范要求驱动忽略不兼容数据，
// 但主动校验可避免验证层告警，也能在日志里说明"为什么没加速"。
// ============================================================
// 帧循环
// ============================================================
bool VulkanDevice::beginFrameInternal() {
    // V3-4：等本槽位上一次提交完成（首帧 fence 预置已信号，直接通过）
    if (!_frames.wait()) {
        // 设备丢失时 fence 会直接失败；置标志停掉后续所有 GPU 工作
        _deviceLost = true;
        ENGINE_LOG_ERROR("[VK] DEVICE LOST (fence wait); rendering stopped, "
                         "host should recreate the device");
        return false;
    }
    if (!_swapchain.acquire(_frames.current().imageAvailable, _imageIndex)) {
        return false;   // OUT_OF_DATE 等：本帧跳过，beginFrame 下一轮重建
    }
    if (!_frames.resetFence()) {
        ENGINE_LOG_ERROR("[VK] frame fence reset failed");
        return false;
    }
    return true;
}

void VulkanDevice::deferGpuWork(std::function<void(VkCommandBuffer)> fn, std::function<void()> onComplete) {
    // E2：一律排队，由下一次 beginFrame 的 drainDeferredGpuWork 批量提交。
    // 以前帧外创建（初始化阶段）是"每张纹理 submit + waitIdle 一次"，加载几十张
    // 纹理就是几十次同步往返；批量后整批只提交一次、等一次。
    _deferredGpu.push_back({std::move(fn), std::move(onComplete)});
}

void VulkanDevice::drainDeferredGpuWork() {
    if (_deferredGpu.empty()) return;

    // E2：整批录进一个临时命令缓冲，一次提交、一次等待。
    // 用独立命令缓冲是为了不动主命令缓冲（此时它可能仍处于 pending 状态）。
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool        = _commandPool;
    ai.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VK_CHECK(vkAllocateCommandBuffers(_device, &ai, &cb));
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    VK_CHECK(vkBeginCommandBuffer(cb, &bi));
    for (auto& w : _deferredGpu) {
        if (w.record) w.record(cb);
    }
    VK_CHECK(vkEndCommandBuffer(cb));
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers    = &cb;
    VK_CHECK(vkQueueSubmit(_queue, 1, &si, VK_NULL_HANDLE));
    VK_CHECK(vkQueueWaitIdle(_queue));

    // GPU 已执行完，完成回调（staging 释放等）现在安全
    for (auto& w : _deferredGpu) {
        if (w.onComplete) w.onComplete();
    }
    vkFreeCommandBuffers(_device, _commandPool, 1, &cb);

    ENGINE_LOG_INFO("[VK] upload batch: %zu item(s) in one submit", _deferredGpu.size());
    _deferredGpu.clear();
    // 句柄占位已随回调执行完毕（回调自己持有 shared_ptr），向量可以清空
    _deferredTexHandles.clear();
}

bool VulkanDevice::beginFrame() {
    drainDeferredGpuWork();   // 上一帧帧内延迟的纹理上传：现在帧外安全执行
    if (_swapchain.needsRecreate()) {
        vkDeviceWaitIdle(_device);
        destroySwapchainObjects();
        createSwapchainObjects();
        // B1：dynamic rendering 下管线不引用 renderPass/framebuffer，
        // swapchain 重建不再需要重建 PSO（原来 recreatePipelines 的唯一理由）
    }
    _frameSkipped = !beginFrameInternal();
    _frameActive  = !_frameSkipped;
    if (_frameActive) {
        // V3-0：fence 已等待 = 上一帧提交完成，此处的到期销毁安全。
        // 帧号先 flush 再递增（登记 base = 已完成的最近帧）。
        _delQueue.flush(_frameCount);
        ++_frameCount;

        // V3-2：帧内 uniform 环归零。上一帧命令已执行完（fence 已等待），
        // 现在整块复用是安全的；offset 0 留给"没调 setDrawUniforms 的绘制"。
        // 命令列表各自归零本槽位的 uniform 环并开始录制
        if (_commandList) _commandList->beginFrameSlot(_frames.index());
        _units.beginAll(_frames.index());
    }
    return _frameActive;
}

void VulkanDevice::endFrame() {
    if (!_frameActive) { _frameSkipped = false; return; }
    _frameActive = false;

    // B1：dynamic rendering 无 renderpass finalLayout，present 前手动转回 PRESENT_SRC。
    // 仅在本帧真正渲染过（布局已被转到 COLOR_ATTACHMENT）时需要；空帧已是 PRESENT。

    // V3-6：提交顺序 = 用过的工作列表（按创建顺序）→ 主列表。
    // 主列表最后执行，负责最终呈现屏障（UI 叠加也录在它上面）。
    // V3-6 / v3：提交顺序 = 本帧录过内容的录制单元（按创建顺序）→ 主列表。
    // 顺序来自 detail::CommandUnitPool，与池的扩容时机无关，也与后端无关。
    // v4：待提交缓冲由 immediate.executeCommandLists 登记（分发器 waitAll 后
    // 按任务号序调用——数组序即执行序）。串行路径无登记，只提交主列表。
    std::vector<VkCommandBuffer>& cbs = _pendingCmdBuffers;
    cbs.reserve(cbs.size() + 1);
    VkCommandBuffer cb = _commandList ? _commandList->commandBuffer() : VK_NULL_HANDLE;
    if (cb == VK_NULL_HANDLE) return;
    static_cast<VulkanCommandList*>(_commandList.get())->recordEndBarrier();   // 主列表同样补尾部屏障（UI 写入对下一帧可见）
    recordPresentBarrier(cb);
    VK_CHECK(vkEndCommandBuffer(cb));
    cbs.push_back(cb);

    // 每个 swapchain image 使用独立的 render-done semaphore：
    // presentation 完成前不能复用同一个 binary semaphore（VUID-...-00067）
    VkSemaphore renderDone = _swapchain.renderDoneSemaphore(_imageIndex);
    if (renderDone == VK_NULL_HANDLE) {
        ENGINE_LOG_ERROR("[VK] missing render-done semaphore for image %u", _imageIndex);
        return;
    }

    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = 1;
    VkSemaphore imageAvailable = _frames.current().imageAvailable;
    si.pWaitSemaphores    = &imageAvailable;
    si.pWaitDstStageMask  = &waitStage;
    si.commandBufferCount = static_cast<uint32_t>(cbs.size());
    si.pCommandBuffers    = cbs.data();
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores    = &renderDone;
    {
        const VkResult submitResult = vkQueueSubmit(_queue, 1, &si, _frames.current().fence);
        if (submitResult == VK_ERROR_DEVICE_LOST) {
            _deviceLost = true;
            ENGINE_LOG_ERROR("[VK] DEVICE LOST (queue submit); rendering stopped");
            return;
        }
        VK_CHECK(submitResult);
    }
    _pendingCmdBuffers.clear();
    _frameSubmitted = true;   // C1b：present() 消费该标志
    _frames.advance();        // 下一帧换槽位（本帧 GPU 未完成前不覆盖它）

    // ---- --dump-frame=N：第 N 帧回读整帧 PPM（渲染链路验证）----
    // 必须在 present 之前执行：此时图像仍处于 acquired 状态，布局转换合法。
    if (_desc.dumpFrame > 0) dumpFrameReadback();
    // C1b：present 由 IRenderDevice::present() 独立执行（GL 宿主 swapBuffers 与
    // VK vkQueuePresentKHR 同一入口），endFrame 只负责 submit
}

// ---- --dump-frame=N 的一次性调试设施：回读整帧导出 PPM ----
// 单帧调试路径，允许同步 vkQueueWaitIdle；与正常提交流程无关。
void VulkanDevice::dumpFrameReadback() {
    static int frameCount = 0;
    if (++frameCount != _desc.dumpFrame) return;

    vkQueueWaitIdle(_queue);   // 主提交完成；图像处于 PRESENT_SRC，仍 acquired
    VkBuffer readback = VK_NULL_HANDLE;
    VulkanMemAlloc readbackMem;   // E1：子分配 + 页持久映射
    const VkExtent2D scExtent = _swapchain.extent();
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size  = VkDeviceSize(scExtent.width) * scExtent.height * 4;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VK_CHECK(vkCreateBuffer(_device, &bci, nullptr, &readback));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(_device, readback, &req);
    readbackMem = _memAlloc.alloc(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                      | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VK_CHECK(vkBindBufferMemory(_device, readback, readbackMem.memory, readbackMem.offset));

    // 主命令缓冲已完成，可 reset 后复用录制回读
    VkCommandBuffer cb = _commandList ? _commandList->commandBuffer() : VK_NULL_HANDLE;
    if (cb == VK_NULL_HANDLE) return;
    VK_CHECK(vkResetCommandBuffer(cb, 0));
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    VK_CHECK(vkBeginCommandBuffer(cb, &bi));

    // swapchain image 布局：PRESENT_SRC → TRANSFER_SRC（拷贝）→ 回到 PRESENT_SRC
    auto imageBarrier = [&](VkImageLayout from, VkImageLayout to, VkAccessFlags srcAcc,
                            VkAccessFlags dstAcc, VkPipelineStageFlags srcStage,
                            VkPipelineStageFlags dstStage) {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask = srcAcc;
        b.dstAccessMask = dstAcc;
        b.oldLayout = from;
        b.newLayout = to;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = _swapchain.image(_imageIndex);
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cb, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
    };
    imageBarrier(VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {scExtent.width, scExtent.height, 1};
    vkCmdCopyImageToBuffer(cb, _swapchain.image(_imageIndex),
                           VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &region);
    // 拷贝后必须恢复 PRESENT_SRC，才能交给 present
    imageBarrier(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                 VK_ACCESS_TRANSFER_READ_BIT, 0,
                 VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);

    VK_CHECK(vkEndCommandBuffer(cb));
    VkSubmitInfo s2{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    s2.commandBufferCount = 1;
    s2.pCommandBuffers = &cb;
    VK_CHECK(vkQueueSubmit(_queue, 1, &s2, VK_NULL_HANDLE));
    VK_CHECK(vkQueueWaitIdle(_queue));

    // E1：页持久映射，直接取指针
    const uint8_t* px = static_cast<const uint8_t*>(readbackMem.mapped);
    uint32_t cx = scExtent.width / 2, cy = scExtent.height * 2 / 5;
    const size_t off = (static_cast<size_t>(cy) * scExtent.width + cx) * 4;
    // swapchain 格式可能是 BGRA：打印原始字节 + 两种解释
    ENGINE_LOG_INFO("[VKPROBE] center bytes = %d,%d,%d,%d (format=%d)",
                px[off], px[off+1], px[off+2], px[off+3], (int)_swapchain.format());
    std::fflush(stdout);
    {   // 导出整帧 PPM（跨平台临时目录）
        std::error_code ec;
        auto tmpDir = std::filesystem::temp_directory_path(ec);
        if (ec) tmpDir = ".";
        // A4: 保持 path 对象直接打开（临时目录可能含中文用户名，Windows ACP fopen 会失败）
        FILE* fp = engine::fs::openWrite(tmpDir / "frame_vk.ppm");
        if (fp) {
            std::fprintf(fp, "P6\n%u %u\n255\n", scExtent.width, scExtent.height);
            // B3a 完成后 3D 内容已是正立，按屏幕行序直接导出
            for (uint32_t y = 0; y < scExtent.height; ++y) {
                const uint8_t* row = px + static_cast<size_t>(y) * scExtent.width * 4;
                for (uint32_t x = 0; x < scExtent.width; ++x) {
                    const uint8_t* px4 = row + static_cast<size_t>(x) * 4;
                    const uint8_t rgb[3] = { px4[2], px4[1], px4[0] };   // BGRA → RGB 真色
                    fwrite(rgb, 1, 3, fp);
                }
            }
            fclose(fp);
        }
    }
    vkDestroyBuffer(_device, readback, nullptr);
    _memAlloc.free(readbackMem);   // E1
    std::fflush(stdout);
}

// ---- C1a/C1b：呈现独立于提交（GL 宿主 swap 与 VK present 同一入口）----
void VulkanDevice::present() {
    if (!_frameSubmitted) return;   // 帧跳过/未提交：无可呈现图像
    _frameSubmitted = false;
    VkSemaphore renderDone = _swapchain.renderDoneSemaphore(_imageIndex);
    if (!renderDone) return;
    const VkResult r = _swapchain.present(_queue, _imageIndex, renderDone);
    if (r == VK_ERROR_DEVICE_LOST) {
        _deviceLost = true;
        ENGINE_LOG_ERROR("[VK] DEVICE LOST (present); rendering stopped");
    }
}

void VulkanDevice::onResize(int width, int height) {
    // C1a：尺寸由宿主推送，保存为帧缓冲尺寸真相源（framebufferSize 返回值）
    if (width > 0 && height > 0) {
        _size.width  = static_cast<uint32_t>(width);
        _size.height = static_cast<uint32_t>(height);
    }
    // 尺寸未变则忽略（应用启动时 onWindowSizeChanged 传来的尺寸与创建时一致，
    // 若此时重建 swapchain，会销毁管线引用的 renderPass 导致绘制崩溃）
    if (width > 0 && height > 0 &&
        (static_cast<uint32_t>(width)  != _swapchain.extent().width ||
         static_cast<uint32_t>(height) != _swapchain.extent().height)) {
        _swapchain.requestRecreate();
    }
}

void VulkanDevice::waitIdle() {
    if (_device != VK_NULL_HANDLE) vkDeviceWaitIdle(_device);
}

// ============================================================
// 资源创建
// ============================================================


// ---- v2 对象级销毁（B0）----
// V3-0 DeletionQueue：摘句柄立即生效（槽位清空、id 不复用）；真销毁登记到
// _frameCount + kLagFrames，beginFrame 的 fence 等待之后批量执行——资源不再
// 被帧在飞的命令引用。析构路径 flushAll 兜底。




// ---- B4：离屏渲染目标 ----




// ---- B4：同步回读（契约 ReadbackDesc；submitOneTime 等待完成）----

// ---- B4：RT 布局屏障（命令列表在 beginRenderPass/endRenderPass 的 RT 分支调用）----



// ============================================================
// 查询 / 其他
// ============================================================
VkImageView VulkanDevice::currentColorView() const {
    return _swapchain.colorView(_imageIndex);
}

// B1：beginRenderPass 前的附件布局屏障。
// color：PRESENT_SRC（或首帧 UNDEFINED）→ COLOR_ATTACHMENT_OPTIMAL；
// depth：UNDEFINED（首帧，loadOp CLEAR 丢弃旧内容）→ DEPTH_ATTACHMENT_OPTIMAL，
// 之后保持不变，每帧补一条同布局的访问链屏障（前帧写 → 本帧读写）。
void VulkanDevice::recordBeginPassBarriers(VkCommandBuffer cb, const RenderPassDesc& desc) {
    _swapchain.recordBeginPassBarriers(cb, _imageIndex, desc.clearColor, desc.clearDepth,
                                       desc.firstDefaultTargetUse);
}


// B1：present 前把当前 image 转回 PRESENT_SRC（仅当本帧渲染过）。
// V3-0：本帧未渲染（acquire 后跳过，layout 仍 UNDEFINED，如 CHURN 压测的
// 帧外 beginFrame/endFrame 循环）也必须转换——present 要求 PRESENT_SRC。
void VulkanDevice::recordPresentBarrier(VkCommandBuffer cb) {
    _swapchain.recordPresentBarrier(cb, _imageIndex);
}

bool VulkanDevice::nativeHandles(NativeHandles& out) const {
    out.instance       = reinterpret_cast<uint64_t>(_instance);
    out.physicalDevice = reinterpret_cast<uint64_t>(_physicalDevice);
    out.device         = reinterpret_cast<uint64_t>(_device);
    out.queue          = reinterpret_cast<uint64_t>(_queue);
    out.renderPass     = 0;   // B1：dynamic rendering，无 renderpass（ImGui 走 UseDynamicRendering）
    out.queueFamily    = _queueFamily;
    out.minImageCount  = 2;
    out.imageCount     = _swapchain.imageCount();
    out.colorFormat    = static_cast<uint32_t>(_swapchain.format());
    out.depthFormat    = static_cast<uint32_t>(_swapchain.depthFormat());
    out.msaaSamples    = _swapchain.msaaSamples();
    return true;
}

IDeviceContext* VulkanDevice::immediateContext() {
    return _commandList.get();
}

// ---- v4：deferred 上下文（跟线程走）——池簿记复用 detail::CommandUnitPool ----
IDeviceContext* VulkanDevice::createContext(bool deferred) {
    if (!deferred || _deviceLost) return immediateContext();
    const int n = _units.ensure(_units.count() + 1);
    return n > 0 ? _units.at(n - 1) : immediateContext();
}

// ---- v4 SRB（轻量版）：缓存静态纹理槽；随设备存活，槽位不复用 ----
ShaderBindingHandle VulkanDevice::createShaderBinding(PipelineStateHandle pipeline,
                                                      const ShaderBindingDesc& desc) {
    (void)pipeline;   // 管线用于将来按资源签名校验（当前绑定仅纹理槽）
    std::unique_lock<std::shared_mutex> lk(_srbMutex);   // worker 惰性创建并发
    ShaderBindingRes r{};
    for (uint32_t i = 0; i < 4 && i < desc.textureCount; ++i) r.textures[i] = desc.textures[i];
    r.count = desc.textureCount > 4 ? 4 : desc.textureCount;
    _shaderBindings.push_back(r);
    ShaderBindingHandle h;
    h.id  = static_cast<uint32_t>(_shaderBindings.size());
    h.gen = 1;
    return h;
}

const TextureHandle* VulkanDevice::shaderBindingTextures(ShaderBindingHandle h, uint32_t& count) const {
    std::shared_lock<std::shared_mutex> lk(_srbMutex);   // 与惰性创建并发
    if (!h.valid() || h.id == 0 || h.id > _shaderBindings.size()) return nullptr;
    const ShaderBindingRes& r = _shaderBindings[h.id - 1];
    count = r.count;
    return r.textures;
}

void VulkanDevice::queuePendingCommandBuffer(VkCommandBuffer cb) {
    _pendingCmdBuffers.push_back(cb);
}

// ================= v5：DrawList allocator + Build 期 uniform 打包 =================

// per-slot 持久映射单 buffer（U/B/I/P 四段）。创建模式与 FrameUniformRing 相同
//（HOST_VISIBLE|HOST_COHERENT 持久映射），但全帧共享一份——替代"每命令列表每槽
// 1MB 环"。set0 复用 createFrameSet（单 buffer 双 binding 机制平移）。
void VulkanDevice::createFrameAllocator() {
    const uint32_t slots = _frames.slotCount();
    if (slots == 0) return;
    _arena.resize(slots);
    for (uint32_t s = 0; s < slots; ++s) {
        ArenaSlot& a = _arena[s];
        a.totalBytes = 2u * 1024 * 1024          // U：绘制数据块（256B × 8000 draws）
                     + 256 * 1024                // B：骨骼块（6400B × 40 个动画模型/帧）
                     + 512 * 1024                // I：实例矩阵（64B × 8000）
                     + 256 * 1024;               // P：每对象 push 段（64B × 4096）
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size        = a.totalBytes;
        bi.usage       = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
        bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vkCreateBuffer(_device, &bi, nullptr, &a.buffer) != VK_SUCCESS) {
            ENGINE_LOG_ERROR("[VK] frame arena vkCreateBuffer failed (slot %u)", s);
            a.buffer = VK_NULL_HANDLE;
            continue;
        }
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(_device, a.buffer, &req);
        a.mem = _memAlloc.alloc(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                    | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (!a.mem.valid() || !a.mem.mapped) {
            ENGINE_LOG_ERROR("[VK] frame arena memory alloc failed (slot %u)", s);
            vkDestroyBuffer(_device, a.buffer, nullptr);
            a.buffer = VK_NULL_HANDLE;
            continue;
        }
        if (vkBindBufferMemory(_device, a.buffer, a.mem.memory, a.mem.offset) != VK_SUCCESS) {
            ENGINE_LOG_ERROR("[VK] frame arena vkBindBufferMemory failed (slot %u)", s);
            _memAlloc.free(a.mem);
            a.mem = VulkanMemAlloc{};
            vkDestroyBuffer(_device, a.buffer, nullptr);
            a.buffer = VK_NULL_HANDLE;
            continue;
        }
        a.mapped = a.mem.mapped;
        if (!_descs.createFrameSet(a.buffer, s, a.frameSet)) {
            ENGINE_LOG_ERROR("[VK] frame arena set0 creation failed (slot %u)", s);
        }
        std::memset(a.mapped, 0, a.totalBytes);
    }
    if (!_arena.empty() && _arena[0].buffer != VK_NULL_HANDLE) {
        ENGINE_LOG_INFO("[VK] frame allocator: %u slot(s) x %u bytes (draw-list path ready)",
                        slots, _arena[0].totalBytes);
    }
}

// 每帧 Build 前由分发器调用：把当前槽位的映射地址 + 四区配置绑给图。
// 配置与 legacy 环语义逐项对齐：U/B 定长块（尾部清零）、零块预留、动态偏移对齐。
void VulkanDevice::bindFrameAllocator(FrameAllocator& arena) {
    const uint32_t slot = _frames.index();
    if (slot >= _arena.size() || !_arena[slot].mapped) return;
    const uint32_t uboAlign = minUboAlignment();
    FrameAllocator::RegionCfg u{}, b{}, i{}, p{};
    u.capBytes  = 2u * 1024 * 1024; u.align = uboAlign; u.zeroBytes = kDrawUniformsSize; u.blockBytes = kDrawUniformsSize;
    b.capBytes  = 256 * 1024;       b.align = uboAlign; b.zeroBytes = kBoneDataSize;    b.blockBytes = kBoneDataSize;
    i.capBytes  = 512 * 1024;       i.align = 64;       i.zeroBytes = 64;
    p.capBytes  = 256 * 1024;       p.align = 64;       p.zeroBytes = 64;
    arena.bindBacking(_arena[slot].mapped, _arena[slot].totalBytes, u, b, i, p);
}

// 名字→偏移/类型解析（setUniform 的反射表同源）。返回 false = 该管线未用此名。
bool VulkanDevice::packUniformResolve(PipelineStateHandle pipeline, const char* name,
                                     const UniformValue& value, uint32_t& outOffset,
                                     uint32_t& outSize, bool& outIsMat4) {
    if (!pipeline.valid()) return false;
    for (const auto& u : _pipelines.get(pipeline.id).uniformTable) {
        if (std::strcmp(u.name, name) != 0) continue;
        outOffset = u.offset;
        outSize   = u.size;
        outIsMat4 = u.isMat4;
        return true;
    }
    (void)value;
    return false;   // 帧图路径的管线都走反射表；未命中按"未用"处理（与 setUniform
                    // 的回退映射不同——Build 期静默跳过比写错位置安全）
}

// 步级常量写入 stepPush（128B 全块；[64,128) 由调用方语义保证不再触碰）。
bool VulkanDevice::packStepUniform(PipelineStateHandle pipeline, const char* name,
                                   const UniformValue& value, RenderStep& step) {
    uint32_t off = 0, size = 0; bool isMat4 = false;
    if (!packUniformResolve(pipeline, name, value, off, size, isMat4)) return false;
    if (off + (isMat4 ? 64u : 16u) > kPushBlockSize) return false;
    float* dst = reinterpret_cast<float*>(step.stepPush + off);
    if (isMat4) {
        std::memcpy(dst, value.data, 16 * sizeof(float));
        if (needsReversedZFix(name)) applyReversedZCorrection(dst);
    } else if (value.type == UniformValue::Type::Vec3) {
        std::memcpy(dst, value.data, 3 * sizeof(float));
        dst[3] = 1.0f;                      // 与 setUniform 的 Vec3 约定一致
    } else {
        const uint32_t n = std::min<uint32_t>(size ? size / 4 : 4, 4u);
        std::memcpy(dst, value.data, n * sizeof(float));
    }
    return true;
}

// 每对象段写入调用方的 64B 块（块内偏移 = push 绝对偏移 - 64）。
bool VulkanDevice::packDrawUniform(PipelineStateHandle pipeline, const char* name,
                                   const UniformValue& value, uint8_t (&block)[kPushObjectSize]) {
    uint32_t off = 0, size = 0; bool isMat4 = false;
    if (!packUniformResolve(pipeline, name, value, off, size, isMat4)) return false;
    if (off < kPushStepConstSize) return false;   // [0,64) 是步级常量区，emit 侧误用
    const uint32_t rel = off - kPushStepConstSize;
    if (rel + (isMat4 ? 64u : 16u) > kPushObjectSize) return false;
    float* dst = reinterpret_cast<float*>(block + rel);
    if (isMat4) {
        std::memcpy(dst, value.data, 16 * sizeof(float));
        if (needsReversedZFix(name)) applyReversedZCorrection(dst);
    } else if (value.type == UniformValue::Type::Vec3) {
        std::memcpy(dst, value.data, 3 * sizeof(float));
        dst[3] = 1.0f;
    } else {
        const uint32_t n = std::min<uint32_t>(size ? size / 4 : 4, 4u);
        std::memcpy(dst, value.data, n * sizeof(float));
    }
    return true;
}

VkCommandBuffer VulkanDevice::commandBuffer() const {
    return _commandList ? _commandList->commandBuffer() : VK_NULL_HANDLE;
}

// v3：单元工厂 —— 设备只回答"怎么建一条可独立录制的列表"。
// 数量管理、帧开始通知、提交顺序、延迟回收都在 detail::CommandUnitPool 里，
// 与将来的 Metal / D3D12 共用同一份簿记（新增后端不必再写一遍）。
IDeviceContext* VulkanDevice::createUnitList() {
    auto list = std::make_unique<VulkanCommandList>(this, /*deferred*/true);
    if (!list->initCommandBuffers(_frames.slotCount())) {
        ENGINE_LOG_WARN_ONCE("[VK] record unit init failed; falling back to inline recording");
        return nullptr;
    }
    VulkanCommandList* raw = list.release();
    // 若本帧已 begin（池扩容发生在帧中途），补一次 beginFrameSlot：
    // 否则本帧录制会拿到"未 begin"的命令缓冲（VUID-vkCmd*-commandBuffer-recording）
    if (_frameActive) raw->beginFrameSlot(_frames.index());
    return raw;
}

void VulkanDevice::setupUnitPool() {
    _units.setFactory([this] { return createUnitList(); });
}




// V3-3：管线创建/缓存交给 VulkanPipelines；设备只保留句柄表
PipelineStateHandle VulkanDevice::createPipelineState(const GraphicsPipelineDesc& desc) {
    if (_deviceLost) return {};
    std::lock_guard<std::recursive_mutex> lk(_createMutex);   // 首帧可能由录制线程惰性创建
    VulkanPipelineRes res;
    if (!_pipes.create(desc, res)) {
        return {};
    }
    RhiHandle base = _pipelines.alloc(std::move(res));
    PipelineStateHandle h; h.id = base.id; h.gen = base.gen;
    return h;
}

// V3-3：描述符/绑定资源统一交给 VulkanDescriptors（布局、池、帧 uniform 环）





uint64_t VulkanDevice::nativeBuffer(BufferHandle h) const {
    return _buffers.alive(h) ? reinterpret_cast<uint64_t>(_buffers.get(h.id).buffer) : 0;
}
uint64_t VulkanDevice::nativeTexture(TextureHandle h) const {
    return _textures.alive(h) ? reinterpret_cast<uint64_t>(_textures.get(h.id).image) : 0;
}
uint64_t VulkanDevice::nativePipeline(PipelineStateHandle h) const {
    return _pipelines.alive(h) ? reinterpret_cast<uint64_t>(_pipelines.get(h.id).pipeline) : 0;
}

// V3-1：句柄有效性（id 范围 + gen 代际校验）
bool VulkanDevice::alive(BufferHandle h)   const { return _buffers.alive(h); }
bool VulkanDevice::alive(TextureHandle h)  const { return _textures.alive(h); }
bool VulkanDevice::alive(PipelineStateHandle h) const { return _pipelines.alive(h); }

DeviceInfo VulkanDevice::info() const {
    DeviceInfo di;
    di.backend     = Backend::Vulkan;
    di.backendName = "Vulkan (MoltenVK)";
    di.adapterName = _adapterName;
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(_physicalDevice, &props);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "Vulkan %u.%u.%u",
                  VK_VERSION_MAJOR(props.apiVersion),
                  VK_VERSION_MINOR(props.apiVersion),
                  VK_VERSION_PATCH(props.apiVersion));
    di.apiVersion = buf;
    return di;
}

DeviceCapabilities VulkanDevice::capabilities() const {
    DeviceCapabilities caps;
    caps.maxTexture2D           = _caps.props.limits.maxImageDimension2D;
    caps.maxPushConstantSize    = _caps.props.limits.maxPushConstantsSize;
    caps.maxUniformBufferRange  = _caps.props.limits.maxUniformBufferRange;
    caps.maxSampledImagesPerSet = _caps.props.limits.maxDescriptorSetSampledImages;
    for (uint32_t i = 0; i < _caps.memory.memoryHeapCount; ++i) {
        const auto& h = _caps.memory.memoryHeaps[i];
        if (h.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) caps.deviceMemoryBytes += h.size;
    }
    caps.dynamicRendering   = _caps.hasDynamicRendering;
    caps.synchronization2   = _caps.hasSynchronization2;
    caps.timelineSemaphore  = _caps.hasTimelineSemaphore;
    caps.descriptorIndexing = _caps.hasDescriptorIndexing;
    caps.memoryBudget       = _caps.hasMemoryBudget;
    caps.wideLines          = _caps.features.wideLines == VK_TRUE;
    caps.geometryShader     = _caps.features.geometryShader == VK_TRUE;
    caps.samplerAnisotropy  = _caps.features.samplerAnisotropy == VK_TRUE;
    for (const auto& f : _caps.surfaceFormats) {
        if (f.format == VK_FORMAT_B8G8R8A8_SRGB || f.format == VK_FORMAT_R8G8B8A8_SRGB) {
            caps.sRGBSwapchain = true;
            break;
        }
    }

    // v3：录制模型（上层据此决定拆批，不再判断 backend()）。
    // 并行录制上限 = 可用的 CPU 线程数 - 1（主线程负责提交与等待），封顶 8：
    // 每条录制单元自带一套帧内数据环，上限太高会白占显存。
    uint32_t hw = std::thread::hardware_concurrency();
    if (hw == 0) hw = 2;
    caps.maxParallelRecordings = (hw > 1) ? (hw - 1) : 1;
    if (caps.maxParallelRecordings > 8) caps.maxParallelRecordings = 8;
    caps.framesInFlight        = _frames.slotCount();
    caps.deferredSubmit        = true;   // 录制只写缓冲，endFrame 单次提交

    {   // 颜色附件最大采样数（framebufferColorSampleCounts 最高置位）
        const VkSampleCountFlags sc = _caps.props.limits.framebufferColorSampleCounts;
        for (uint32_t s = 64u; s >= 1u; s >>= 1)
            if (sc & s) { caps.maxColorSamples = s; break; }
    }

    caps.details = _caps.toCapabilities();
    caps.details.push_back({"验证层", _validationEnabled ? "enabled" : "disabled"});
    caps.details.push_back({"debug_utils", _debugUtilsEnabled ? "enabled" : "disabled"});
    if (_pipes.cacheActive()) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "%s, 启动时 %zu B",
                      _pipes.cacheFromDisk() ? "loaded" : "new",
                      _pipes.cacheBytes());
        caps.details.push_back({"pipeline cache", buf});
    } else {
        caps.details.push_back({"pipeline cache", "disabled"});
    }
    return caps;
}

} // namespace rhi
