# CLAUDE.md

## 项目概述

C++17 跨平台渲染引擎，**双后端（OpenGL 3.3 / Vulkan）**，通过自研 RHI 抽象层统一封装。基于 GLFW + GLAD + Dear ImGui + Assimp + FreeType 构建。目标：通用渲染引擎，可移植到任意产品项目（macOS / Windows / Linux，Vulkan 在 macOS 经 MoltenVK）。

## 分层架构（重要约定）

```
app 层（可执行 my_app）   main.cpp + DebugPanel —— 唯一允许使用 ImGui 的地方
                          只负责窗口/DeviceDesc/UI；设备由 RenderSystem 创建并销毁
engine 层（静态库）        src/ 下的 RHI + 渲染系统，禁止依赖任何 UI 库
third-party 层            3rdparty/ 各自独立 target
依赖方向：app → engine → third-party，禁止反向
```

- **引擎库 `engine`** 不含 UI 代码；app 通过公共接口交互：
  `RenderSystem::settings()`（读写渲染设置）、`rhiDevice()`（设备句柄）、`preloadTextures()`、`GetFontMng()`
- **资源加载是 app 层职责**：引擎不假设项目资源布局（纹理预载、字体加载由 app 显式调用）
- **日志必须走宏**：引擎代码禁止直接 printf/cout，一律 `ENGINE_LOG_INFO/WARN/ERROR/WARN_ONCE`
  （见 `src/core/log/LogMacros.h`，换日志系统只需改该映射头或编译定义覆盖）

## 构建

### 前置要求
- CMake 3.22+、C++17
- macOS: Xcode 命令行工具
- Vulkan 后端（可选）：`brew install molten-vk vulkan-loader vulkan-headers glslang`
  （找不到则自动降级为仅 GL 后端；SPIR-V 由构建期 glslangValidator 编译）

### 构建命令

```bash
# 推荐：CMake Presets（mac-clang / linux-gcc / win-msvc，另有 *-gl-only）
cmake --preset mac-clang && cmake --build --preset mac-clang

# 等价的手动命令
cmake -S . -B build -G Xcode
cmake --build build
```

- 可执行文件：`build/app/Debug/my_app`（引擎库产物：`build/src/Debug/libengined.a`）
- **GL-only 构建**：`-DENGINE_WITH_VULKAN=OFF`（无 Vulkan SDK 时自动降级）；
  Vulkan 后端启用但缺 `glslangValidator` 时 configure 直接报错
- 多平台构建入口统一走 `CMakePresets.json`；`VULKAN_SDK` 环境变量会被自动探测

### 打包

```bash
scripts/package_mac.sh        # macOS：dist/MyDuck.app
powershell -ExecutionPolicy Bypass -File scripts/package_win.ps1   # Windows：dist/MyDuck-win(.zip)
```

### 回归测试

```bash
scripts/regression_check.sh   # 一键回归：增量构建 + 数值断言 + 双后端冒烟（约 1-3 分钟）
```

| 用例 | 验什么 |
|------|--------|
| `tests/model_skin_check.py` | 蒙皮拉伸数值回归：解析 res/model/character_rigged.glb，按其自身骨架/动画跑 LBS，断言各区域边拉伸比阈值（踝区 ≤1.05 等）。改权重/重导出模型后必跑 |
| `--anim-demo --anim --exit-after=95` | 骨骼动画路径冒烟（加载/播放/析构/缓存落盘） |
| `--pick-test` | 第 40 帧自动拾取自检 |
| `--backend=vulkan --exit-after=95` | VK 后端冒烟（脚本自动设 DYLD 指向 homebrew 的 MoltenVK；未启用时回退 GL） |

显示效果问题的排查纪律：**不截图人眼对比，用确定性像素回读**——
`--pixel-probe="u,v;u,v"`（归一化左上原点坐标，可多点）+ `--probe-frame=N`，
第 N 帧打印每点精确 RGBA+深度；深度区分「谁的表面」，同深度=同一表面，
配合 `--dump-frame` 的 PPM（精确像素值）用脚本分析数字。改贴图做对照实验
（如涂色验证采样来源）时必须备份原文件并当场还原。

失败标准：任何用例退出码非 0。新增回归用例往 `regression_check.sh` 里加 `run_case` 行。

### 运行

**项目不使用运行时环境变量**：后端与所有调试开关一律走命令行参数（或 UI 面板）。
构建期例外只有 `VULKAN_SDK`（CMake 探测 SDK 位置）。

```bash
# OpenGL 后端（默认）
./build/app/Debug/my_app

# Vulkan 后端（macOS 开发期需 DYLD 路径让 GLFW 找到 loader；打包时 Frameworks 内嵌解决）
DYLD_LIBRARY_PATH=/opt/homebrew/lib ./build/app/Debug/my_app --backend=vulkan

# 后端选择优先级：--backend 参数 > backend.cfg（0=GL / 1=VK，已 gitignore）> 默认 GL
```

常用命令行参数：

| 参数 | 作用 |
|------|------|
| `--backend=opengl\|vulkan` | 选后端（宿主职责，引擎不读） |
| `--probe` | 第 30 帧回读采样点并打印（GL 调试） |
| `--dump-frame=N` | 第 N 帧整帧导出 PPM（GL→frame_gl.ppm / VK→frame_vk.ppm） |
| `--exit-after=N` | 跑 N 帧正常退出（冒烟/回归，验析构与缓存落盘） |
| `--resize-at=N` | 第 N 帧改窗口尺寸（swapchain 重建回归） |
| `--clip=N` | 剖切平面 |
| `--debug-log` | stdout 无缓冲 + 崩溃 backtrace |
| `--stress=N` | N 只鸭子压测（纯 draw call 压力） |
| `--mt=N` / `--mt-stats` | 多线程录制工作线程数（N 个池线程，主线程只提交+等待）/ 分段计时（性能数据需关验证层） |
| `--frame-stats` | 每 60 帧输出 cull+sort / record 耗时 |
| `--anim-demo` / `--anim` / `--anim-static` | 骨骼动画：加载 / 播放 / 静态 bind pose（多片段模型默认播名字含 walk 的片段，无则第一个） |
| `--pick-test` | 第 40 帧自动拾取一次（自检） |
| `--shadow-demo` / `--pbr-demo` / `--pbr-tex` / `--courtyard` | 各测试场景 |
| `--alpha-demo` / `--alpha=N` | 透明排序 / 指定透明度 |
| `--display-mode=N` / `--sel-style=N` / `--xray` / `--cull-off` | 显示与剔除开关 |
| `--viewport-cams` | 多相机多视口 |

Vulkan 验证层：Debug 构建默认开，走 `DeviceDesc::enableValidation`（无环境变量开关）。
管线缓存固定写 `res/shaders_vk/pipeline_cache.bin`（已 gitignore）。

## 目录结构

```
app/                    -- app 层（编译进 my_app）
  main.cpp              -- 窗口创建（按后端选 GL 上下文 / NO_API）、ImGui 初始化、场景组装
  DebugPanel.h/cpp      -- ImGui 渲染调试面板（后端信息 / Pass 开关 / RHI 开关）
src/                    -- 引擎层（engine 静态库）
  CMakeLists.txt        -- engine 库定义 + Vulkan 检测 + SPIR-V 构建规则
  rhi/                  -- RHI 抽象层（Vulkan 语义设计，详见 docs/架构设计.html）
    RhiTypes.h            句柄/描述符/UniformValue（bgfx 风格每-draw uniform 块）
    IRenderDevice.h       设备：资源创建 + beginFrame/endFrame + onResize
    IDeviceContext.h      命令录制：beginRenderPass → bindPipeline → setUniform → draw
                          + v5 DrawList 执行（beginStep/executePackets/endStep/secondary）
    detail/DrawList.h     v5 数据驱动录制契约：固定 7 槽（SS_Shadow..SS_Overlay）
                          + FrameAllocator（帧内四段 U/B/I/P 线性分配）
    RHIFactory.h/cpp      后端工厂
    gl/                   OpenGL 后端（GLDevice / GLCommandList，"翻译器"实现）
    vk/                   Vulkan 后端（VulkanDevice / VkCommandList，"直译"实现，M3 ✅）
  core/
    math/                 自定义 Matrix 类
    log/LogMacros.h       日志宏映射点（换项目时只改这里）
    taskQueue.h           任务队列（未大量使用）
  render/
    RenderSystem.*        顶层编排（Pass 循环、输入事件、RHI 设备持有）
    RenderSettings.h      渲染管线级开关（Pass 跳过 / RHI 开关 / vsync）
    scene.* / camera/     场景容器、轨道相机（camera.h）+ 控制器
    shader.* / image.*    GLSL 缓存（GL 后端用）、纹理管理（stb）
    FontManager.* / Light.h
    model/                Assimp 模型加载、骨骼动画；MeshPass（原 RenderPass，网格级策略）
    pass/                 帧级 Pass（GL 专属实现）：ShadowPass/NormalPass/SkyPass/PickPass
    object/               Line / Sky / Text / ImageRectangle 可绘制对象
res/
  shaders/                GLSL（GL 后端，无扩展名 vert_xxx/frag_xxx）
  shaders_vk/             GLSL（Vulkan 变体，.vert/.frag → 构建期编译为 .spv）
  textures/ font/ model/  资源
docs/架构设计.html        分层、边界、机制设计（浏览器打开）
docs/架构图解.html        一屏一张大图，一次讲清一个机制（浏览器打开）
```

## 文档约定（只有两份）

docs 下**只保留两份 HTML**，不再维护 .md：

| 文档 | 唯一职责 |
|------|---------|
| `docs/架构设计.html` | 系统分几层、每层干什么、边界、关键机制怎么写 |
| `docs/架构图解.html` | 一屏一张大图，一次讲清一件事（流程 / 包含关系 / 线程与对象） |

写文档的规矩：

1. **不新增文档文件**：内容只能写进这两份 HTML，不要新建 .md 或其他文件。
2. **设计写进架构设计**，图解放架构图解；两份互相引用用链接。
3. **大白话优先**：表格、短句、短列表；不用表情符号、不堆术语。

图解（架构图解.html）的硬要求：

1. **一屏一个机制**：每张图必须在一屏内看完，不出现滚动条；窗口缩放时用 SVG 自适应。
2. **配色克制**：全局只有一个强调色（Vulkan 对象用紫 `#a98bff`），其余全部中性灰；
   非 VK 对象用虚线边框区分，不用第二种颜色；不要给每类东西各配一色。
3. **不写废话**：不要"本页讲什么 / 点击左边切换 / 记住就够"这类说明性套话；
   图上只留结论、数量和关系。目录/标题不写标语。
4. **布局**：左侧目录 + 右侧铺满；目录可收起（☰ 或 `[`）；← → 切换（提示不必写在界面上）。

## 渲染管线

**GL/VK 同一序列**（去后端化后 render 层零分支）：
renderFrame → beginFrame → 组装统一帧任务表（拾取 → 阴影 RT → 清屏+地面 → 不透明块×k → 天空盒 →
透明块×m → 选中 → UI overlay；顺序即执行顺序，无"主列表特殊元素"）→ dispatchFrameTasks 唯一分发
（并行=每任务一条录制单元；串行/多视口=内联主列表；拾取回读留在分发后主线程）→ endFrame → present。
GL 的 sRGB 编码、视口换算、深度语义（纯深度 Pass 走 Reversed-Z）由 GLCommandList 在
Pass 边界处理；业务层只调 RHI 接口。

**多线程录制只对 Vulkan 成立**：GL 单上下文同一时刻只能一个线程持有，GL 路径固定串行
（分发门禁要求 `capabilities().maxParallelRecordings > 1` 且对象 >64；多视口含 tile 状态任务强制串行）；同一份业务代码，GL 只是不拆批，画面一致。
录制走**任务模型**：一帧场景 = 一份平坦任务列表（①阴影 ②清屏+地面 ③不透明块×k ④天空
⑤透明块×m ⑥选中叠加），顺序即执行顺序；所有绘制同等对待，无特殊标志。串行 = 同一份列表
逐个内联；并行 = 全部任务交线程池（每任务一条 work 命令列表，VK 一次 submit 内按提交顺序执行），
主线程只 submit + waitAll 一次。线程池是帧级服务：**RenderSystem 唯一持有**（mtThreads 个
工作线程，不再 n-1），各 pass 经 `Pass::record` 的 `pool` 参数借用，不存储、不归属单个 pass。

### RHI 使用模式

```cpp
auto* device = RenderSystem::getInstance().rhiDevice();   // 可能为空（后端未启用）
auto* cmd = device->immediateContext();   // 录制上下文（v5 另有 deferred 上下文做 secondary 并行翻译）
device->beginFrame();
cmd->beginRenderPass(desc);        // Vulkan: swapchain framebuffer；GL: FBO 直通
cmd->bindPipeline(pipe);           // 管线 = 着色器文件名 + 顶点布局 + 状态（创建期烘焙）
cmd->setUniform("uMatrixMVP", v);  // GL: glUniform；VK: push constant（固定布局）
cmd->bindVertexBuffer(vb);  cmd->bindIndexBuffer(ib);
cmd->drawIndexed(n);
cmd->endRenderPass();
device->endFrame();
```

### 后端差异速查

| 事项 | GL | Vulkan |
|------|----|--------|
| 着色器 | res/shaders/（GLSL 直编） | res/shaders_vk/（GLSL→SPIR-V 构建期） |
| uniform | glUniform 按名 | push constant 固定布局（MVP@0 mat4 / color@64 vec4）+ 绘制数据走 set0 帧内环 |
| 纹理/描述符 | 绑纹理单元 | 每张纹理自带描述符集（set1..4 各一个槽），绘制期不更新描述符 |
| 颜色空间 | 默认帧缓冲 `GL_FRAMEBUFFER_SRGB`（Pass 边界自动开关）+ 颜色纹理 `GL_SRGB8_ALPHA8` | sRGB 交换链 + `Format::RGBA8_SRGB` 颜色纹理 |
| Pass 边界状态 | 保存/恢复（GLCommandList，含 sRGB/视口） | 天然隔离 |
| 深度语义 | 常规 Pass GL 约定；纯深度 Pass（阴影）内部转 Reversed-Z 与 VK 一致 | 全局 Reversed-Z（1=近/0=远） |
| 字体/文字 | FreeType→SDF 图集→RHI 纹理（两端同一实现） | 同左 |

## 关键单例

`RenderSystem::getInstance()` / `TextureMng::getInstance()` / `Light::GlobalLight()` / `TaskQueue::instance()`

## 重要约定

- **构造函数禁止 GL/Vulkan 调用**：GPU 资源一律绘制期经 RHI 惰性创建
  （BaseDraw 构造只分配对象 ID；后台解析线程因此两端通用）
- **销毁顺序**：main 必须在 `glfwTerminate()` 之前调用 `RenderSystem::shutdown()`；
  单例静态析构发生在窗口销毁之后，此时析构 Vulkan 设备会崩溃（A3 教训）
- **GL Pass 边界状态保存/恢复**：Vulkan 语义的 Pass 不允许泄漏状态给周边
  （GLCommandList::beginRenderPass/endRenderPass 实现，历史教训见 docs）
- **Vulkan 命名**：`Vk*` 前缀**只属于 Vulkan SDK 的类型**（`VkDevice` / `VkCommandPool` / `VkCommandBuffer` …）。
  引擎自己的 Vulkan 后端类一律用 `Vulkan*` 前缀：`VulkanDevice` / `VulkanCommandList` /
  `VulkanMemoryAllocator` / `VulkanFrames` / `VulkanDescriptors` / `VulkanPipelines` / `VulkanSwapchain` / `VulkanCaps`。
  RHI 抽象用 `I*`（v4 Diligent 对齐：`IRenderDevice` / `IDeviceContext` /
  `PipelineStateHandle` / SRB `ShaderBindingHandle`）。这样看代码能一眼分清「我们的类」和「SDK 对象」
- **uniform 名称**：遗留拼写 `uMaterail` 保留，改时需同步 GLSL
- **几何着色器**：MoltenVK 不支持，`model_multiview.geom` 的替代方案见 docs
- **路径字符串一律 UTF-8**（A4）：引擎接口的路径 `std::string` 按 UTF-8 解释；
  打开文件必须走 `core/fs/FilePathUtil`（Windows 宽字符边界），
  Assimp 用 `Utf8IOSystem`；禁止 `path::string()` 往返（Windows 上是 ACP，
  中文路径会坏），需要字符串时用 `engine::fs::utf8FromPath`
- 部分历史代码注释为 GBK 编码，macOS 下显示乱码（编辑时用 ASCII 锚点匹配）

## 宿主接 ImGui（Vulkan）注意

`DeviceDesc.msaaSamples > 1` 时，宿主初始化 ImGui 必须设置
`ImGui_ImplVulkan_InitInfo::MSAASamples`（值取 `nativeHandles().msaaSamples`），
否则 ImGui 管线采样数与 MSAA 附件不匹配，每帧验证层报错。

## 已知限制

- 骨骼动画模型 RHI 路径未实现（动画模型不入解析缓存，绘制时跳过并告警）
- ImGui Vulkan backend 已接入，VK 模式面板可见（B1 动态渲染模式）
- 仅 1 个全局平行光 / 无 PBR
- 回读行序差异：VK row0=画面顶 / GL row0=画面底，拾取与 RT 验证设施按后端镜像（契约层待统一）
- 纹理资源 96MB 未用 Git LFS
