// RenderSYstem

#pragma once
#include <memory>
#include <string>
#include <vector>
#include <filesystem>
#include <functional>
#include "core/threadPool.h"
#include "RenderSettings.h"
#include "rhi/RhiTypes.h"
#include "pass/ScenePass.h"
#include "pass/ShadowPass.h"
#include "pass/PickPass.h"

class TextureMng;
class Scene;
class MeshPass;
class FontManager;
class BaseDraw;
class Camera;
namespace rhi { class IRenderDevice; class IDeviceContext; }

struct Point2D {
    double x{};
    double y{};
};

struct MouseState {
    Point2D pressPos;
    Point2D releasePos;
    Point2D lastPos;
    std::chrono::high_resolution_clock::time_point pressTime;
    bool isDragging = false;
    bool isMouseLeftPressed = false;
};

#include <glm/glm.hpp>
class Matrix;

class RenderSystem {
public:
	static RenderSystem& getInstance();
	RenderSystem(const RenderSystem&) = delete;
	RenderSystem& operator=(const RenderSystem&) = delete;

	// ---- C1b：门面初始化（宿主拥有设备与窗口，引擎只借用）----
	struct InitDesc {
		// 两种所有权模式（二选一）：
		//  1) device != nullptr：宿主已建好设备并持有，引擎只借用、不销毁；
		//  2) device == nullptr：引擎用下面的 deviceDesc 自建设备并负责销毁。
		// 宿主通常用 2，app 层不再需要认识 RHIFactory / IRenderDevice 生命周期。
		rhi::IRenderDevice* device = nullptr;
		rhi::DeviceDesc  deviceDesc;         // 模式 2 使用（窗口/后端/着色器路径）
		std::string assetRoot;               // 含 res/ 的根目录（UTF-8）
		uint32_t frameWidth  = 0;            // 帧缓冲像素尺寸
		uint32_t frameHeight = 0;
		uint32_t windowWidth  = 0;           // 窗口逻辑尺寸（拾取坐标换算用；
		uint32_t windowHeight = 0;           //   0 = 等于帧缓冲，scale=1）
	};
	// 生命周期约定（宿主必须遵守）：
	//   窗口创建 → GL 上下文 current（GL）/ 设备创建 → renderer.init
	//     → 每帧 renderer.renderFrame()
	//     → renderer.shutdown() → 宿主销毁 device → 窗口销毁
	bool init(const InitDesc& desc, std::string* outError = nullptr);
	// 只销毁引擎自己的资源，不销毁 device（宿主在窗口销毁前自行销毁设备；
	// 单例静态析构发生在 main 返回之后，此时销毁依赖图形上下文的资源会崩溃）
	void shutdown();
	void update();
    void BeginDraw();
	// 完整一帧：beginFrame → passes → overlay → endFrame → present。
	// GL/VK 主循环零后端分支（ImGui backend 初始化除外）
	void renderFrame();
	void draw();   // 过渡别名：内部转调 renderFrame()（保留一个迭代）
public:
    // ---- RHI（引擎层，与 UI 解耦）----
    RenderSettings& settings() { return m_settings; }            // 渲染设置（UI 层可读写）
    rhi::IRenderDevice* rhiDevice() { return m_rhiDevice; }         // 只读借用（可能为空）

    // ---- V3-15 契约补全：主帧缓冲采样数 ----
    // RhiTypes.h 契约：渲染到主帧缓冲的管线必须声明 desc.attachment.samples ==
    // DeviceDesc.msaaSamples，否则 beginRenderPass 的格式比对会把整段绘制跳过
    //（V3-15 当时只做了 swapchain/命令列表侧，管线侧从未声明——MSAA 主帧缓冲
    // 因此全程不可用，且默认 msaa=1 掩盖了这一点）。VK 从 NativeHandles 读
    // 实际生效值；GL 未实现 NativeHandles → 恒 1，GL 路径零变化。
    // 渲染到离屏 RT 的管线按 RT 的 samples 声明（阴影/拾取 RT 均为 1），不走这里。
    static uint32_t mainTargetSamples(const rhi::IRenderDevice* device);

    // ---- 帧级统一分发（唯一入口）----
    // 组装好的帧任务列表（拾取/阴影/场景/UI，顺序即执行顺序）在这里分发：
    // 并行（池非空 && parallelSafe && 单元够）= 每任务一条录制单元，帧尾一次
    // submit；否则整帧内联主列表。主列表不承载场景工作（全是任务），只剩
    // 设备内部的 present 屏障。返回分发墙钟毫秒（ScenePass::finishStats 用）。
    // parallelSafe=false（多视口 tile 状态任务）强制整帧串行。
    double dispatchFrameTasks(std::vector<FrameTask>& tasks,
                              ThreadPool* pool, bool parallelSafe);

    // v4：deferred 上下文跟段走（每段一条常驻；GL 走不到这里——帧级能力门禁在 dispatchFrameTasks）
    std::vector<rhi::IDeviceContext*> m_workerCtxs;
    std::vector<rhi::IDeviceContext*> m_collect;      // 本帧各任务封包（槽位=任务号=提交序）
    void ensureWorkerContexts(int n);
    ThreadPool* threadPool();   // 帧级录制线程池：RenderSystem 唯一持有，pass 经 record() 参数借用（数量跟随 mtThreads 按需重建；按 maxParallelRecordings 裁剪，GL 恒串行不建池）
    // V3-19：阴影贴图 + 光空间矩阵（MeshPass 主场景着色器采样用）
    rhi::TextureHandle shadowTexture() const { return m_shadowPass.shadowTexture(); }
    // E4：LOD 距离判定用——当前场景相机位置（无场景时退回全局相机）
    glm::vec3 activeCameraPos() const;
    Matrix             shadowLightVP() const;
    // 资源预载（app 层显式调用，引擎不假设项目资源布局）
    void preloadTextures(const std::string& dirPath);
    // 叠加渲染回调（UI 合成点）：VK 在 render pass 内、场景之后调用；
    // GL 在默认帧缓冲、GL_FRAMEBUFFER_SRGB 关闭后调用（ImGui GL 等）
    void setOverlayRenderer(std::function<void(rhi::IDeviceContext*)> fn) { m_overlayFn = std::move(fn); }
public:
    std::shared_ptr<Scene> GetCurScene() { return mCurScene; }
    std::shared_ptr<FontManager> GetFontMng() { return m_fontMng; }
#pragma region mouse_event
    void onMouseMiddleScroll(double x, double y); // 滚轮滚动
    void onMouseLeftDown(double x, double y);    // 左键down
    void onMouseLeftUp(double x, double y);      // 左键up
    void onMouseRightDown(double x, double y);   // 右键down
    void onMouseRightUp(double x, double y);     // 右键up
    void onMouseMiddleDown(double x, double y);  // 滚轮点击
    void onMouseMove(double x, double y);       // 鼠标移动
#pragma endregion
    void onWindowSizeChanged(int x, int y);   // 窗口尺寸变化（宿主回调转发）
private:
	RenderSystem();
	~RenderSystem();
private:
	// 在当前已开启的 render pass 内录制（场景路径复用，不自行 beginFrame）
	void drawOverlay(rhi::IDeviceContext* cmd, const rhi::RenderPassDesc& rpLoad);
    void renderFrameLegacy();   // v4 闭包路径（既有主流程；DrawList 路径的对照组）
    // ---- v5：DrawList 路径（--graph=1；与闭包路径并存，逐像素可对照）----
    bool drawListEligibleThisFrame() const;   // 稳态判定（非覆盖状态整帧走闭包）
    void renderFrameDrawList();               // Build → freeze → dispatch
    void dispatchPlan(rhi::DrawList& list);   // 分发：小步串行、大步 secondary 并行翻译
    rhi::DrawList m_drawList;               // 绘制列表（成员持有，固定 7 槽容量跨帧复用）
	std::function<void(rhi::IDeviceContext*)> m_overlayFn;
	void loadTexture(const std::filesystem::path& dirPath);
    std::shared_ptr<TextureMng> m_texMng;
    std::shared_ptr<FontManager> m_fontMng;
	std::shared_ptr<Scene> mCurScene;
    MouseState mMouseState;

    // ---- RHI（C1b 门面）----
    rhi::Backend _backend = rhi::Backend::OpenGL;   // 由 device->backend() 得到
    ShadowPass m_shadowPass;     // 阴影（深度图）
    ScenePass m_scenePass;       // 主场景（阴影+地面+不透明+天空+透明+选中）
    PickPass m_pickPass;         // 拾取（ID 图渲染 + 回读）
    RenderSettings m_settings;
    rhi::IRenderDevice* m_rhiDevice = nullptr;   // 借用或自持（见 InitDesc 两种模式）
    std::unique_ptr<rhi::IRenderDevice> m_ownedDevice;   // 模式 2：引擎自建并销毁
    std::unique_ptr<ThreadPool> m_threadPool;         // 帧级录制线程池（数量跟随 mtThreads，变化即重建；唯一持有点）
    // 窗口→帧缓冲坐标换算（拾取；InitDesc 提供逻辑尺寸）
    uint32_t m_frameW = 0, m_frameH = 0;
    uint32_t m_windowW = 0, m_windowH = 0;
};
