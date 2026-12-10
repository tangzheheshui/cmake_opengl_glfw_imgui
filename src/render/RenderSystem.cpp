#include "log/LogMacros.h"
#include "RenderSystem.h"
#include "rhi/RHIFactory.h"
#include "render/scene.h"
#include "render/Light.h"
#include <glm/gtc/type_ptr.hpp>
#include "object/Sky.h"
#include "model/model.h"
#include "image.h"
#include "camera/camera.h"
#include "camera/CameraController.h"
#include "FontManager.h"
#include "rhi/RHIFactory.h"
#include "rhi/IRHIDevice.h"
#include "rhi/IRHICommandList.h"
#include "color/ColorSpace.h"
#include "fs/FilePathUtil.h"
#include <cstdlib>
#include <algorithm>
#include <cstring>
#include <chrono>
#include <thread>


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

    // E4：LOD 演示开关（默认关，不影响既有画面）
    if (const char* e = std::getenv("RHI_LOD")) {
        m_settings.lodEnabled = (std::atoi(e) != 0);
    }

    // ������ɫ��
    // A4: rootPath 约定为 UTF-8；Windows 上 path(std::string) 按 ACP 解释会错，
    // 统一走 pathFromUtf8（引擎内路径字符串 = UTF-8）
	// ��ʼ������
    mCurScene->init();

    // C1b：设备由宿主创建并传入（DeviceDesc 契约，见 app/main.cpp）；
    // 引擎不读 RHI_BACKEND、不持有窗口
    m_testBench.init(m_rhiDevice);
    m_pickPass.setSizes(m_frameW, m_frameH, m_windowW, m_windowH);   // RHI_CHURN=<N> 时执行（验证设施）
    return true;
}



// ---- V3-0 验证设施：RHI_CHURN=<N> 纹理创建/销毁压测 ----
// 每轮 beginFrame → 创建 8 张 64x64 纹理 → 逐帧 destroy → endFrame；
// 结束后等 GPU 空闲，验证：销毁队列正确清空、（VK）验证层 0 error、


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
    runAutoTest();                  // RHI_AUTOTEST=1：交互自检
    m_testBench.runFrame(cmd, m_rhiDevice);
    m_pickPass.run(cmd, m_rhiDevice, mCurScene.get(), &m_settings);
    rhi::RenderPassDesc rpLoad;
    rpLoad.clearColor = false;
    rpLoad.clearDepth = false;
    m_scenePass.record(cmd, m_rhiDevice, mCurScene.get(), &m_settings);
    drawOverlay(cmd, rpLoad);

    m_rhiDevice->endFrame();
    m_rhiDevice->present();   // GL: 宿主 swapBuffers 回调 / VK: vkQueuePresentKHR

    // E3：剔除统计（每 120 帧一次，低频观测；RHI_CULL_STATS=1 才输出）
    {
        static int s_cullLogFrame = 0;
        if (mCurScene && std::getenv("RHI_CULL_STATS") && ++s_cullLogFrame % 120 == 0) {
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



// RHI_AUTOTEST=1：自动化交互自检（选中 → 换材质 → 点空白取消选中）
// 逐帧状态机；requestPick 异步（下一帧回读），帧号留有回读余量。
void RenderSystem::runAutoTest() {
    static bool enabled = (std::getenv("RHI_AUTOTEST") != nullptr);
    static int frame = 0;
    if (!enabled) return;
    if (++frame == 40) {
        m_pickPass.requestPick(m_windowW / 2.0, m_windowH * 0.45);   // 点默认鸭子（屏幕中间）
        ENGINE_LOG_INFO("[AUTOTEST] 点击鸭子");
    } else if (frame == 44) {
        ENGINE_LOG_INFO("[AUTOTEST] 选中结果 selectedId=%u", m_settings.selectedId);
    } else if (frame == 46) {
        if (m_settings.selectedId != 0 && mCurScene) {
            for (auto& obj : mCurScene->GetObjs()) {
                auto model = std::dynamic_pointer_cast<Model>(obj);
                if (model && model->GetID() == m_settings.selectedId) {
                    const std::string base = m_settings.assetRoot + "/res/textures/pbr/Bamboo001C_1K-JPG";
                    model->setPbrTexture("albedo",     base + "_Color.jpg");
                    model->setPbrTexture("normal",     base + "_NormalGL.jpg");
                    model->setPbrTexture("metalrough", base + "_MetalRough.jpg");
                    model->setPbrTexture("ao",         base + "_AmbientOcclusion.jpg");
                    model->setMetallic(1.0f);
                    model->setRoughness(1.0f);
                    ENGINE_LOG_INFO("[AUTOTEST] 换材质(竹子)完成 id=%u", m_settings.selectedId);
                    break;
                }
            }
        }
    } else if (frame == 50) {
        m_pickPass.requestPick(m_windowW * 0.97, m_windowH * 0.05);   // 点空白（右上角天空）
        ENGINE_LOG_INFO("[AUTOTEST] 点击空白");
    } else if (frame == 54) {
        ENGINE_LOG_INFO("[AUTOTEST] 取消选中结果 selectedId=%u（应=0）", m_settings.selectedId);
    }
}



// 多视口（RHI_VIEWPORTS=2 左右 / 4 四分）：逐 tile 切 viewport/scissor 重绘；




// 多线程拆批（方案 C）：阴影 → 附加列表0（先提交）；不透明 → 附加列表1..N；




// UI/验证叠加（独立 render pass，load 保留场景颜色与深度）
void RenderSystem::drawOverlay(rhi::IRHICommandList* cmd, const rhi::RenderPassDesc& rpLoad) {
    cmd->beginRenderPass(rpLoad);
    m_testBench.recordOverlay(cmd, m_settings);
    if (m_overlayFn) {
        cmd->setSrgbWrite(false);   // GL：关 sRGB 写编码，保持 ImGui 字节外观
        m_overlayFn(cmd);
    }
    cmd->endRenderPass();
}

// ---- B4 验证设施（RHI_RT_TEST=1）：离屏 RT 渲染 → 同步回读 ----
// 两阶段状态机：阶段 0 在帧内渲染冒烟三角形到 128x128 RT；
// 阶段 1（下一帧，VK 上一帧命令已提交完成）readbackTexture 回读，
// 打印中心/角落像素并与 GL 后端交叉比对。
// RT 颜色格式 = BGRA8_SRGB（与管线烘焙格式兼容，见 stage 0 注释），
// 双端存储/回读字节均为 sRGB 编码 + BGRA 序：
//   中心 ≈ <B>,<G>,<R>,255 = 213,141,122（顶点色线性插值后 sRGB 编码，60% 高处）


// ---- D2: RHI 拾取（ID 渲染 + 回读）----
// pick RT = BGRA8_SRGB（与管线烘焙格式兼容，同 B4 约束）；ID 经 push constant
// uPickColor 直出，sRGB 编码往返在 8bit 精度下可逆（byte→linear→byte 恒等），
// alpha 通道不编码。requestPick 记录点击点：第 N 帧（runPickPass stage 0）渲染
// ID 图，第 N+1 帧（stage 1）回读 1px 解码对象 ID。
// 行序约定（B4 已知差异）：VK row0 = 画面顶（鼠标 y 直接可用）；


// V3-18：光空间矩阵 → Vulkan 深度约定
// 与 VkCommandList 的 Reversed-Z 修正同式：z' = 0.5*(w - z)，近平面 → 1、远平面 → 0。






// V3-19：主场景绘制用的光空间矩阵（与阴影 Pass 完全一致）
glm::vec3 RenderSystem::activeCameraPos() const {
    if (mCurScene) {
        if (auto cam = mCurScene->GetActiveCamera()) return cam->getPossition();
    }
    return Camera::GetCamera().getPossition();
}

Matrix RenderSystem::shadowLightVP() const {
    return m_scenePass.shadowLightVP();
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
