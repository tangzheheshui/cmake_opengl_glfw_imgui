# Vulkan 多线程录制详解

> **本文主线**：一帧的完整生命周期（谁在哪一步做什么）→ 两帧在飞 → 命令列表体系 →
> 多线程拆批（两波次）→ 提交与呈现 → 同步对象总账 → 两条硬约束 → 性能数据与陷阱。
> 大框架与其它流程图见 [0-架构图解.html](0-架构图解.html)；分层原则见 [1-架构设计.md](1-架构设计.md)。

---

## 总览：一幅大图

```
┌────────────────────────── CPU（每帧） ──────────────────────────┐
│                                                                  │
│  beginFrame()                                                    │
│   ├ vkAcquireNextImageKHR ──→ 拿一张交换链图（imageAvailable 信号）│
│   ├ fence 检查：上一帧已提交完成？ → 延迟销毁清账                    │
│   └ 所有命令列表 beginFrameSlot（环归零 + vkBeginCommandBuffer）    │
│                                                                  │
│  录制（多线程并行）─────────────── 见「两波次拆批」                  │
│   ├ 波 0  阴影 Pass       → 列表 0（主线程）                       │
│   ├ 波 1  不透明 chunk    → 列表 1..N（线程池）                     │
│   ├ waitAll ──────────────→ 全部录完                              │
│   ├ 波 2  透明 chunk      → 列表 N+1..2N（线程池）                  │
│   ├ waitAll                                                              │
│   └ 主列表：选中叠加层 + ImGui（录在最后 = 执行在最上）               │
│                                                                  │
│  endFrame()                                                      │
│   └ 按创建顺序 vkEndCommandBuffer → vkQueueSubmit(全部列表)         │
└──────────────────────────────┬───────────────────────────────────┘
                               ▼
┌────────────────────────── GPU（排队） ──────────────────────────┐
│  按提交顺序执行：阴影 → 不透明 → 透明 → UI                        │
└──────────────────────────────┬───────────────────────────────────┘
                               ▼
                          present()  vkQueuePresentKHR
```

---

## 分 1：帧生命周期（两帧在飞）

引擎同时有 **2 帧在飞**（frames in flight）：CPU 在录制第 N+1 帧时，GPU 还在画第 N 帧。
每帧占一套资源，按「帧槽位 slot 0/1」轮换：

| 资源 | 数量 | 归属 |
|---|---|---|
| 主命令缓冲 VkCommandBuffer | 每帧槽 1 条 × 每列表 | 每条列表私有 |
| 附加命令缓冲（多线程用） | 按需创建 | 每条列表私有命令池 |
| fence（提交完成信号） | 每槽 1 个 | VulkanFrames |
| imageAvailable 信号量 | 每槽 1 个 | VulkanFrames |
| renderDone 信号量 | 每张交换链图 1 个 | VkSwapchain |
| 帧内 uniform 环 | 每列表每槽 1 个（1MB 起，256B 对齐） | 各列表私有 |

```
帧 N-1：CPU 提交了，GPU 正在画 ──→ fence(未触发)
帧 N  ：CPU 正在录制 ──────────→ 用槽位 (N%2) 的命令缓冲
beginFrame(N+1)：先 vkWaitForFences(帧N-1的fence) → 确认 GPU 画完 → 复用其槽位
```

**为什么不能无限多帧在飞**：每帧一套命令缓冲 + uniform 环是内存开销；两帧是
「录制与绘制重叠」的最小代价方案（每帧环约 1MB）。

---

## 分 2：命令列表体系（谁录什么）

| 列表 | 录制者 | 内容 | 执行顺序 |
|---|---|---|---|
| 主列表 commandList() | 主线程 | 选中叠加层 + ImGui overlay；末尾做呈现前布局屏障 | **最后** |
| 工作列表 0 | 主线程 | 阴影 Pass（深度图） | 最先 |
| 工作列表 1..N | 块 0 主线程，其余线程池 | 不透明 chunk（块 0 含清屏 + 地面） | 中间 |
| 工作列表 N+1 | 主线程 | 天空盒（独立一条，不依附透明） | 不透明之后 |
| 工作列表 N+2.. | 块 0 主线程，其余线程池 | 透明 chunk（量大才拆块，小量整段一块） | 天空之后 |

```mermaid
flowchart LR
    subgraph 录制线程
        MT[主线程] --> L0[列表0: 阴影]
        MT --> L1[列表1: 不透明块0]
        W[线程池] --> L2[列表2: 不透明块1]
        W --> L3[列表3: 不透明块2...]
        MT --> LS[列表N+1: 天空盒]
        MT --> L4[列表N+2: 透明块0]
        W --> L5[列表N+3: 透明块1...]
    end
    L0 --> Q[提交队列<br>顺序 = 列表创建序]
    L1 --> Q
    L2 --> Q
    L3 --> Q
    LS --> Q
    L4 --> Q
    L5 --> Q
    Q --> S[vkQueueSubmit 一次提交全部]
```

每条工作列表的私有财产（并发安全的关键）：
- **私有 VkCommandPool**——Vulkan 规定同一命令池不能跨线程并发录制
- **私有帧内 uniform 环**——`setDrawUniforms` 的数据各写各的环，互不干扰
- **私有描述符集 set0**——按帧槽位各建各的

---

## 分 3：多线程拆批（两波次）

入口：`ScenePass::drawSceneMultiThreaded`。
**触发条件**：`--mt=<线程数>`（>1）且 对象总数 > 64 且 Vulkan 后端。

```
主线程                              线程池（mtThreads-1 个 worker）
   │                                   │
   │ ① 录阴影 → 列表0（主线程亲自录）    │
   │ ② 不透明切成 opChunks 份           │
   │    块0 亲自录（含清屏+地面）        │
   │    块1..N 提交线程池 ──────────────→ 各录各的
   │ ③ waitAll（等齐）                  │
   │ ④ 天空盒：单独一条列表，主线程录     │
   │ ⑤ 透明切成 trChunks 份（小量 1 块）─→ 各块（透明无论多少都要录）
   │ ⑥ 主列表录：选中叠加层（与波2并行）  │
   │ ⑦ waitAll                          │
   │ ⑧ endFrame 提交全部                 │
```

- **chunk 数 = 2×线程数**（M2 细粒度）：任务比 worker 多，先完成的 worker
  动态领下一个，负载更均衡、waitAll 尾延迟更小
- **透明拆批（M1）**：透明不写深度，跨 pass 混合正确（深度 LOAD 连续）；
  X-ray 模式全场景透明时收益最大
- 计时：`--mt-stats` 输出 `[MTSTAT] wave1/wave2/各 chunk 耗时`

---

## 分 4：提交与呈现（endFrame 三步）

```
1. 等录制线程全部结束（worker 的命令缓冲必须先 end 才能 submit）
2. 按创建顺序收集「用过」的命令缓冲：
     [列表0, 列表1, ..., 列表K, 主列表]        ← 顺序错 = 画面错
   主列表最后 vkEndCommandBuffer，并在其中录「呈现前布局屏障」
   （COLOR_ATTACHMENT → PRESENT_SRC，dynamic rendering 无 renderPass 需手动转）
3. vkQueueSubmit：
     wait    = imageAvailable（取图信号量，等交换链图就绪）
     命令    = 全部命令缓冲（一次提交）
     signal  = renderDone（该图专属，防复用冲突）
     fence   = 本帧槽位的 fence（供 N+2 帧 begin 等待）
4. present()：vkQueuePresentKHR(renderDone, swapchain image)
5. DEVICE_LOST 检测：提交返回 LOST → 停渲染不 abort
```

---

## 分 5：同步对象总账（谁等谁）

| 对象 | 数量 | 谁等谁 |
|---|---|---|
| fence（每帧槽） | 2 | beginFrame 等 GPU 完成上上帧，才能复用命令缓冲 |
| imageAvailable（每交换链图） | N 图 | beginFrame 等窗口系统放图；submit 以它为 wait stage |
| renderDone（每交换链图） | N 图 | present 等 GPU 画完该图；二值信号量不可复用 → 每图独立 |
| 管线屏障（呈现前） | 主列表内 | IMAGE_LAYOUT COLOR_ATTACHMENT → PRESENT_SRC |
| 延迟销毁队列（kLagFrames=2） | 全局 | destroy* 只登记，2 帧后（GPU 已用完）真删 |

---

## 分 6：两条硬约束（违反 = 画面错，不崩不报错）

1. **录制顺序必须等于提交顺序**。提交顺序固定为「工作列表按创建序 → 主列表」。
   GL 后端没有延迟提交（立即执行），只有「先录附加、再录主」才与 Vulkan 等价。
2. **一线程一列表一命令池**。Vulkan 端每条列表私有池 + 私有 uniform 环，
   满足这条即可并发；GL 端天然串行，上层不能假设两端并行等价。

---

## 分 7：性能数据与陷阱

| 场景（验证层**关闭**） | record CPU/帧 | 数据来源 |
|---|---|---|
| X-ray 1000 对象 MT=0 | 1.53 ms | `--stress=1000 --xray --frame-stats` |
| 不透明 10000 对象 MT=0 | 19.0 ms | bench_mt.sh |
| 不透明 10000 对象 MT=4 | 12.6 ms（1.5x） | 同上 |
| 不透明 10000 对象 MT=8 | 9.2 ms（2.1x） | 同上，chunk 负载均衡 |

**陷阱（实测教训）**：
1. **验证层必须关**：Khronos 验证层在每笔 vkCmd 上拿 shared_mutex——
   并行录制被完全串行化（sample 采样证实），MT=8 反而比 MT=0 慢 5 倍。
   正确性由像素对比保障，两组测试分开跑。
2. **线程池 QoS**：worker 线程显式 `QOS_CLASS_USER_INTERACTIVE`，
   否则 macOS 调度差异放大尾延迟。
3. chunk 负载要均：`MTSTAT` 的各 chunk 耗时应接近；偏差大 = 对象分布不均。

---

## 分 8：排查手段速查

| 手段 | 拿到什么 |
|---|---|
| `--mt-stats` | wave1/wave2/各 chunk 耗时（60 帧均值） |
| `--frame-stats` | cull+sort 与 record 分段（60 帧均值） |
| `sample <pid>`（macOS） | 热点栈——曾一次定位验证层 shared_mutex 串行化 |
| `--validation=0` | 排除验证层干扰（性能问题第一排查项） |
| `scripts/bench_mt.sh N T F` | MT=0 vs MT=T 的 record 对比 |

---

## 维护约定

本文只讲 Vulkan 多线程录制的「流程与机制」。性能调优决策进 [3-ADR.md](3-ADR.md)，
验证方法进 [6-测试验证与性能基准.md](6-测试验证与性能基准.md)，
进度状态进 [7-实现进度.md](7-实现进度.md)。
