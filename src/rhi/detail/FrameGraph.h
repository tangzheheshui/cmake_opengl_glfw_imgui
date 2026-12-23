//
//  FrameGraph.h
//  RHI v5 契约 —— 帧图（数据驱动录制）
//
//  命名出处（业界对齐，不自造词）：容器名随 Frostbite FrameGraph（GDC 2017）/
//  UE RDG / Unity RenderGraph / O3DE RHI::FrameGraph 一族；执行模型最接近
//  Bungie Destiny 的 ScenePacket→RenderPacket 多核翻译（GDC 2015）。
//  v5 是【线性图】：步序即执行序，无自动调度/资源别名/无用步剔除——
//  步上的 reads/writes 位是将来长成真图的种子（屏障与 layout 推导已用它）。
//
//  三段式：Build（主线程填图，惰性资源全部在此）→ Record（后端翻译，
//  可并行）→ Submit（一次提交，步序拼接保序）。
//  录制线程只读图、只写自己的命令缓冲——并发安全靠构造排除，不靠锁。
//
//  设计要点（评审定稿）：
//   · DrawPacket 72B 纯数据：步级常量（uViewProj 等）在 RenderStep.stepPush，
//     每对象只有 push 段偏移——同一步内 5000 个包不重复复制 128B；
//   · FrameArena 单 buffer 四段（U/B/I/P）+ per-slot 轮转 backing：
//     framesInFlight=2 时帧 N+1 的 Build 不得脏写帧 N 在读的区
//    （V3-14"每列表每槽一条环"的集中化版）；
//   · 零块：各区 offset 0 预置零，cursor 从零块之后起步——
//     "偏移 0" 与 "首个 alloc" 不冲突，未写入的 packet 退化为零块；
//   · addStep() 返回索引（vector 扩容不悬垂）；freeze() 后只有 const 访问。
//
#ifndef RhiFrameGraph_h
#define RhiFrameGraph_h

#include "../RhiTypes.h"
#include "log/LogMacros.h"
#include <cstring>
#include <functional>
#include <optional>
#include <vector>

namespace rhi {

class IDeviceContext;   // callback 步签名用；完整定义见 IDeviceContext.h

// 推送块布局（跨后端契约）：[0,64) = 步级常量（uViewProj 等，整步一份），
// [64,128) = 每对象段（uColor/uClipPlane/uHighlight/uHover——各管线语义不同，
// Build 期 packUniform 按管线解析）。数值与现有两端约定对齐：
// VK = kPushTotalSize/kPushColorOffset（VulkanCommon.h），GL = 同布局的
// glUniform 映射表。sky 管线（uViewMat@0 + uProjMat@64）整块皆步常量。
constexpr uint32_t kPushBlockSize = 128;
constexpr uint32_t kPushStepConstSize = 64;    // [0,64)：RenderStep.stepPush 的有效段
constexpr uint32_t kPushObjectSize = 64;       // [64,128)：每对象段（packDrawUniform 的块大小）

// ---- 步间资源依赖（屏障与 layout 转换推导的原料）----
// 默认帧缓冲的步间天然按序执行，无需声明；这里只登记离屏资源。
enum ResBit : uint32_t {
    RB_None      = 0,
    RB_Shadow    = 1 << 0,   // 阴影深度图：Shadow 步写 → 场景步采样
};

// ---- 步内矩形（多视口 tile 用）----
struct StepRect {
    int32_t x = 0, y = 0, w = 0, h = 0;
};

// ---- 一笔绘制 = 一次 draw 的全部输入。纯数据（≈Destiny RenderPacket / UE FMeshDrawCommand）----
// 无 lambda、无对象指针、无惰性路径。句柄在 Build 期已保证有效（ensure*
// 全部发生在 Build）；Record 期只读，翻译器无字符串、无分配、无查表。
struct DrawPacket {
    PipelineStateHandle pipeline;
    ShaderBindingHandle srb;          // 静态纹理包（槽 0..3）
    TextureHandle       dynTex;       // 逐帧动态纹理（槽 4 阴影等）；invalid = 全用 srb
    BufferHandle        vb;           // 静态几何
    BufferHandle        ib;           // invalid = 非索引绘制
    uint32_t            indexCount    = 0;
    uint32_t            instanceCount = 1;
    uint32_t            vertexCount   = 0;   // 非索引绘制用（ib invalid）
    uint32_t            firstIndex   = 0;
    //（firstInstance 留给阶段 1b：实例矩阵改 firstInstance 寻址，省每绘制一次绑 slot1）
    uint32_t            uniforms = 0;        // arena U 区偏移（0 = 零块）
    uint32_t            bones    = 0;         // arena B 区偏移（0 = 零块）
    uint32_t            pushOff  = 0;        // arena P 区偏移（每对象 push 段 [64,128)）
    uint32_t            instances = 0;       // arena I 区偏移（0 = 无实例读）
    // （步级常量 uViewProj/uClipPlane 在 RenderStep.stepPush，不在此）
};
// 5 句柄 × 8B(id+gen) + 8 × uint32 = 72B。比 UE 的 32B 大：保留了 gen 世代校验
// （安全换尺寸）。将来压到 64B 的路径 = vb/ib 合并成 GeometryHandle（s_geomCache
// 本来就是成组共享的），接线期再议——不改布局锁，就不动这条断言。
static_assert(sizeof(DrawPacket) == 72, "DrawPacket 布局锁 72B（排序/缓存友好）");

// ---- 一步 = 一个 render pass 实例（或末尾的主线程回调段）----
struct RenderStep {
    RenderTargetHandle target;                 // invalid = 默认帧缓冲
    bool     clearColor = false, clearDepth = false;
    float    clearColorValue[4] = {0, 0, 0, 0};
    std::optional<StepRect> viewport;          // nullopt = 整个目标
    uint32_t writes = RB_None, reads = RB_None; // ResBit 位集
    bool     independent = false;              // tile 步（视口间无依赖）→ step 级并行
    // 阶段 1b：本步内容经 secondary command buffer 提供（分发期由主线程在
    // freeze 后、提交 worker 前设置——这是 Record 期的决策，非 Build 期）。
    // beginStep 据此设 VkRenderingInfo::flags = CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT
    //（该 flag 与直接录制互斥：不设则不能 executeCommands，设了则不能直接 draw）。
    bool     secondaryContents = false;
    // 阶段 1b：本步允许 secondary 并行翻译。透明步（blend，混合顺序敏感）与
    // 纯深度步（离屏 RT）在 secondary 下存在 ~5% 灰度差异、0 validation error
    //（根因待查）→ Build 期标 false 走串行。标准不透明步 = true。
    bool     allowParallel = true;
    // 步级常量 push 块（uViewProj 等，本步所有包共用）。beginStep 由后端
    // 一次 vkCmdPushConstants / glUniform；天空盒等"整块皆步常量"的管线
    // 用满 128B，其余管线只用 [0,64)。
    uint8_t  stepPush[kPushBlockSize] = {};
    // 执行内容二选一：
    std::vector<DrawPacket> draws;             // 顺序即执行序
    std::function<void(IDeviceContext*)> callback;   // 长尾（ImGui/宿主），恒主线程、仅末尾
    bool isCallback() const { return static_cast<bool>(callback); }
};

// ---- 帧内动态数据集中地 ----
// 四个区段物化在【同一个】buffer 上（per-slot 轮转；VK=persistent-mapped，
// GL=CPU vector + 立即上传）。set0 的两个动态 UBO binding 指同一 buffer——
// 与现有 VulkanDescriptors::createFrameSet 的单 buffer 机制平移兼容。
//
// 生命周期：reset() 由 beginFrame 之后调用（此时该 slot 的 fence 已等待，
// 上一帧 GPU 已读完本槽 backing——脏写不可能）；backing 指针按 slot 切换。
//
// 满载策略：报错一次并回落零块（绘制退化但不崩帧）；v5.1 预分配 generous
// 容量，grow 钩子留给后端（mapped 区不可 realloc，需重建镜像 + set0）。
class FrameArena {
public:
    struct RegionCfg {
        uint32_t capBytes  = 0;   // 后端定（mapped 页大小）
        uint32_t align     = 1;   // U/B 区 = minUboAlign(≥256)；I/P 区 = 64
        // 零块：offset 0 固定为零块，cursor 从其后起步——"0" 与"首个 alloc"不冲突，
        // 满载/未写入的 packet 退化为零块。各区约定：
        //   U=256（全零 DrawUniforms：无光照无材质，画面黑但不崩——同现有 kZeros）
        //   B=kBoneDataSize(6400)：零骨骼矩阵 × 权重0 = 原位（同现有 kZeroBones；
        //     骨骼 UBO range 固定全长，零块必须覆盖全长——64B 不够）
        //   I=64：零矩阵。仅当 packet.instances==0（翻译器不绑 slot1）才指向它
        //   P=64：零块 = 无高亮/无剖切（uHighlight=0 语义上正确）
        uint32_t zeroBytes = 0;
        // 定长块模式（U/B 区）：每次 alloc 写整块（copy data + 尾部清零），cursor
        // 前移 blockBytes。与 legacy setDrawConstants/setBoneData 的"块尾清零"语义
        // 一致——着色器按固定 range 读，残留邻块数据会串色。I/P 区 = 0（变长）。
        uint32_t blockBytes = 0;
    };

    // backing = 后端的持久映射地址（VK，按帧槽轮转）；nullptr = CPU 模式
    //（GL：每帧立即上传；测试/工具场景）。Regions 与 backing 同布局。
    void bindBacking(void* backing, uint32_t totalBytes,
                     const RegionCfg& u, const RegionCfg& b,
                     const RegionCfg& i, const RegionCfg& p);

    void reset();   // 零块预置 + cursor 前移到零块之后；调用于每帧 Build 前

    uint32_t allocUniforms(const void* data, uint32_t size);
    uint32_t allocBones(const void* data, uint32_t size);
    uint32_t allocInstances(const void* data, uint32_t bytes);
    uint32_t allocPush(const void* data, uint32_t size);   // 每对象 push 段

    // 后端/翻译器只读访问
    const uint8_t* uniformBytes(uint32_t offset) const;
    const uint8_t* pushBytes(uint32_t offset) const;
    // 段内偏移 → 整块 buffer 的绝对偏移（四段合并在同一 buffer，绑定/动态偏移
    // 必须用绝对偏移——U 区 base=0 但 B/I 区 base 非零，漏加即画错位置）。
    uint32_t uniformOffset(uint32_t o) const { return mU.base + o; }
    uint32_t bonesOffset(uint32_t o)    const { return mB.base + o; }
    uint32_t instanceOffset(uint32_t o) const { return mI.base + o; }

private:
    struct Region {
        RegionCfg cfg;
        uint32_t  base   = 0;   // 在 backing 里的段起点
        uint32_t  cursor = 0;
    };
    uint32_t alloc(Region& r, const void* data, uint32_t size);
    uint8_t* at(uint32_t offset);
    const uint8_t* at(uint32_t offset) const;

    std::vector<uint8_t> mHost;   // CPU 模式存储（backing==nullptr 时用）
    uint8_t* mBacking = nullptr;  // 映射地址（VK）；nullptr = CPU 模式
    uint32_t mTotal = 0;
    Region mU, mB, mI, mP;
    bool  mOverflowWarned = false;
};

// ---- 一帧的图（步列表 + 帧内数据集中地）。Build 期可写；freeze 后只读 ----
class FrameGraph {
public:
    FrameArena arena;

    uint32_t addStep();                          // 返回索引（vector 扩容不悬垂）
    RenderStep& stepMutable(uint32_t i);          // 仅 Build 期（freeze 前）
    const RenderStep& step(uint32_t i) const;     // Record 期只读
    uint32_t stepCount() const { return static_cast<uint32_t>(mSteps.size()); }

    // 置只读位 + 一致性断言：callback 步仅允许末尾且 writes==0（其动作对
    // 依赖推导不可见，夹在中间会断链）；数据可见性不在此——VK coherent
    // 映射写入即对 GPU 可见，non-coherent 的 flush 由提交方在 dispatch 开头做。
    void freeze();
    bool frozen() const { return mFrozen; }

    void clear();   // 帧间复用（成员持有，零每帧分配；不回收 arena backing）

private:
    std::vector<RenderStep> mSteps;
    bool mFrozen = false;
};

// ============ FrameArena inline 实现 ============

inline void FrameArena::bindBacking(void* backing, uint32_t totalBytes,
                                    const RegionCfg& u, const RegionCfg& b,
                                    const RegionCfg& i, const RegionCfg& p) {
    mBacking = static_cast<uint8_t*>(backing);
    mTotal   = totalBytes;
    mU.cfg = u;  mB.cfg = b;  mI.cfg = i;  mP.cfg = p;
    if (u.capBytes + b.capBytes + i.capBytes + p.capBytes > totalBytes) {
        ENGINE_LOG_ERROR("[ARENA] bindBacking: 四区容量 %u 超过 backing %u 字节",
                         u.capBytes + b.capBytes + i.capBytes + p.capBytes, totalBytes);
        return;   // 不绑：后续 alloc 全部走零块兜底，绘制退化但不越界写
    }
    uint32_t off = 0;
    auto place = [&](Region& r) {
        r.base = off;
        off += r.cfg.capBytes;
    };
    place(mU); place(mB); place(mI); place(mP);
    if (!mBacking && mTotal > 0) mHost.assign(mTotal, 0);
    reset();
}

inline void FrameArena::reset() {
    auto rst = [&](Region& r) {
        // 零块预置：offset 0 开始写 cfg.zeroBytes 个零，cursor 前移
        if (r.cfg.zeroBytes > 0 && r.cfg.capBytes >= r.cfg.zeroBytes)
            std::memset(at(r.base), 0, r.cfg.zeroBytes);
        r.cursor = r.cfg.zeroBytes ? r.cfg.zeroBytes : 0;
    };
    rst(mU); rst(mB); rst(mI); rst(mP);
    mOverflowWarned = false;
}

inline uint32_t FrameArena::alloc(Region& r, const void* data, uint32_t size) {
    // 定长块模式：写 blockBytes 整块（copy + 尾部清零）；否则按 size 原样写
    const uint32_t writeBytes = r.cfg.blockBytes > 0 ? r.cfg.blockBytes : size;
    const uint32_t aligned = (r.cursor + r.cfg.align - 1) / r.cfg.align * r.cfg.align;
    if (writeBytes == 0 || aligned + writeBytes > r.cfg.capBytes) {
        if (!mOverflowWarned) {
            ENGINE_LOG_ERROR("[ARENA] region overflow (cursor=%u size=%u cap=%u)"
                             " — 后续分配回落零块", r.cursor, size, r.cfg.capBytes);
            mOverflowWarned = true;
        }
        return 0;   // 零块兜底：绘制退化（零矩阵/零光照）但不崩帧
    }
    uint8_t* dst = at(r.base + aligned);
    const uint32_t copyBytes = size < writeBytes ? size : writeBytes;
    if (data && copyBytes) std::memcpy(dst, data, copyBytes);
    if (copyBytes < writeBytes) std::memset(dst + copyBytes, 0, writeBytes - copyBytes);
    r.cursor = aligned + writeBytes;
    return aligned;
}

inline uint32_t FrameArena::allocUniforms(const void* d, uint32_t s)  { return alloc(mU, d, s); }
inline uint32_t FrameArena::allocBones(const void* d, uint32_t s)     { return alloc(mB, d, s); }
inline uint32_t FrameArena::allocInstances(const void* d, uint32_t s) { return alloc(mI, d, s); }
inline uint32_t FrameArena::allocPush(const void* d, uint32_t s)      { return alloc(mP, d, s); }

inline uint8_t* FrameArena::at(uint32_t offset) {
    return mBacking ? mBacking + offset : mHost.data() + offset;
}
inline const uint8_t* FrameArena::at(uint32_t offset) const {
    return mBacking ? mBacking + offset : mHost.data() + offset;
}
inline const uint8_t* FrameArena::uniformBytes(uint32_t offset) const { return at(mU.base + offset); }
inline const uint8_t* FrameArena::pushBytes(uint32_t offset) const   { return at(mP.base + offset); }

// ============ FrameGraph inline 实现 ============

inline uint32_t FrameGraph::addStep() {
    mSteps.emplace_back();
    return static_cast<uint32_t>(mSteps.size() - 1);
}

inline RenderStep& FrameGraph::stepMutable(uint32_t i) {
    return mSteps[i];   // freeze 纪律由 freeze() 的断言与代码评审保证（Build 期专用）
}

inline const RenderStep& FrameGraph::step(uint32_t i) const {
    return mSteps[i];
}

inline void FrameGraph::freeze() {
#ifndef NDEBUG
    for (uint32_t i = 0; i < stepCount(); ++i) {
        if (mSteps[i].isCallback()) {
            if (i != stepCount() - 1) {
                ENGINE_LOG_ERROR("[GRAPH] callback step %u 不在末尾（依赖推导不可见）", i);
            }
            if (mSteps[i].writes != RB_None) {
                ENGINE_LOG_ERROR("[GRAPH] callback step %u 声明 writes（不可推导）", i);
            }
        }
    }
#endif
    mFrozen = true;
}

inline void FrameGraph::clear() {
    mSteps.clear();
    mFrozen = false;
}

} // namespace rhi

#endif /* RhiFrameGraph_h */
