//
//  VulkanCommandList.cpp
//
#include "log/LogMacros.h"
#include "VulkanCommandList.h"
#include "VulkanDevice.h"
#include "../FormatInfo.h"
#include <thread>

namespace rhi {

VulkanCommandList::VulkanCommandList(VulkanDevice* device, bool deferred)
    : _device(device)
    , _deferred(deferred) {
}

VulkanCommandList::~VulkanCommandList() {
    for (auto& r : _rings) r.shutdown();
    _rings.clear();
    // 命令缓冲随命令池一起销毁（池是这条列表私有的）
    if (_pool != VK_NULL_HANDLE) {
        vkDestroyCommandPool(_device->vkDeviceHandle(), _pool, nullptr);
        _pool = VK_NULL_HANDLE;
    }
    _cmdBuffers.clear();
}

bool VulkanCommandList::initCommandBuffers(uint32_t slots) {
    if (slots < 1) slots = 1;

    // 每条列表一个私有命令池（多线程录制要求：同一个池不能跨线程并发录制）
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.queueFamilyIndex = _device->queueFamily();
    pci.flags            = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    if (vkCreateCommandPool(_device->vkDeviceHandle(), &pci, nullptr, &_pool) != VK_SUCCESS) {
        ENGINE_LOG_ERROR("[VK] command list pool create failed");
        _pool = VK_NULL_HANDLE;
        return false;
    }

    _cmdBuffers.resize(slots, VK_NULL_HANDLE);
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool        = _pool;
    ai.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = slots;
    if (vkAllocateCommandBuffers(_device->vkDeviceHandle(), &ai, _cmdBuffers.data()) != VK_SUCCESS) {
        ENGINE_LOG_ERROR("[VK] command list buffers alloc failed");
        _cmdBuffers.clear();
        return false;
    }

    // v5 阶段 1b：secondary 池（每槽 kSecondaryPerSlot 个，level=SECONDARY）。
    // 同一私有池里与 primary 共存（不同 level 允许同一池分配）。
    _secondaryCmdBuffers.resize(slots * kSecondaryPerSlot, VK_NULL_HANDLE);
    _secondaryUsed.assign(slots, 0);
    {
        VkCommandBufferAllocateInfo sai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        sai.commandPool        = _pool;
        sai.level              = VK_COMMAND_BUFFER_LEVEL_SECONDARY;
        sai.commandBufferCount = slots * kSecondaryPerSlot;
        if (vkAllocateCommandBuffers(_device->vkDeviceHandle(), &sai, _secondaryCmdBuffers.data())
            != VK_SUCCESS) {
            ENGINE_LOG_ERROR("[VK] command list secondary buffers alloc failed");
            _secondaryCmdBuffers.clear();
        }
    }

    // V3-14：每槽位一条 uniform 环 + 一个指向它的 set0
    _rings.resize(slots);
    _frameSets.assign(slots, VK_NULL_HANDLE);
    for (uint32_t i = 0; i < slots; ++i) {
        if (!_rings[i].init(_device->vkDeviceHandle(), _device->memAllocator(),
                            1024u * 1024u, _device->minUboAlignment())) {
            ENGINE_LOG_ERROR("[VK] command list uniform ring init failed (slot %u)", i);
            return false;
        }
        if (!_device->createFrameSet(_rings[i].buffer(), i, _frameSets[i])) {
            ENGINE_LOG_ERROR("[VK] command list frame set init failed (slot %u)", i);
            return false;
        }
    }
    return true;
}

// 调试期检查：一条命令列表同时只能被一个线程录制（多线程录制 = 每线程一条列表）
void VulkanCommandList::claimThread() {
#ifndef NDEBUG
    const std::thread::id me = std::this_thread::get_id();
    if (!_ownerSet) {
        _ownerThread = me;
        _ownerSet = true;
    } else if (_ownerThread != me) {
        ENGINE_LOG_ERROR("[VK] command list used from two threads (list is single-threaded)");
    }
#endif
}

// V3-12：本 Pass 实际附件格式（beginRenderPass 时算一次，bindPipeline 比对）
void VulkanCommandList::recordPassFormats(bool hasColor, Format colorFormat,
                                      bool hasDepth, Format depthFormat, uint32_t samples) {
    _passHasColor    = hasColor;
    _passColorFormat = colorFormat;
    _passHasDepth    = hasDepth;
    _passDepthFormat = depthFormat;
    _passSamples     = samples;
    _formatMismatch  = false;
}

void VulkanCommandList::beginFrameSlot(uint32_t slot) {
    if (slot >= _cmdBuffers.size()) return;
    _slot = slot;
    _used = false;
    if (vkResetCommandBuffer(_cmdBuffers[slot], 0) != VK_SUCCESS) return;
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};

    if (vkBeginCommandBuffer(_cmdBuffers[slot], &bi) != VK_SUCCESS) {
        ENGINE_LOG_ERROR("[VK] command list begin failed (slot %u)", slot);
        return;
    }
    // 绑定状态按帧归零：新命令缓冲里旧绑定不再有效
    for (uint32_t i = 0; i < kMaxTexSlots; ++i) _texSlots[i] = TextureHandle{};
    _ownerSet = false;
    // 帧内 uniform 环归零，offset 0 预留零块（没调 setDrawUniforms 的绘制用它）
    detail::FrameUniformRing& ring = _rings[slot];
    ring.reset();
    static const uint8_t kZeros[kDrawUniformsSize] = {};
    const uint32_t zeroOff = ring.alloc(kZeros, kDrawUniformsSize);
    _uniformOffset = (zeroOff == UINT32_MAX) ? 0 : zeroOff;
    // E6：骨骼块零块（set0/binding1 动态 UBO；没调 setBoneData 的绘制指这里，
    // 着色器骨骼混合以 id<0 判空，全零矩阵 × 权重 0 = 原位）
    static const uint8_t kZeroBones[kBoneDataSize] = {};
    const uint32_t boneZeroOff = ring.alloc(kZeroBones, kBoneDataSize);
    _boneOffset = (boneZeroOff == UINT32_MAX) ? 0 : boneZeroOff;
    for (auto& s : _lastSets) s = VK_NULL_HANDLE;
    _lastOffset     = UINT32_MAX;
    _lastBoneOffset = UINT32_MAX;
    _pushDirty   = false;
    _curPipeline = PipelineStateHandle{};
    _defaultTargetUsed = false;   // v5：帧图首用判定归零
    if (slot < _secondaryUsed.size()) _secondaryUsed[slot] = 0;   // v5 阶段 1b：本槽 secondary 池归零
    _activeSecondary = VK_NULL_HANDLE;
    _secondaryContents = false;
}

void VulkanCommandList::beginRenderPass(const RenderPassDesc& desc) {
    _used = true;
    // B4：离屏 RenderTarget 分支（dynamic rendering 附件来自 RT 资源）
    if (desc.renderTarget.valid()) {
        const VulkanRenderTargetRes& rt = _device->renderTargetRes(desc.renderTarget);
        // V3-18：纯深度目标没有颜色纹理，只要有深度附件就是合法目标
        const bool hasAnyAttachment = rt.colorTex.valid() || rt.depthTex.valid() || rt.depthView;
        if (!rt.alive || !hasAnyAttachment) {
            ENGINE_LOG_WARN_ONCE("[VK] beginRenderPass: dead/invalid render target");
            return;
        }
        const VkExtent2D extent{rt.width, rt.height};

        // V3-17：纯深度目标（阴影贴图）没有颜色附件
        const bool hasColor = rt.hasColor && rt.colorTex.valid();
        const VkImageView depthView = rt.depthTex.valid()
                                          ? _device->textureRes(rt.depthTex).view
                                          : rt.depthView;

        // V3-22：MSAA RT——渲染进多采样附件，resolve 到单采样 colorTex。
        // storeOp=DONT_CARE 的前提：该 RT 每帧只进一个 render pass 实例
        //（当前所有 RT samples=1，无 MSAA 实例）。将来若有跨 pass 复用的
        // MSAA RT，必须像 swapchain 分支一样 STORE，否则第二 pass 的 LOAD 未定义。
        const bool msaaRt = (rt.samples > 1 && rt.msaaColorView != VK_NULL_HANDLE);
        VkRenderingAttachmentInfo colorAtt{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        if (hasColor) {
            colorAtt.imageView   = msaaRt ? rt.msaaColorView : _device->textureRes(rt.colorTex).view;
            colorAtt.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            colorAtt.loadOp      = desc.clearColor ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
            colorAtt.storeOp     = msaaRt ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;
            if (msaaRt) {
                colorAtt.resolveMode        = VK_RESOLVE_MODE_AVERAGE_BIT;
                colorAtt.resolveImageView   = _device->textureRes(rt.colorTex).view;
                colorAtt.resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            }
            colorAtt.clearValue.color = {{ desc.clearColorValue[0], desc.clearColorValue[1],
                                           desc.clearColorValue[2], desc.clearColorValue[3] }};
        }

        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea.offset = {0, 0};
        ri.renderArea.extent = extent;
        ri.layerCount        = 1;
        ri.colorAttachmentCount = hasColor ? 1u : 0u;
        ri.pColorAttachments    = hasColor ? &colorAtt : nullptr;
        // v5 阶段 1b：本步经 secondary 提供内容时声明（与直接录制互斥）
        ri.flags = _secondaryContents ? VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT : 0u;

        VkRenderingAttachmentInfo depthAtt{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        if (depthView) {
            depthAtt.imageView   = depthView;
            // 1.0 布局（DEPTH_ATTACHMENT_OPTIMAL 需 1.2 扩展，见 recordRenderTargetBeginBarriers）
            depthAtt.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            depthAtt.loadOp      = desc.clearDepth ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
            // 可采样深度（阴影贴图）必须保留内容，其余 RT 深度用完即弃
            depthAtt.storeOp     = rt.depthTex.valid() ? VK_ATTACHMENT_STORE_OP_STORE
                                                       : VK_ATTACHMENT_STORE_OP_DONT_CARE;
            // B3b：VK 后端深度语义反转，清屏值固定 0（最远），与 swapchain 路径一致
            depthAtt.clearValue.depthStencil = {0.0f, 0};
            ri.pDepthAttachment = &depthAtt;
        }

        _device->recordRenderTargetBeginBarriers(commandBuffer(), desc.renderTarget);
        _device->beginRenderingFn()(commandBuffer(), &ri);
        _inRenderPass    = true;
        _curRenderTarget = desc.renderTarget;
        recordPassFormats(hasColor, rt.colorFormat,
                          depthView != VK_NULL_HANDLE, rt.depthFormat, rt.samples);

        // 与 swapchain 路径相同的负高度 viewport（B3a）+ scissor
        setViewport(0, static_cast<float>(extent.height),
                    static_cast<float>(extent.width), -static_cast<float>(extent.height));
        VkRect2D scissor{{0, 0}, extent};
        vkCmdSetScissor(commandBuffer(), 0, 1, &scissor);
        return;
    }

    // 没有离屏目标 = 默认帧缓冲（swapchain）。离屏目标由上面的分支处理。
    _curRenderTarget = RenderTargetHandle{};

    // B1：Dynamic Rendering —— vkCmdBeginRendering 取代 VkRenderPass/framebuffer。
    // loadOp 按 desc 决定（CLEAR/LOAD），store 恒 STORE（颜色）/DONT_CARE（深度）。
    // 附件布局转换由 device 布局跟踪屏障完成（recordBeginPassBarriers）。
    const VkExtent2D extent = _device->swapchainExtent();

    // V3-15：主帧缓冲 MSAA——渲染进多采样附件，resolve 回交换链图
    const uint32_t msaaSamples = _device->msaaSamples();
    const bool msaa = (msaaSamples > 1);

    VkRenderingAttachmentInfo colorAtt{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    colorAtt.imageView   = msaa ? _device->msaaColorView() : _device->currentColorView();
    colorAtt.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    colorAtt.loadOp      = desc.clearColor ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
    // P0：默认帧缓冲每帧被多个 render pass 实例打开（清屏/各绘制段/天空/透明/
    // UI，串行与拆批同样如此）。MSAA 时后续实例 LOAD 的正是这个多采样附件——
    // DONT_CARE 会让第二段起读到未定义内容（桌面 IMR 常"碰巧还在"，TBDR 上
    // 整段背景丢失）。与非 MSAA 路径同价（那边本来就每段 STORE）；末段冗余
    // store 待 secondary cmd buffer 单实例化后消除。
    colorAtt.storeOp     = VK_ATTACHMENT_STORE_OP_STORE;
    colorAtt.clearValue.color = {{ desc.clearColorValue[0], desc.clearColorValue[1],
                                   desc.clearColorValue[2], desc.clearColorValue[3] }};
    if (msaa) {
        colorAtt.resolveMode        = VK_RESOLVE_MODE_AVERAGE_BIT;
        colorAtt.resolveImageView   = _device->currentColorView();
        colorAtt.resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    }

    VkRenderingAttachmentInfo depthAtt{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    depthAtt.imageView   = msaa ? _device->msaaDepthView() : _device->depthImageView();
    depthAtt.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    depthAtt.loadOp      = desc.clearDepth ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
    // 多线程录制拆批：深度必须 STORE，后续批次的 LOAD 才能拿到连续深度
    depthAtt.storeOp     = VK_ATTACHMENT_STORE_OP_STORE;
    // B3b Reversed-Z：VK 后端深度语义反转（1=近平面 / 0=远平面），清屏值固定 0（最远）。
    // GL 路径的 desc.depthClearValue=1 约定在此后端内转换，调用方无需感知。
    depthAtt.clearValue.depthStencil = {0.0f, 0};

    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea.offset = {0, 0};
    ri.renderArea.extent = extent;
    ri.layerCount        = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments    = &colorAtt;
    ri.pDepthAttachment     = &depthAtt;
    // 多线程拆批用多个独立 primary 列表（各自独立 dynamic rendering），不 execute secondary
    // v5 阶段 1b：帧图路径的拆批改走 secondary——本步声明 secondary 内容
    ri.flags = _secondaryContents ? VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT : 0u;

    _device->recordBeginPassBarriers(commandBuffer(), desc);
    if (msaa) _device->recordMsaaBeginBarriers(commandBuffer());
    _device->beginRenderingFn()(commandBuffer(), &ri);
    _inRenderPass = true;
    {
        // 默认帧缓冲：把交换链的 VkFormat 反查回 RHI 的 Format 再比对
        Format colorF = Format::BGRA8_SRGB;
        Format depthF = Format::Depth32F;
        FormatInfo::fromVkFormat(static_cast<uint32_t>(_device->swapchainFormat()), colorF);
        FormatInfo::fromVkFormat(static_cast<uint32_t>(_device->depthFormat()), depthF);
        recordPassFormats(true, colorF, true, depthF, msaaSamples);
    }

    // 动态 viewport/scissor（desc 未指定时用 swapchain 尺寸）
    uint32_t w = desc.viewportWidth  ? desc.viewportWidth  : extent.width;
    uint32_t h = desc.viewportHeight ? desc.viewportHeight : extent.height;
    // B3a：负高度 viewport——网格按 GL 约定（NDC y 向上）提交，Vulkan NDC y 向下，
    // 负高度视口把投屏上下翻转，3D 内容不再相对 UI 倒置（origin.y=高、height=-高）。
    // 负高度需要 maintenance1（Vulkan 1.1 起为核心）；镜像同时翻转屏幕绕序，
    // 管线侧配套 frontFace=CLOCKWISE（见 VulkanDevice::createPipeline）。
    // ImGui 自设正高度 viewport + 自带投影（动态状态逐命令生效），互不影响。
    setViewport(0, static_cast<float>(h), static_cast<float>(w), -static_cast<float>(h));
    VkRect2D scissor{{0, 0}, {w, h}};
    vkCmdSetScissor(commandBuffer(), 0, 1, &scissor);
}

void VulkanCommandList::endRenderPass() {
    if (!_inRenderPass) return;
    // B4：离屏 RT 收尾 → 颜色附件转回 SHADER_READ_ONLY（采样/回读就绪）
    // V3-0：屏障必须记录在 vkCmdEndRendering 之后——rendering 实例内禁止
    // 图像布局转换（验证层 6 条 error 的来源），实例外记录即合法
    const bool hadRT = _curRenderTarget.valid();
    _device->endRenderingFn()(commandBuffer());
    if (hadRT) {
        _device->recordRenderTargetEndBarriers(commandBuffer(), _curRenderTarget);
        _curRenderTarget = RenderTargetHandle{};
    }
    _inRenderPass = false;
}

void VulkanCommandList::bindPipeline(PipelineStateHandle pipeline) {
    if (!pipeline.valid()) return;
    _used = true;
    _curPipeline = pipeline;
    // V3-12：管线声明的附件格式必须与本 Pass 实际附件一致，否则本 Pass 不画
    {
        const VulkanPipelineRes& pr = _device->pipelineRes(pipeline);
        const bool depthOk = !_passHasDepth || pr.depthFormat == _passDepthFormat;
        const bool samplesOk = pr.samples == _passSamples;
        // 颜色附件数必须与 Pass 一致：纯深度 Pass 只能接纯深度管线
        const bool colorOk = _passHasColor ? (pr.colorCount >= 1 && pr.colorFormat == _passColorFormat)
                                           : (pr.colorCount == 0);
        if (!colorOk || !depthOk || !samplesOk) {
            _formatMismatch = true;
            ENGINE_LOG_ERROR("[VK] pass attachment mismatch: pipeline(color=%u/%d depth=%d samples=%u) "
                             "vs pass(color=%d/%d depth=%d/%d samples=%u) — draws skipped",
                             pr.colorCount, static_cast<int>(pr.colorFormat),
                             static_cast<int>(pr.depthFormat), pr.samples,
                             _passHasColor ? 1 : 0, static_cast<int>(_passColorFormat),
                             _passHasDepth ? 1 : 0, static_cast<int>(_passDepthFormat),
                             _passSamples);
        } else {
            _formatMismatch = false;
        }
    }
    // 关键：真正绑定管线命令（漏掉此调用时 encoder 无绑定管线，
    // draw 编码时 getGraphicsPipeline() 返回 null 直接崩溃）
    vkCmdBindPipeline(commandBuffer(),
                      VK_PIPELINE_BIND_POINT_GRAPHICS,
                      _device->pipelineRes(pipeline).pipeline);
    const VulkanPipelineRes& p = _device->pipelineRes(pipeline);
    std::memcpy(_pushData, p.pushConstants, sizeof(_pushData));   // 以管线初始值打底
    _pushDirty = true;
}

// ---- B3b：Reversed-Z 修正本体已移至 VulkanCommon.h（v5：Build 期 pack 共用）----

void VulkanCommandList::setUniform(const char* name, const UniformValue& value) {
    // B6：优先查当前管线的反射表（创建期从 SPIR-V 反射出 名字→偏移/类型）。
    // 命中即写，不再依赖字符串→偏移硬编码（漏配即静默丢失的坑由此消灭）。
    if (_curPipeline.valid()) {
        const auto& table = _device->pipelineRes(_curPipeline).uniformTable;
        for (const auto& u : table) {
            if (std::strcmp(u.name, name) != 0) continue;
            float* dst = _pushData + u.offset / sizeof(float);
            if (u.isMat4) {
                std::memcpy(dst, value.data, 16 * sizeof(float));
                // Reversed-Z 修正只作用于投影类矩阵（uProjMat 天空盒/uMatrixMVP/
                // uViewProj）；纯视图矩阵（uViewMat）不做。判别 = 名字含 "Proj"
                // 或 "MVP"——与旧回退映射一致（B6 反射表曾漏掉后者，宽线是
                // 唯一用 uMatrixMVP 且开深度测试的管线，z 域错乱被裁剪/遮挡）
                if (std::strstr(name, "Proj") != nullptr
                    || std::strstr(name, "MVP") != nullptr) {
                    applyReversedZCorrection(dst);
                }
            } else if (value.type == UniformValue::Type::Vec3) {
                // 与旧 uColor 语义一致：Vec3 写入补 alpha=1
                std::memcpy(dst, value.data, 3 * sizeof(float));
                dst[3] = 1.0f;
            } else {
                const uint32_t n = std::min<uint32_t>(u.size / sizeof(float), 4u);
                std::memcpy(dst, value.data, n * sizeof(float));
            }
            _pushDirty = true;
            return;
        }
    }

    // ---- 回退：反射表为空时走旧约定映射（保底，勿删） ----
    if (std::strcmp(name, "uViewMat") == 0) {
        // 天空盒视图矩阵（offset 0）：不做 Reversed-Z 修正，见 applyReversedZCorrection 注释
        std::memcpy(_pushData + kPushMvpOffset / sizeof(float), value.data, 16 * sizeof(float));
        _pushDirty = true;
    } else if (std::strcmp(name, "uMatrixMVP") == 0 || std::strcmp(name, "uViewProj") == 0) {
        std::memcpy(_pushData + kPushMvpOffset / sizeof(float), value.data, 16 * sizeof(float));
        applyReversedZCorrection(_pushData + kPushMvpOffset / sizeof(float));
        _pushDirty = true;
    } else if (std::strcmp(name, "uProjMat") == 0) {
        // 天空盒：第二个 mat4 在 push 区 offset 64（含投影矩阵 → 同样修正深度映射）
        std::memcpy(_pushData + 64 / sizeof(float), value.data, 16 * sizeof(float));
        applyReversedZCorrection(_pushData + 64 / sizeof(float));
        _pushDirty = true;
    } else if (std::strcmp(name, "uClipPlane") == 0 || std::strcmp(name, "uPickColor") == 0) {
        // D7 剖切平面 / D2 拾取色：vec4 放在 offset 64（与天空盒 uProjMat 同区，但管线不同）
        std::memcpy(_pushData + 64 / sizeof(float), value.data, 4 * sizeof(float));
        _pushDirty = true;
    } else if (std::strcmp(name, "uColor") == 0) {
        float rgba[4] = { value.data[0], value.data[1], value.data[2], 1.0f };
        std::memcpy(_pushData + kPushColorOffset / sizeof(float), rgba, 4 * sizeof(float));
        _pushDirty = true;
    } else if (std::strcmp(name, "uTex") == 0) {
        // GL 采样器 uniform 编号；VK 走 bindTexture 槽位，忽略
    } else {
        // B6：反射表已命中的名字不会走到这里；未命中且表为空（无 PC 着色器）
        // 或反射缺名时提示一次（不再吞掉所有未知名）
        static const char* lastName = nullptr;
        if (lastName != name) {
            ENGINE_LOG_WARN_ONCE("[VK] unknown uniform '%s' (ignored)", name);
            lastName = name;
        }
    }
}

// ---- v4：缓冲更新进命令流（staging 复用帧内环：宿主写环 + vkCmdCopyBuffer）----
// 环缓冲需 TRANSFER_SRC（见 FrameUniformRing）；dst 建缓冲时已含 TRANSFER_DST。
// 帧槽位重置后环复用安全（beginFrame 已等 fence，同 uniform 环生命周期）。
void VulkanCommandList::updateBuffer(BufferHandle buffer, const void* data,
                                     uint32_t size, uint32_t offset) {
    if (!data || size == 0) return;
    claimThread();
    _used = true;
    if (offset + size > _device->bufferSize(buffer)) return;   // 越界保护（同旧 host 直写）
    detail::FrameUniformRing& ring = _rings[_slot];
    const uint32_t srcOff = ring.alloc(data, size);
    if (srcOff == UINT32_MAX) {
        ENGINE_LOG_WARN_ONCE("[VK] updateBuffer: staging ring full; update skipped");
        return;
    }
    VkBufferCopy c{};
    c.srcOffset = srcOff;
    c.dstOffset = offset;
    c.size      = size;
    vkCmdCopyBuffer(commandBuffer(), ring.buffer(), _device->bufferVk(buffer), 1, &c);
}

// ---- v4：动态顶点数据直通帧内环（pass 内安全；Diligent 动态堆同款模式）----
bool VulkanCommandList::bindDynamicVertexBuffer(uint32_t binding, const void* data, uint32_t size) {
    if (!data || size == 0) return false;
    claimThread();
    _used = true;
    detail::FrameUniformRing& ring = _rings[_slot];
    const uint32_t off = ring.alloc(data, size);
    if (off == UINT32_MAX) {
        ENGINE_LOG_WARN_ONCE("[VK] dynamic vertex ring full; bind skipped");
        return false;
    }
    VkBuffer vb = ring.buffer();
    VkDeviceSize o = off;
    vkCmdBindVertexBuffers(commandBuffer(), binding, 1, &vb, &o);
    return true;
}

// ---- v4：动态索引数据直通帧内环 ----
bool VulkanCommandList::bindDynamicIndexBuffer(const void* data, uint32_t size) {
    if (!data || size == 0) return false;
    claimThread();
    _used = true;
    detail::FrameUniformRing& ring = _rings[_slot];
    const uint32_t off = ring.alloc(data, size);
    if (off == UINT32_MAX) {
        ENGINE_LOG_WARN_ONCE("[VK] dynamic index ring full; bind skipped");
        return false;
    }
    vkCmdBindIndexBuffer(commandBuffer(), ring.buffer(), off, VK_INDEX_TYPE_UINT32);
    return true;
}

// ---- v4：deferred 收包（recordEndBarrier + vkEndCommandBuffer）----
IDeviceContext* VulkanCommandList::finishCommandList() {
    recordEndBarrier();
    vkEndCommandBuffer(commandBuffer());
    return this;
}

// ---- v4：immediate 收编 deferred 命令缓冲（登记进设备待提交数组）----
// 数组序 = RenderSystem 分发器传入的任务号序 = 执行序。
void VulkanCommandList::executeCommandLists(uint32_t count, IDeviceContext* const* lists) {
    for (uint32_t i = 0; i < count; ++i) {
        if (!lists[i]) continue;
        auto* vl = static_cast<VulkanCommandList*>(lists[i]);
        _device->queuePendingCommandBuffer(vl->commandBuffer());
    }
}

// ---- v4：SRB 生效（轻量版：把绑定的静态纹理槽写进本上下文槽表）----
void VulkanCommandList::setShaderBinding(ShaderBindingHandle binding) {
    claimThread();
    _boundBinding = binding;
    if (!binding.valid()) return;
    uint32_t cnt = 0;
    const TextureHandle* tex = _device->shaderBindingTextures(binding, cnt);
    if (!tex) return;
    const uint32_t slots = _device->texSlotCount();
    for (uint32_t i = 0; i < slots; ++i)
        _texSlots[i] = (i < cnt) ? tex[i] : TextureHandle{};
}

void VulkanCommandList::bindVertexBuffer(BufferHandle buffer, uint32_t binding) {
    if (!buffer.valid()) return;
    if (binding == 0) _curVertexBuffer = buffer;
    VkBuffer vb = _device->bufferRes(buffer).buffer;
    VkDeviceSize offset = 0;
    vkCmdBindVertexBuffers(commandBuffer(), binding, 1, &vb, &offset);
}

void VulkanCommandList::bindIndexBuffer(BufferHandle buffer) {
    if (!buffer.valid()) return;
    _curIndexBuffer = buffer;
    vkCmdBindIndexBuffer(commandBuffer(), _device->bufferRes(buffer).buffer,
                         0, VK_INDEX_TYPE_UINT32);
}

void VulkanCommandList::bindTexture(TextureHandle texture, uint32_t slot, const char* /*samplerName*/) {
    claimThread();
    // V3-2：只记录槽位。纹理在创建期已写好自己的描述符集（sampler + view 不变），
    // draw 时直接绑 set1..4 —— 这里不再 vkUpdateDescriptorSets。
    if (!texture.valid() || slot >= _device->texSlotCount()) return;
    _texSlots[slot] = texture;
}

void VulkanCommandList::setDrawConstants(const void* data, uint32_t size) {
    _used = true;
    claimThread();
    // V3-2：数据追加进帧内 uniform 环（256B 对齐），draw 时作为 set0 的动态偏移。
    // block 句柄不再承载 GPU 数据（GL 后端本来就是哑句柄）。
    if (!data || size == 0) return;

    // 尾部清零：块尾可能残留上一块的数据，着色器读到的必须是确定值
    static thread_local uint8_t block[kDrawUniformsSize];
    const uint32_t n = size < kDrawUniformsSize ? size : kDrawUniformsSize;
    std::memcpy(block, data, n);
    if (n < kDrawUniformsSize) std::memset(block + n, 0, kDrawUniformsSize - n);

    detail::FrameUniformRing& ring = _rings[_slot];
    uint32_t off = ring.alloc(block, kDrawUniformsSize);
    if (off == UINT32_MAX) {
        // 环满：扩容并重写本槽位的 set0（buffer 换了）
        if (!ring.grow(ring.capacity() * 2) ||
            !_device->createFrameSet(ring.buffer(), _slot, _frameSets[_slot])) {
            ENGINE_LOG_ERROR("[VK] draw uniform ring grow failed; draw uses stale block");
            return;
        }
        off = ring.alloc(block, kDrawUniformsSize);
    }
    if (off != UINT32_MAX) _uniformOffset = off;
}

// E6 骨骼动画：矩阵数组整块追加进帧内环（set0/binding1 的动态偏移）。
// UBO range 固定 kBoneDataSize，不足部分补零——着色器按容量读，读到邻块
// 数据会闪现别处的骨骼。与 setDrawUniforms 同一环同一生命周期。
void VulkanCommandList::setBoneData(const void* data, uint32_t size) {
    _used = true;
    claimThread();
    if (!data || size == 0) return;

    static thread_local uint8_t block[kBoneDataSize];
    const uint32_t n = size < kBoneDataSize ? size : kBoneDataSize;
    std::memcpy(block, data, n);
    if (n < kBoneDataSize) std::memset(block + n, 0, kBoneDataSize - n);

    detail::FrameUniformRing& ring = _rings[_slot];
    uint32_t off = ring.alloc(block, kBoneDataSize);
    if (off == UINT32_MAX) {
        if (!ring.grow(ring.capacity() * 2) ||
            !_device->createFrameSet(ring.buffer(), _slot, _frameSets[_slot])) {
            ENGINE_LOG_ERROR("[VK] bone data ring grow failed; draw uses stale bones");
            return;
        }
        off = ring.alloc(block, kBoneDataSize);
    }
    if (off != UINT32_MAX) _boneOffset = off;
}

// 单元尾部内存屏障（见头文件注释）。dst 含 READ：后续单元的读（阴影贴图
// 采样、深度 LOAD、ID 图回读）获得可见性；src 含 WRITE：本单元写入变为可用。
// 代价 = 每单元一条全局屏障，可忽略。
void VulkanCommandList::recordEndBarrier() {
    if (!_used) return;
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(commandBuffer(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                         1, &mb, 0, nullptr, 0, nullptr);
}

void VulkanCommandList::setViewport(float x, float y, float w, float h) {
    // B3a：本后端统一用负高度 viewport 实现 GL 约定的 y 向上
    // （beginRenderPass 传入 y=+height / h=-height；maintenance1，Vulkan 1.1 核心）。
    // ImGui 侧用自己的正高度 viewport 录制（动态状态，逐命令生效，互不影响）。
    VkViewport vp{x, y, w, h, 0.0f, 1.0f};
    vkCmdSetViewport(commandBuffer(), 0, 1, &vp);
    _vpW = static_cast<uint32_t>(w < 0 ? -w : w);
    _vpH = static_cast<uint32_t>(h < 0 ? -h : h);
}

// C2：裁剪矩形。VK 帧缓冲坐标即左上原点，与契约一致，直接透传。
// （负高度 viewport 只翻转光栅化 y，scissor 仍在帧缓冲坐标系）
void VulkanCommandList::setScissor(int x, int y, int w, int h) {
    VkRect2D sc{{x, y}, {static_cast<uint32_t>(w), static_cast<uint32_t>(h)}};
    vkCmdSetScissor(commandBuffer(), 0, 1, &sc);
}

void VulkanCommandList::applyPushConstants() {
    if (_pushDirty && _curPipeline.valid()) {
        vkCmdPushConstants(commandBuffer(), _device->pipelineLayout(),
                           VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                           0, kPushTotalSize, _pushData);
        _pushDirty = false;
    }
}

// V3-2 → 拆分绑定：set0（帧数据+骨骼，动态偏移）与 set1..N（纹理槽）分开绑。
// setDrawConstants 每绘制追加新块 → set0 的动态偏移每绘制必变，无法去重；
// 旧版把 1+N 个 set 捆在一次 vkCmdBindDescriptorSets 里，纹理部分的去重
// 因此从未生效（每绘制实付全部 set 的绑定成本）。拆开后：
//   · set0 每绘制绑 1 个 set（动态偏移只能在绑定时生效，这是下限）；
//   · set1..N 只在纹理组合变化时才绑——排序后同材质连续，稳态长序列为 0 次。
// 两次绑定的最终驱动状态与旧版单次整包完全一致（同一管线布局、同一 set 内容）。
// 纹理槽没绑时用白纹理兜底（避免描述符未定义）。
void VulkanCommandList::bindDescriptorState() {
    claimThread();
    const uint32_t texSlots = _device->texSlotCount();

    // ---- set0：帧数据 + 骨骼（两个动态偏移绑定）----
    // 环满扩容后 set0 句柄会换（createFrameSet 重建）——句柄比对兜住这条路。
    const VkDescriptorSet frameSet = _frameSets[_slot];
    if (frameSet != _lastSets[0] || _lastOffset != _uniformOffset
        || _lastBoneOffset != _boneOffset) {
        const uint32_t dynOffsets[2] = {_uniformOffset, _boneOffset};
        vkCmdBindDescriptorSets(commandBuffer(), VK_PIPELINE_BIND_POINT_GRAPHICS,
                                _device->pipelineLayout(), 0, 1, &frameSet, 2, dynOffsets);
        _lastSets[0]    = frameSet;
        _lastOffset     = _uniformOffset;
        _lastBoneOffset = _boneOffset;
    }

    // ---- set1..N：纹理槽（静态采样器，无动态偏移）----
    VkDescriptorSet texSets[kMaxTexSlots];
    bool texChanged = false;
    for (uint32_t i = 0; i < texSlots; ++i) {
        const VkDescriptorSet texSet =
            _device->textureSet(_texSlots[i].valid() ? _texSlots[i] : TextureHandle{});
        texSets[i] = texSet ? texSet : _device->fallbackTextureSet(i);
        if (_lastSets[i + 1] != texSets[i]) texChanged = true;
    }
    if (texChanged) {
        vkCmdBindDescriptorSets(commandBuffer(), VK_PIPELINE_BIND_POINT_GRAPHICS,
                                _device->pipelineLayout(), 1, texSlots, texSets, 0, nullptr);
        for (uint32_t i = 0; i < texSlots; ++i) _lastSets[i + 1] = texSets[i];
    }
}

void VulkanCommandList::draw(uint32_t vertexCount, uint32_t firstVertex) {
    if (!_inRenderPass || !_curPipeline.valid() || _formatMismatch) return;
    claimThread();
    _used = true;
    applyPushConstants();
    bindDescriptorState();
    vkCmdDraw(commandBuffer(), vertexCount, 1, firstVertex, 0);
}

void VulkanCommandList::drawIndexed(uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex) {
    if (!_inRenderPass || !_curPipeline.valid() || !_curIndexBuffer.valid()) return;
    if (_formatMismatch) return;
    claimThread();
    _used = true;
    applyPushConstants();
    bindDescriptorState();
    vkCmdDrawIndexed(commandBuffer(), indexCount, instanceCount, firstIndex, 0, 0);
}

void VulkanCommandList::pushDebugLabel(const char*) {}
void VulkanCommandList::popDebugLabel() {}

uint64_t VulkanCommandList::nativeCommandBuffer() const {
    return reinterpret_cast<uint64_t>(commandBuffer());
}

// ================= v5：帧图执行（详录见 IDeviceContext.h / detail/DrawList.h）=================

// 步 → RenderPassDesc（复用既有 beginRenderPass 全套：RT 布局屏障/视口/负高度/sRGB）。
// 首用布局转换判定由本列表簿记（_defaultTargetUsed），业务层不再传标志。
static RenderPassDesc toPassDesc(const RenderStep& step) {
    RenderPassDesc d;
    d.renderTarget   = step.target;
    d.clearColor     = step.clearColor;
    d.clearDepth     = step.clearDepth;
    for (int c = 0; c < 4; ++c) d.clearColorValue[c] = step.clearColorValue[c];
    if (step.viewport) {   // 多视口 tile（step 级并行用；阶段 1 走 nullopt）
        d.viewportWidth  = static_cast<uint32_t>(step.viewport->w);
        d.viewportHeight = static_cast<uint32_t>(step.viewport->h);
    }
    return d;
}

void VulkanCommandList::beginStep(const RenderStep& step) {
    _secondaryContents = step.secondaryContents;   // v5 阶段 1b：本步是否经 secondary
    RenderPassDesc d = toPassDesc(step);
    // 多视口 tile 步：loadOp 清屏是全附件的——tile1 的清屏会擦掉 tile0 已画的
    // 内容。改为 scissor 裁剪的 vkCmdClearAttachments（clear 请求记下，pass 开启
    // 后在 tile 矩形内清，与 GL 的「scissor + glClear」逐 tile 清屏语义对齐）。
    const bool tileClear = step.viewport.has_value() && (d.clearColor || d.clearDepth);
    VkClearValue tileColor{}, tileDepth{};
    if (tileClear) {
        tileColor.color = {{ step.clearColorValue[0], step.clearColorValue[1],
                             step.clearColorValue[2], step.clearColorValue[3] }};
        tileDepth.depthStencil = {1.0f, 0};
        d.clearColor = false;
        d.clearDepth = false;
    }
    if (!step.target.valid() && !_defaultTargetUsed) {
        d.firstDefaultTargetUse = true;   // 本帧第一个默认帧缓冲步：布局转换在此
        _defaultTargetUsed = true;
    }
    beginRenderPass(d);          // 既有全套（含失败早退：死 RT/无效附件）
    if (!_inRenderPass) return;
    uint32_t stepW = 0, stepH = 0;
    if (step.viewport) {   // 多视口 tile：视口/裁剪按 tile 矩形（负高度约定同 legacy tile 任务）
        const StepRect& r = *step.viewport;
        setViewport(static_cast<float>(r.x), static_cast<float>(r.y + r.h),
                    static_cast<float>(r.w), static_cast<float>(-r.h));
        setScissor(r.x, r.y, r.w, r.h);
        stepW = static_cast<uint32_t>(r.w); stepH = static_cast<uint32_t>(r.h);
    } else {               // 非 tile 步：复位全目标视口 + 清除 tile 残留裁剪
        // 视口沿用后端负高度约定（同 beginRenderPass：y=+h, h=-h）
        if (step.target.valid()) {
            const VulkanRenderTargetRes& rt = _device->renderTargetRes(step.target);
            stepW = rt.width; stepH = rt.height;
        } else {
            const VkExtent2D e = _device->swapchainExtent();
            stepW = e.width; stepH = e.height;
        }
        if (stepW > 0 && stepH > 0) {
            setViewport(0.0f, static_cast<float>(stepH), static_cast<float>(stepW), -static_cast<float>(stepH));
            setScissor(0, 0, static_cast<int>(stepW), static_cast<int>(stepH));
        }
    }
    if (tileClear && stepW > 0 && stepH > 0) {
        // scissored 清屏：ClearRect 全幅，被当前 scissor（tile 矩形）裁剪
        VkClearAttachment atts[2];
        uint32_t n = 0;
        atts[n].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        atts[n].colorAttachment = 0;
        atts[n].clearValue = tileColor;
        ++n;
        atts[n].aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        atts[n].clearValue = tileDepth;
        ++n;
        VkClearRect cr{ {{0, 0}, {stepW, stepH}}, 0, 1 };
        vkCmdClearAttachments(commandBuffer(), n, atts, 1, &cr);
    }
    // 步级常量整块下发（管线布局全局共享 → 无需管线先行绑定）。
    // [0,64) 步常量 + [64,128) 清零（每对象段由 packet 级子范围覆盖或保持零）。
    vkCmdPushConstants(commandBuffer(), _device->pipelineLayout(),
                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                       0, kPushTotalSize, step.stepPush);
}

void VulkanCommandList::endStep() {
    endRenderPass();
}

// 包段 → 命令。录制线程的全部工作：查表/拷贝/发射，零分配零字符串。
void VulkanCommandList::executePackets(const DrawList& list, const DrawPacket* pkts, uint32_t count) {
    claimThread();
    if (!pkts || count == 0) return;
    if (!_inRenderPass || _formatMismatch) return;   // 步级跳过 = legacy 的逐绘制跳过
    _used = true;
    VkCommandBuffer cb = commandBuffer();
    const uint32_t texSlots = _device->texSlotCount();
    const VkDescriptorSet frameSet = _device->arenaFrameSet(_slot);
    if (frameSet == VK_NULL_HANDLE) return;          // arena 未初始化：整段放弃

    for (uint32_t k = 0; k < count; ++k) {
        const DrawPacket& p = pkts[k];
        if (!p.pipeline.valid() || !p.vb.valid()) continue;
        const VulkanPipelineRes& pipe = _device->pipelineRes(p.pipeline);
        if (!pipe.pipeline) continue;

        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe.pipeline);

        // ---- set1..N：纹理槽（srb 0..3 + dynTex 槽4；内容比对去重）----
        uint32_t srbCnt = 0;
        const TextureHandle* srbTex = nullptr;
        if (p.srb.valid()) srbTex = _device->shaderBindingTextures(p.srb, srbCnt);
        VkDescriptorSet texSets[kMaxTexSlots];
        bool texChanged = false;
        for (uint32_t s = 0; s < texSlots; ++s) {
            TextureHandle h = (s < srbCnt && srbTex) ? srbTex[s] : TextureHandle{};
            if (s == 4 && p.dynTex.valid()) h = p.dynTex;   // 槽4 = 逐帧阴影贴图
            VkDescriptorSet set = h.valid() ? _device->textureSet(h) : VK_NULL_HANDLE;
            if (!set) set = _device->fallbackTextureSet(s);
            texSets[s] = set;
            if (_lastSets[s + 1] != set) texChanged = true;
        }
        if (texChanged) {
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                    _device->pipelineLayout(), 1, texSlots, texSets, 0, nullptr);
            for (uint32_t s = 0; s < texSlots; ++s) _lastSets[s + 1] = texSets[s];
        }

        // ---- set0：arena 帧集 + 动态偏移（绘制数据块 + 骨骼块；每绘制必绑）----
        // 四段合并在同一 buffer → 动态偏移 = 段内偏移 + 区 base
        const uint32_t dynOffsets[2] = {
            list.allocator.uniformOffset(p.uniforms), list.allocator.bonesOffset(p.bones)
        };
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                _device->pipelineLayout(), 0, 1, &frameSet, 2, dynOffsets);

        // ---- 每对象 push 段 [64,128)（子范围下发；0 = 零块 → 不写）----
        if (p.pushOff) {
            vkCmdPushConstants(cb, _device->pipelineLayout(),
                               VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                               kPushStepConstSize, kPushObjectSize,
                               list.allocator.pushBytes(p.pushOff));
        }

        // ---- 几何 ----
        const VkBuffer vb = _device->bufferRes(p.vb).buffer;
        VkDeviceSize zero = 0;
        vkCmdBindVertexBuffers(cb, 0, 1, &vb, &zero);
        if (p.instances) {   // 实例矩阵 = arena I 区（binding1，绝对偏移）
            const VkBuffer ib = _device->arenaInstanceBuffer(_slot);
            VkDeviceSize off = list.allocator.instanceOffset(p.instances);
            vkCmdBindVertexBuffers(cb, 1, 1, &ib, &off);
        }
        if (p.ib.valid()) {
            vkCmdBindIndexBuffer(cb, _device->bufferRes(p.ib).buffer, 0, VK_INDEX_TYPE_UINT32);
            vkCmdDrawIndexed(cb, p.indexCount, p.instanceCount, p.firstIndex, 0, 0);
        } else {
            vkCmdDraw(cb, p.vertexCount, p.instanceCount, 0, 0);
        }
    }
}

// ================= v5 阶段 1b：secondary 并行翻译 =================

// deferred 上下文在 primary 已开 render pass 实例后调用：从本槽 secondary 池取一段，
// 带继承信息（附件格式 + 采样数）开始录制，此后 executePackets 录进该 secondary。
void VulkanCommandList::beginSecondary(const RenderStep& step) {
    if (_slot >= _secondaryCmdBuffers.size() / kSecondaryPerSlot || _slot >= _secondaryUsed.size()) return;
    if (_secondaryUsed[_slot] >= kSecondaryPerSlot) {
        ENGINE_LOG_WARN_ONCE("[VK] secondary pool exhausted (slot %u)", _slot);
        return;
    }
    VkCommandBuffer sec = _secondaryCmdBuffers[_slot * kSecondaryPerSlot + _secondaryUsed[_slot]];
    vkResetCommandBuffer(sec, 0);

    // 继承信息（评审①）：dynamic rendering 的 secondary 必须链
    // VkCommandBufferInheritanceRenderingInfo（颜色/深度格式 + 采样数），
    // 否则录制期附件格式校验直接失败。
    VkFormat colorFmt = VK_FORMAT_UNDEFINED;
    VkFormat depthFmt = VK_FORMAT_UNDEFINED;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    if (step.target.valid()) {
        const VulkanRenderTargetRes& rt = _device->renderTargetRes(step.target);
        if (rt.hasColor && rt.colorTex.valid())
            colorFmt = static_cast<VkFormat>(FormatInfo::of(rt.colorFormat).vkFormat());
        if (rt.depthTex.valid() || rt.depthView)
            depthFmt = static_cast<VkFormat>(FormatInfo::of(rt.depthFormat).vkFormat());
        samples = static_cast<VkSampleCountFlagBits>(rt.samples > 0 ? rt.samples : 1);
    } else {
        colorFmt = _device->swapchainFormat();
        depthFmt = _device->depthFormat();
        samples = static_cast<VkSampleCountFlagBits>(_device->msaaSamples());
    }
    // 继承信息（评审①）：dynamic rendering 的 secondary 必须带渲染继承链——
    // VkCommandBufferInheritanceRenderingInfo 挂到 VkCommandBufferInheritanceInfo.pNext，
    // 后者经 VkCommandBufferBeginInfo.pInheritanceInfo 传入（不是直接挂 begin 的 pNext）。
    VkCommandBufferInheritanceRenderingInfo inhRendering{VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO};
    inhRendering.colorAttachmentCount    = (colorFmt != VK_FORMAT_UNDEFINED) ? 1u : 0u;
    inhRendering.pColorAttachmentFormats = &colorFmt;
    inhRendering.depthAttachmentFormat   = depthFmt;
    inhRendering.rasterizationSamples    = samples;

    VkCommandBufferInheritanceInfo inh{VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO};
    inh.pNext = &inhRendering;

    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags            = VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT
                        | VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    bi.pInheritanceInfo = &inh;
    if (vkBeginCommandBuffer(sec, &bi) != VK_SUCCESS) {
        ENGINE_LOG_ERROR("[VK] secondary begin failed (slot %u)", _slot);
        return;
    }
    ++_secondaryUsed[_slot];
    _activeSecondary = sec;

    // secondary 在 primary 的 render pass 实例内录制 → executePackets 的
    // _inRenderPass 门禁须放行；格式校验交给 inheritance info（driver 侧校验）
    _inRenderPass   = true;
    _formatMismatch = false;

    // 绑定缓存归零（新命令缓冲；secondary 不继承 primary 的绑定状态）
    for (auto& s : _lastSets) s = VK_NULL_HANDLE;
    _lastOffset     = UINT32_MAX;
    _lastBoneOffset = UINT32_MAX;

    // 视口/scissor：secondary 不继承动态状态，需自设（负高度同 primary beginStep）
    uint32_t w = 0, h = 0;
    if (step.target.valid()) {
        const VulkanRenderTargetRes& rt = _device->renderTargetRes(step.target);
        w = rt.width; h = rt.height;
    } else {
        const VkExtent2D e = _device->swapchainExtent();
        w = e.width; h = e.height;
    }
    setViewport(0, static_cast<float>(h), static_cast<float>(w), -static_cast<float>(h));
    VkRect2D sc{{0, 0}, {w, h}};
    vkCmdSetScissor(commandBuffer(), 0, 1, &sc);
    _used = true;
}

void VulkanCommandList::endSecondary() {
    if (_activeSecondary != VK_NULL_HANDLE) {
        vkEndCommandBuffer(_activeSecondary);
        _activeSecondary = VK_NULL_HANDLE;
    }
}

// primary 拼接：把 worker 刚录好的 secondary 内联进本上下文的 render pass 实例。
// 顺序由分发器按段序调用，保证 packet 全序。
void VulkanCommandList::executeSecondary(IDeviceContext* secondary) {
    if (!secondary) return;
    VkCommandBuffer sec = static_cast<VulkanCommandList*>(secondary)->secondaryCommandBuffer();
    VkCommandBuffer cb  = commandBuffer();
    if (sec != VK_NULL_HANDLE && cb != VK_NULL_HANDLE) {
        vkCmdExecuteCommands(cb, 1, &sec);
    }
    _used = true;
}

} // namespace rhi
