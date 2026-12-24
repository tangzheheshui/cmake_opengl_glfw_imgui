#include "log/LogMacros.h"
#include "RenderSystem.h"
#include "render/scene.h"
#include "model/model.h"
#include "image.h"
#include "camera/camera.h"
#include "camera/CameraController.h"
#include "FontManager.h"
#include "rhi/RHIFactory.h"
#include "rhi/IRenderDevice.h"
#include "rhi/IDeviceContext.h"
#include "fs/FilePathUtil.h"
#include <cstdlib>
#include <algorithm>
#include <chrono>

RenderSystem& RenderSystem::getInstance() {
	static RenderSystem instance;
	return instance;
}

RenderSystem::RenderSystem() {
    mCurScene = std::make_shared<Scene>();
    m_fontMng = std::make_shared<FontManager>();
}

RenderSystem::~RenderSystem() {

}

void RenderSystem::shutdown() {
    // 只销毁引擎自己的资源（先等 GPU 收尾）；设备归宿主销毁（C1b 所有权约定）
    if (m_rhiDevice) {
        m_rhiDevice->waitIdle();
        // V3-0（来自两机合并，origin 963c854）：验证/拾取用的离屏 RT 显式释放；
        // 设备析构另有兜底回收（~VulkanDevice 的 _renderTargets 循环）
        m_pickPass.shutdown(m_rhiDevice);
    }
    // 依赖 GL 上下文的对象（字体纹理等）在此释放
    m_fontMng.reset();
    mCurScene.reset();
    // 模式 2：设备由引擎创建 → 在这里销毁（调用方保证仍在窗口/上下文存活期内）
    m_ownedDevice.reset();
    m_rhiDevice = nullptr;
}

bool RenderSystem::init(const InitDesc& desc, std::string* outError) {
    // 两种所有权模式：宿主给设备（借用），或给 DeviceDesc 由引擎自建
    if (desc.device) {
        m_rhiDevice = desc.device;
    } else {
        std::string devErr;
        m_ownedDevice = rhi::RHIFactory::createDevice(desc.deviceDesc, &devErr);
        if (!m_ownedDevice) {
            if (outError) *outError = devErr.empty() ? "createDevice failed" : devErr;
            return false;
        }
        m_rhiDevice = m_ownedDevice.get();
    }
    _backend    = m_rhiDevice->backend();
    m_settings.assetRoot = desc.assetRoot;   // 面板换材质拼接贴图路径用
    m_frameW  = desc.frameWidth;
    m_frameH  = desc.frameHeight;
    m_windowW = desc.windowWidth  ? desc.windowWidth  : desc.frameWidth;
    m_windowH = desc.windowHeight ? desc.windowHeight : desc.frameHeight;
    ENGINE_LOG_INFO("[RHI] backend = %s (%s)",
                    _backend == rhi::Backend::Vulkan ? "Vulkan" : "OpenGL",
                    m_ownedDevice ? "device: engine-owned" : "device: borrowed from host");


    // ������ɫ��
    // A4: rootPath 约定为 UTF-8；Windows 上 path(std::string) 按 ACP 解释会错，
    // 统一走 pathFromUtf8（引擎内路径字符串 = UTF-8）
	// ��ʼ������
    mCurScene->init();

    // C1b：设备由宿主创建并传入（DeviceDesc 契约，见 app/main.cpp）；
    // 引擎不读后端选择、不持有窗口
    m_scenePass.setShadowPass(&m_shadowPass);
    m_pickPass.setSizes(m_frameW, m_frameH, m_windowW, m_windowH);   // RHI_CHURN=<N> 时执行（验证设施）
    return true;
}

void RenderSystem::update() {
    // E6：骨骼动画——每帧推进动画状态（骨骼矩阵在 Model::update 里算好，
    // 绘制期经 cmd->setBoneData 上传）。空实现曾是动画不动的根因之一。
    if (mCurScene) {
        for (auto& obj : mCurScene->GetObjs()) {
            obj->update();
        }
    }
}

void RenderSystem::BeginDraw() {

}
// ---- C1b：统一帧流程。宿主每帧调用一次 renderFrame() ----
// beginFrame → 组装统一帧任务表 → dispatchFrameTasks（唯一分发点）→ endFrame → present
// 帧任务表（顺序 = 执行顺序）：拾取 → 阴影 → 清屏+地面 → 不透明块×k → 天空
// → 透明块×m → 选中 → UI。所有绘制同等对待，没有"主列表特殊元素"；
// 主列表只剩设备内部的 present 屏障。零后端分支：GL 的 sRGB 等状态由
// GLCommandList 在 Pass 边界处理。
void RenderSystem::renderFrame() {
    if (!m_rhiDevice) {
        // 设备创建失败的退化路径：宿主 UI 自行绘制
        if (m_overlayFn) m_overlayFn(nullptr);
        return;
    }
    // V3-0：beginFrame 失败（swapchain 过期/重建中）= 本帧跳过全部录制
    if (!m_rhiDevice->beginFrame()) return;

    // v5：DrawList 路径（--graph=1 且本帧状态被覆盖；Build 在主线程，惰性资源在此）
    if (m_settings.useGraph && drawListEligibleThisFrame()) {
        renderFrameDrawList();
        return;
    }
    renderFrameLegacy();
}

// ---- v4 闭包路径（既有主流程，原样保留；帧图路径的对照组）----
void RenderSystem::renderFrameLegacy() {
    rhi::RenderPassDesc rpLoad;
    rpLoad.clearColor = false;
    rpLoad.clearDepth = false;

    ThreadPool* pool = threadPool();
    std::vector<FrameTask> tasks;
    bool parallelSafe = true;
    // ⓪ 拾取：GPU 段（ID 图）为任务；CPU 回读在分发后主线程做
    parallelSafe = m_pickPass.appendTasks(tasks, m_rhiDevice, mCurScene.get(), &m_settings) && parallelSafe;
    // ① 阴影深度
    parallelSafe = m_shadowPass.appendTasks(tasks, m_rhiDevice, mCurScene.get(), &m_settings) && parallelSafe;
    // ②~⑥ 清屏+地面 / 不透明块 / 天空 / 透明块 / 选中
    parallelSafe = m_scenePass.appendTasks(tasks, m_rhiDevice, mCurScene.get(), &m_settings) && parallelSafe;
    // ⑦ UI overlay（最后一个任务 = 全局最后执行；保留 GL 的 sRGB 关编码）
    tasks.push_back([this, rpLoad](rhi::IDeviceContext* list) { drawOverlay(list, rpLoad); });

    const double wallMs = dispatchFrameTasks(tasks, pool, parallelSafe);
    m_scenePass.finishStats(wallMs);
    m_pickPass.collectResult(m_rhiDevice, mCurScene.get(), &m_settings);   // 主线程回读（隔帧节奏）

    m_rhiDevice->endFrame();
    m_rhiDevice->present();   // GL: 宿主 swapBuffers 回调 / VK: vkQueuePresentKHR

    // E3：剔除统计（每 120 帧一次，低频观测；settings.cullStats 才输出）
    {
        static int s_cullLogFrame = 0;
        if (mCurScene && m_settings.cullStats && ++s_cullLogFrame % 120 == 0) {
            ENGINE_LOG_INFO("[CULL] culled=%u (frustumCull=%d)",
                            mCurScene->lastCulledCount(),
                            m_settings.frustumCull ? 1 : 0);
        }
    }
}


// 过渡别名：保留一个迭代（旧主循环入口），内部转调统一帧流程
void RenderSystem::draw() {
    renderFrame();
}

// ================= v5：DrawList 路径（--graph=1；详录见 rhi/detail/DrawList.h）=================

// 稳态判定：图路径阶段 1 只覆盖"无状态性交互"的帧。任一未覆盖状态 → 整帧走
// 闭包路径（两条路径同帧同景逐像素一致是本阶段的验收命题，宁可回退不可近似）：
//   · 选中/悬停：Model::draw 的实例分拆（E7）未 emit
//   · 线框显示模式 / 多视口 / 拾取请求：drawSelection / tile / pick 未 emit
//   · 非 Model 可绘制物（Line/Text/ImageRectangle）：emit 未写
//   · 后端未接帧图（GL）：supportsDrawList 为 false
bool RenderSystem::drawListEligibleThisFrame() const {
    // 一次性诊断：useGraph 开着却不合格时，打印首条不满足项（排障用；稳态零输出）
    static bool s_diagLogged = false;
    auto diag = [&](const char* why) {
        if (!s_diagLogged) {
            s_diagLogged = true;
            ENGINE_LOG_INFO("[DRAWLIST] 资格门禁不通过（每帧重查，此日志仅一次）：%s", why);
        }
        return false;
    };
    if (!m_rhiDevice) return diag("无设备");
    if (!m_rhiDevice->supportsDrawList()) return diag("后端未接 DrawList");
    const RenderSettings& st = m_settings;
    if (st.viewportCount > 1) return diag("多视口（VK DrawList tile 路径存在间歇性挂死，待查；GL tile 路径已验证正确）");
    // 已 emit 不再拦截：线框显示模式（D5）、拾取段（SS_Pick）、选中叠加
    //（SS_Selection）、悬停 tint（E7 实例分拆）、Line/Text——门禁仅剩
    // 多视口一项（见上）与设备级检查
    if (!mCurScene) return diag("无场景");
    // 非 Model 可绘制物不再门禁拦截：Line/Text 已 emit（BaseDraw::emitScenePacket
    // 虚分发），未覆盖类型由 emit 返回 false 在 emitSteps 内整帧回退——门禁与
    // emit 覆盖判定合一，不再两处维护。
    return true;
}

// Build（主线程，pass::emitSteps 产步产包）→ freeze → 串行翻译 → 提交呈现。
// 步序与闭包路径的任务序一致：阴影 → 清屏+地面 → 不透明 → 天空 → 透明 → UI 回调。
void RenderSystem::renderFrameDrawList() {
    static bool s_once = false;
    if (!s_once) { s_once = true; ENGINE_LOG_INFO("[DRAWLIST] 帧图（packet）路径生效"); }
    m_drawList.clear();
    m_rhiDevice->bindFrameAllocator(m_drawList.allocator);   // 本槽位后备 + 四区配置
    m_drawList.setTileCount(m_settings.viewportCount > 1 ? m_settings.viewportCount : 1);

    auto cam = mCurScene->GetActiveCamera();
    // ⓪ 拾取段（有请求才有内容；CPU 侧节流/自检与 legacy appendTasks 同源）
    // ① 阴影（均只填 tile 0 的槽——每帧一次，tile 内容在 ScenePass 逐 tile 展开）
    if (!m_pickPass.emitSteps(m_drawList, m_rhiDevice, mCurScene.get(), &m_settings)) {
        renderFrameLegacy();
        return;
    }
    m_shadowPass.emitSteps(m_drawList, m_rhiDevice, mCurScene.get(), &m_settings);
    if (!m_scenePass.emitSteps(m_drawList, m_rhiDevice, mCurScene.get(), &m_settings, cam)) {
        // 内容未覆盖（emit 未接的类型）→ 本帧整体回退闭包组装（直调，不再入
        // renderFrame——避免 eligibility 判断与 emit 判定将来漂移造成递归）。
        // Build 早已退：arena 尚未 alloc，回退安全。
        renderFrameLegacy();
        return;
    }
    {   // UI overlay：末 tile 的回调槽 SS_Overlay（恒主线程；经典 context API，自管 pass）
        rhi::RenderPassDesc rpLoad;
        rpLoad.clearColor = false;
        rpLoad.clearDepth = false;
        m_drawList.stepMutable(m_drawList.tileCount() - 1, rhi::SS_Overlay).callback =
            [this, rpLoad](rhi::IDeviceContext* c) { drawOverlay(c, rpLoad); };
    }
    m_drawList.freeze();
    dispatchPlan(m_drawList);

    m_pickPass.collectResult(m_rhiDevice, mCurScene.get(), &m_settings);   // 主线程回读（无请求时空转）
    m_rhiDevice->endFrame();
    m_rhiDevice->present();
}

// ---- v5 分发：小步串行、大步 secondary 并行翻译 ----
// primary 每个步开一次 render pass 实例（首用布局转换只发生一次）；大步的
// packets 切成 W 段，每个 worker 录一段 secondary（继承附件格式），主线程
// 按段序 executeCommands 拼接 = 恢复 packet 全序。并行只在"翻译"这一层，
// 执行仍是同一次 submit 内按序——与 legacy 的"并行录制、串行执行"同语义。
void RenderSystem::dispatchPlan(rhi::DrawList& list) {
    rhi::IDeviceContext* primary = m_rhiDevice->immediateContext();
    ThreadPool* pool = threadPool();
    const bool mt = pool && m_rhiDevice->capabilities().maxParallelRecordings > 1;

    for (uint32_t i = 0; i < list.stepCount(); ++i) {   // 线性步 = tile-major（tile × 槽）
        const rhi::RenderStep& step = list.stepAt(i);
        if (rhi::DrawList::emptyStep(step)) continue;   // 空槽不开 render pass
        if (step.isCallback()) { step.callback(primary); continue; }

        const uint32_t n = static_cast<uint32_t>(step.draws.size());
        // 仅标准不透明步拆批（透明步/纯深度步在 secondary 下存在 ~5% 灰度差异、
        // 0 validation error，Build 期已标 allowParallel=false 走串行——待查）。
        const bool useSecondary = mt && n > 64
                               && m_rhiDevice->capabilities().maxParallelRecordings > 1
                               && step.allowParallel;
        if (useSecondary) {
            // freeze 后主线程分发前的 Record 期决策：本步内容经 secondary 提供
            list.stepAt(i).secondaryContents = true;
        }
        primary->beginStep(step);   // 一步一个 render pass 实例（secondary 步设 contents 标志）
        if (useSecondary) {
            ensureWorkerContexts(pool->threadCount());
            const int W = pool->threadCount();
            const uint32_t per = (n + W - 1) / W;
            std::vector<std::pair<uint32_t, uint32_t>> ranges;   // [begin, end)
            for (int w = 0, b = 0; w < W && b < static_cast<int>(n); ++w) {
                const uint32_t e = (b + per < n) ? b + per : n;
                ranges.push_back({ static_cast<uint32_t>(b), e });
                b = static_cast<int>(e);
            }
            m_collect.assign(ranges.size(), nullptr);
            for (size_t wi = 0; wi < ranges.size(); ++wi) {
                const int w = static_cast<int>(wi);
                pool->submit([this, wi, w, rng = ranges[wi], &list, &step](int) {
                    rhi::IDeviceContext* ctx = m_workerCtxs[w];
                    ctx->beginSecondary(step);
                    ctx->executePackets(list, &step.draws[rng.first], rng.second - rng.first);
                    ctx->endSecondary();
                    m_collect[wi] = ctx;   // 段序 = wi 序（静态连续分段）
                });
            }
            pool->waitAll();
            // 按段序拼接 secondary（静态分段 → 段序即 packet 序）
            for (size_t k = 0; k < ranges.size(); ++k)
                primary->executeSecondary(m_collect[k]);
        } else if (n > 0) {
            primary->executePackets(list, step.draws.data(), n);   // 串行直录
        }
        primary->endStep();
    }
}

// 多线程录制的线程池：数量跟随 settings.mtThreads（P2 修复：旧版只增不减，
// 面板 8→2 后仍按 8 路分段）。数量变化即重建——线程创建有代价，但只在改
// 设置的那一帧发生，稳态零成本；重建时机在帧首（上一帧 dispatch 已 waitAll），
// 无任务在飞，join 安全。唯一持有点是 RenderSystem；各 pass 经 Pass::record
// 的 pool 参数借用，不存储、不归属任何单个 pass。
// 按 maxParallelRecordings 裁剪（与 dispatchFrameTasks 门禁同一份能力依据）：
// GL（=1）永不建池；VK 封顶硬件能力——顺带挡掉 --mt=100 这类值把分段数
// 和上下文数（每条 2×1MB 环）撑爆的路径。
ThreadPool* RenderSystem::threadPool() {
    const uint32_t cap = m_rhiDevice ? m_rhiDevice->capabilities().maxParallelRecordings : 1;
    int need = m_settings.mtThreads;
    if (cap > 1 && need > static_cast<int>(cap)) need = static_cast<int>(cap);
    if (cap <= 1 || need <= 1) {
        m_threadPool.reset();   // 串行（或后端不支持并行录制）：池即回收
        return nullptr;
    }
    if (!m_threadPool || m_threadPool->threadCount() != need) {
        m_threadPool = std::make_unique<ThreadPool>(need);
    }
    return m_threadPool.get();
}

// ---- 帧级统一分发（唯一入口；ScenePass 旧的内部分发已删除）----
// 并行 = 录制单元够（acquireRecordUnits/recordUnit，按创建序一次 submit）；
// 不够、池不存在或 parallelSafe=false（多视口 tile 状态任务）= 整帧内联主列表。
// 两条路径同一份任务闭包，画面逐像素一致。
double RenderSystem::dispatchFrameTasks(std::vector<FrameTask>& tasks,
                                        ThreadPool* pool, bool parallelSafe) {
    if (tasks.empty()) return 0.0;
    const auto t0 = std::chrono::high_resolution_clock::now();
    rhi::IDeviceContext* ctx = m_rhiDevice->immediateContext();
    // 帧级能力门禁（P0/P1）：maxParallelRecordings==1 的后端（GL）整帧必须串行
    // ——GL 上下文只在主线程 current，worker 线程上的 GL 调用全部静默丢失。
    // 此前门禁只在 ScenePass 拆块处，GL + mtThreads>1 时帧任务照样进池（画面丢）。
    const bool parallel = pool && parallelSafe
        && m_rhiDevice->capabilities().maxParallelRecordings > 1;
    if (parallel) {
        // v4（Diligent 语义）：deferred 上下文跟段走——每段一条常驻上下文，
        // 段数 == 池线程数（每帧每条上下文至多录一段，claimThread 的单线程
        // 检查依赖这一点）。注意不是"跟线程走"：池是共享队列，线程与段不
        // 保证一一对应；改动态领取（chunk >> 线程数）时须同步改上下文归属
        //（secondary cmd buffer 或每线程多缓冲），否则同一上下文会被重复录制。
        // FinishCommandList 封包后，主线程按段序 executeCommandLists
        //（m_collect 槽位即段号，数组序 = 执行序）。
        ensureWorkerContexts(pool->threadCount());
        // v4：连续分段指派——每段一段连续任务、一个命令缓冲。段序 = 任务序，
        // 提交数组按段序排 = 执行序正确；分段不跨任务边界。
        const int W = pool->threadCount();
        const int n = static_cast<int>(tasks.size());
        const int per = (n + W - 1) / W;
        std::vector<std::pair<int, int>> ranges;   // [begin, end)
        for (int w = 0, b0 = 0; w < W && b0 < n; ++w) {
            const int c = std::min(per, n - b0);
            ranges.push_back({ b0, b0 + c });
            b0 += c;
        }
        m_collect.assign(ranges.size(), nullptr);
        for (size_t wi = 0; wi < ranges.size(); ++wi) {
            const int w = static_cast<int>(wi);
            pool->submit([wi, rng = ranges[wi], w, &tasks, this](int) {
                rhi::IDeviceContext* c = m_workerCtxs[w];
                for (int i = rng.first; i < rng.second; ++i) tasks[i](c);
                m_collect[wi] = c->finishCommandList();   // 段末封包一次（含尾部屏障）
            });
        }
        pool->waitAll();
        ctx->executeCommandLists(static_cast<uint32_t>(m_collect.size()),
                                 m_collect.data());
    } else {
        for (auto& t : tasks) t(ctx);
    }
    return std::chrono::duration<double, std::milli>(
        std::chrono::high_resolution_clock::now() - t0).count();
}

// ---- V3-15 契约补全：主帧缓冲采样数（声明见 RenderSystem.h）----
uint32_t RenderSystem::mainTargetSamples(const rhi::IRenderDevice* device) {
    if (!device) return 1;
    rhi::IRenderDevice::NativeHandles nh;
    return device->nativeHandles(nh) ? nh.msaaSamples : 1;
}

// v4：每段一条常驻 deferred 上下文（段数 = 池线程数；GL 走不到这里——
// 帧级能力门禁在 dispatchFrameTasks，GL + mtThreads>1 也恒串行）
void RenderSystem::ensureWorkerContexts(int n) {
    while (static_cast<int>(m_workerCtxs.size()) < n)
        m_workerCtxs.push_back(m_rhiDevice->createContext(true));
}

// RHI_AUTOTEST=1：自动化交互自检（选中 → 换材质 → 点空白取消选中）


// UI/验证叠加（独立 render pass，load 保留场景颜色与深度）
void RenderSystem::drawOverlay(rhi::IDeviceContext* cmd, const rhi::RenderPassDesc& rpLoad) {
    cmd->beginRenderPass(rpLoad);
    if (m_overlayFn) {
        cmd->setSrgbWrite(false);   // GL：关 sRGB 写编码，保持 ImGui 字节外观
        m_overlayFn(cmd);
    }
    cmd->endRenderPass();
}

glm::vec3 RenderSystem::activeCameraPos() const {
    if (mCurScene) {
        if (auto cam = mCurScene->GetActiveCamera()) return cam->getPossition();
    }
    return Camera::GetCamera().getPossition();
}

Matrix RenderSystem::shadowLightVP() const {
    return m_shadowPass.shadowLightVP();
}

void RenderSystem::preloadTextures(const std::string& dirPath) {
    // A4: dirPath 按 UTF-8 解释（Windows 宽字符目录遍历）
    loadTexture(engine::fs::pathFromUtf8(dirPath));
}

void RenderSystem::loadTexture(const std::filesystem::path& dirPath) {
    for (const auto& entry : std::filesystem::directory_iterator(dirPath)) {
        if (entry.is_directory()) {
            loadTexture(entry.path());
        }
        else if (entry.is_regular_file()) {
            auto extension = entry.path().extension().string();
            if (extension == ".png" || extension == ".jpg" || extension == ".tga") {
                // A4: 资源键与打开路径统一为 UTF-8
                auto filename = engine::fs::utf8FromPath(entry.path());
                TextureMng::getInstance().loadTexture(filename);
            }
        }
    }
}

void RenderSystem::onMouseMiddleScroll(double x, double y) {
    auto cameraController = mCurScene->GetActiveCameraController();
    cameraController->onMouseScale(y);
}

void RenderSystem::onMouseLeftDown(double x, double y) {
    mMouseState.isMouseLeftPressed = true;
    mMouseState.pressPos =  mMouseState.lastPos = {x, y};
    mMouseState.pressTime = std::chrono::high_resolution_clock::now();
}

void RenderSystem::onMouseLeftUp(double x, double y) {
    mMouseState.isMouseLeftPressed = false;
    
    // 点击的时间间隔
    auto releaseTime = std::chrono::high_resolution_clock::now();
    double duration = std::chrono::duration<double, std::milli>(releaseTime - mMouseState.pressTime).count();

    // 计算移动距离
    double dx = x - mMouseState.pressPos.x;
    double dy = y - mMouseState.pressPos.y;
    double distance = std::sqrt(dx * dx + dy * dy);

    // 判断是否为 Click（时间短 & 移动距离小）
    ENGINE_LOG_INFO("[CLICK] release dur=%.1fms dist=%.1fpx at(%.0f,%.0f)", duration, distance, x, y);
    if (duration < 300 && distance < 20) {  // 300ms内 & 移动 < 20 像素（放宽，点小模型手抖也能选中）
        ENGINE_LOG_INFO("Click detected at (%.1f, %.1f)", x, y);
        m_pickPass.requestPick(x, y);   // D2: RHI 拾取（两端同一 ID 图路径）
    }
}

void RenderSystem::onMouseRightDown(double x, double y) {
}

void RenderSystem::onMouseRightUp(double x, double y) {
}

void RenderSystem::onMouseMiddleDown(double x, double y) {
}

void RenderSystem::onMouseMove(double x, double y) {
    // D8 悬停：光标移动 ≥ 3px 记为悬停候选（每帧节流判断；拖拽中不悬停拾取）
    m_pickPass.setHover(x, y);
    if (!mMouseState.isMouseLeftPressed) {
        return;
    }

    float xoffset = x - mMouseState.lastPos.x;
    float yoffset = y - mMouseState.lastPos.y;
    mMouseState.lastPos = {x, y};

    float sensitivity = 0.1f;
    xoffset *= sensitivity;
    yoffset *= sensitivity;
    
    auto cameraController = mCurScene->GetActiveCameraController();
    cameraController->onMouseDrag(xoffset, yoffset);
}

void RenderSystem::onWindowSizeChanged(int x, int y) {
    if (m_rhiDevice) {
        m_rhiDevice->onResize(x, y);   // Vulkan: swapchain 重建
    }
    
    auto camera = mCurScene->GetActiveCamera();
    camera->setViewport(x, y);
}
