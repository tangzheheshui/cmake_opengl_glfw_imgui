#include "log/LogMacros.h"
#include "RenderSystem.h"
#include "render/scene.h"
#include "model/model.h"
#include "image.h"
#include "camera/camera.h"
#include "camera/CameraController.h"
#include "FontManager.h"
#include "rhi/RHIFactory.h"
#include "rhi/IRHIDevice.h"
#include "rhi/IRHICommandList.h"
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
//   beginFrame → RHI 场景（含阴影/拾取/叠加/UI）→ endFrame → present
// 零后端分支：GL 的 sRGB 等状态由 GLCommandList 在 Pass 边界处理。
void RenderSystem::renderFrame() {
    if (!m_rhiDevice) {
        // 设备创建失败的退化路径：宿主 UI 自行绘制
        if (m_overlayFn) m_overlayFn(nullptr);
        return;
    }
    // V3-0：beginFrame 失败（swapchain 过期/重建中）= 本帧跳过全部录制
    if (!m_rhiDevice->beginFrame()) return;

    // B4/D2 验证设施：渲染在帧内录制，回读推迟到下一帧（上一帧已提交）
    rhi::IRHICommandList* cmd = m_rhiDevice->commandList();
    m_pickPass.record(cmd, m_rhiDevice, mCurScene.get(), &m_settings);
    rhi::RenderPassDesc rpLoad;
    rpLoad.clearColor = false;
    rpLoad.clearDepth = false;
    // 线程池是帧级服务：RenderSystem 唯一持有，各 pass 经 record() 参数借用（不存储）
    m_scenePass.record(cmd, m_rhiDevice, mCurScene.get(), &m_settings, threadPool());
    drawOverlay(cmd, rpLoad);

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

// 多线程录制的线程池：mtThreads 个工作线程（不再 n-1——主线程只提交+等待，
// 池内 N 个线程就是 N 路并行录制）。唯一持有点是 RenderSystem；
// 各 pass 经 Pass::record 的 pool 参数借用，不存储、不归属任何单个 pass。
ThreadPool* RenderSystem::threadPool() {
    const int need = m_settings.mtThreads;
    if (need <= 1) return nullptr;
    if (!m_threadPool || m_threadPool->threadCount() < need) {
        m_threadPool = std::make_unique<ThreadPool>(need);
    }
    return m_threadPool.get();
}

// RHI_AUTOTEST=1：自动化交互自检（选中 → 换材质 → 点空白取消选中）


// UI/验证叠加（独立 render pass，load 保留场景颜色与深度）
void RenderSystem::drawOverlay(rhi::IRHICommandList* cmd, const rhi::RenderPassDesc& rpLoad) {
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
