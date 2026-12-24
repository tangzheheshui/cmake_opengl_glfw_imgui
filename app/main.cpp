//
//  main.cpp —— 示例宿主（C5：启动编排 → 主循环 → 关闭，无场景/资源细节）
//
//  宿主职责（docs/架构设计.html §3.1）：
//    窗口与 GL 上下文（GlfwHost）→ 组装 DeviceDesc → 引擎自建设备
//    → RenderSystem::init（借用设备）→ 每帧 renderFrame() → 显式关闭
//
//  生命周期约定（C1b）：
//    窗口创建 → 组装 DeviceDesc → renderer.init（引擎内建设备）
//    → 每帧 renderer.renderFrame() → renderer.shutdown()（含设备销毁）
//    → 窗口销毁（glfwTerminate）
//
#include <glad/glad.h>
#include <GLFW/glfw3.h>
#include <cstdlib>
#ifdef _WIN32
#include <crtdbg.h>
#endif
#include <csignal>
#ifdef _WIN32
#include <windows.h>
#include <dbghelp.h>
#endif
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>

#include "imgui.h"
#include "RenderSystem.h"
#include "app/GlfwHost.h"
#include "app/DebugPanel.h"
#include "app/SceneDemo.h"
#include "tests/SceneTests.h"
#include "FontManager.h"
#include "rhi/IRenderDevice.h"
#include "fs/FilePathUtil.h"
#include "debug/CrashBacktrace.h"

#ifndef ENGINE_HAS_VULKAN
#define ENGINE_HAS_VULKAN 0
#endif


namespace {
// 从 argv 取 --name=value（无 = 时返回 "1"）；没找到返回 nullptr
const char* argValue(int argc, char** argv, const char* name) {
    const std::string key = std::string("--") + name;
    for (int i = 1; i < argc; ++i) {
        if (std::strncmp(argv[i], key.c_str(), key.size()) == 0) {
            const char* eq = std::strchr(argv[i], '=');
            return eq ? eq + 1 : "1";
        }
    }
    return nullptr;
}
} // namespace

#ifdef _WIN32
#pragma comment(lib, "dbghelp.lib")
#endif

// Debug CRT 断言钩子是 Windows CRT 专属（模态弹窗问题只存在于 MSVC Debug CRT）；
// macOS/Linux 的 assert 直接打印并 abort，无需转换
#if defined(_WIN32) && defined(_DEBUG)
// Debug CRT 断言（vector 越界等）→ SIGABRT → 崩溃回溯打印调用栈（--debug-log 时安装）
static void PrintAssertStack() {
    void* frames[32];
    USHORT n = ::CaptureStackBackTrace(0, 32, frames, nullptr);
    ::SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME);
    ::SymInitialize(::GetCurrentProcess(), nullptr, TRUE);
    for (USHORT i = 0; i < n; ++i) {
        char buf[sizeof(SYMBOL_INFO) + 256] = {};
        auto* sym = reinterpret_cast<SYMBOL_INFO*>(buf);
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 255;
        DWORD64 disp = 0;
        DWORD lineDisp = 0;
        if (::SymFromAddr(::GetCurrentProcess(), reinterpret_cast<DWORD64>(frames[i]), &disp, sym)) {
            IMAGEHLP_LINE64 line = {};
            line.SizeOfStruct = sizeof(IMAGEHLP_LINE64);
            const bool hasLine = ::SymGetLineFromAddr64(::GetCurrentProcess(),
                reinterpret_cast<DWORD64>(frames[i]), &lineDisp, &line);
            std::fprintf(stderr, "  #%-2d %s + %llu  (%s:%lu)\n", i, sym->Name,
                         static_cast<unsigned long long>(disp),
                         hasLine ? line.FileName : "?", hasLine ? line.LineNumber : 0ul);
        } else {
            std::fprintf(stderr, "  #%-2d 0x%p\n", i, frames[i]);
        }
    }
    std::fflush(stderr);
}

static int AssertAbortHook(int reportType, char* message, int*) {
    // 断言文本（含触发文件/行号）直接打出来再转 SIGABRT——
    // Windows 上 CrashBacktrace 是 no-op，没有这段就只有 exit=3 没有定位信息
    if (message && *message) {
        std::fprintf(stderr, "[CRT-ASSERT] %s\n", message);
        std::fflush(stderr);
    } else {
        std::fprintf(stderr, "[CRT-ASSERT] report type=%d (no message)\n", reportType);
        std::fflush(stderr);
    }
    PrintAssertStack();
    raise(SIGABRT);
    return 1;
}
#endif

int main(int argc, char** argv) {
#if defined(_WIN32) && defined(_DEBUG)
    // Debug 构建一律安装：CRT 断言（vector 越界等）默认弹模态对话框冻住进程，
    // 且把多线程时序类越界伪装成「间歇性挂死」。钩子把断言转成 SIGABRT →
    // 调试器直接断在越界点（VS Code F5 + cppvsdbg 可立即抓栈定位）。
    _CrtSetReportHook2(_CRT_RPTHOOK_INSTALL, AssertAbortHook);
#endif
    // --debug-log：stdout 无缓冲 + SIGABRT/SIGSEGV backtrace（崩溃定位手段）
    if (argValue(argc, argv, "debug-log")) {
        std::setvbuf(stdout, nullptr, _IONBF, 0);
        engine::debug::installCrashBacktrace();
    }

    // ---- 后端选择（宿主职责）----
    // 优先级：命令行 --backend > backend.cfg（界面写入）> 默认 OpenGL
    bool useVulkan = false;
    const char* backendArg = argValue(argc, argv, "backend");
    if (backendArg) {
        useVulkan = (std::strcmp(backendArg, "vulkan") == 0
                     || std::strcmp(backendArg, "VULKAN") == 0);
    } else {
        std::ifstream cfg("backend.cfg");
        std::string pref;
        if (cfg >> pref) {
            // 0 = OpenGL，1 = Vulkan；也兼容 vulkan/opengl 字符串
            useVulkan = (pref == "1" || pref == "vulkan" || pref == "VULKAN");
        }
    }
#if !ENGINE_HAS_VULKAN
    if (useVulkan) {
        std::printf("[UI] --backend=vulkan but this build has no Vulkan support; "
                    "falling back to OpenGL\n");
        useVulkan = false;
    }
#endif

    // ---- 窗口 / GL 上下文 / 设备（GlfwHost）----
    GlfwHost host;
    std::string err;
    if (!host.createWindow(1600, 900, useVulkan, &err)) {
        std::cout << "Failed to create window: " << err << std::endl;
        glfwTerminate();
        return -1;
    }
    if (!host.buildDeviceDesc(useVulkan, &err)) {
        std::cout << "Failed to build device desc: " << err << std::endl;
        glfwTerminate();
        return -1;
    }

    // ---- 引擎初始化（借用设备）----
    int fbW = 0, fbH = 0, winW = 0, winH = 0;
    glfwGetFramebufferSize(host.window(), &fbW, &fbH);
    glfwGetWindowSize(host.window(), &winW, &winH);
    std::string proPath = engine::fs::utf8FromPath(std::filesystem::current_path());
    {
        const size_t pos = proPath.find("/build");
        if (pos != std::string::npos) proPath = proPath.substr(0, pos);
    }

    RenderSystem::InitDesc initDesc;
    initDesc.deviceDesc   = host.deviceDesc();   // 引擎自建设备（app 不再持有）
    if (const char* df = argValue(argc, argv, "dump-frame")) {
        initDesc.deviceDesc.dumpFrame = std::atoi(df);
    }
    if (argValue(argc, argv, "probe")) {
        initDesc.deviceDesc.probe = true;
    }
    // --pixel-probe="u,v;u,v"：指定屏幕点回读 RGBA+深度（归一化左上原点，与帧导出同向）
    if (const char* pp = argValue(argc, argv, "pixel-probe")) {
        const char* p = pp;
        while (*p) {
            float u, v;
            if (std::sscanf(p, "%f,%f", &u, &v) == 2) {
                initDesc.deviceDesc.pixelProbePoints.push_back({u, v});
                while (*p && *p != ';') ++p;
            } else { ++p; }
            if (*p == ';') ++p;
        }
    }
    if (const char* pf = argValue(argc, argv, "probe-frame")) {
        initDesc.deviceDesc.probeFrame = std::atoi(pf);
    }
    // --validation=0：关验证层。性能基准必须关——验证层在每笔 vkCmd 上拿
    // shared_mutex，多线程录制被完全串行化（docs/架构设计.html 的验证层说明）；正确性由像素对比保障
    if (const char* v = argValue(argc, argv, "validation")) {
        initDesc.deviceDesc.enableValidation = (std::strcmp(v, "0") != 0);
    }
    initDesc.assetRoot    = proPath;
    initDesc.frameWidth   = static_cast<uint32_t>(fbW);
    initDesc.frameHeight  = static_cast<uint32_t>(fbH);
    initDesc.windowWidth  = static_cast<uint32_t>(winW);
    initDesc.windowHeight = static_cast<uint32_t>(winH);
    if (!RenderSystem::getInstance().init(initDesc, &err)) {
        // 文档承诺的 GL 自动回退：VK 初始化失败（驱动/调试器限制）→ 重建
        // GL 窗口（VK 模式的窗口是 NO_API，无 GL 上下文，必须重建）再 init。
        // 典型场景：F5 调试器下 MoltenVK surface 创建被限制（vkCreateInstance -6）
        if (!useVulkan) {
            std::cout << "Failed to init RenderSystem: " << err << std::endl;
            glfwTerminate();
            return -1;
        }
        std::printf("[UI] Vulkan init failed (%s)\n[UI] falling back to OpenGL (window recreated with GL context)\n",
                    err.c_str());
        std::fflush(stdout);
        if (!host.createWindow(1600, 900, /*useVulkan=*/false, &err)
            || !host.buildDeviceDesc(/*useVulkan=*/false, &err)) {
            std::cout << "GL fallback failed: " << err << std::endl;
            glfwTerminate();
            return -1;
        }
        glfwGetFramebufferSize(host.window(), &fbW, &fbH);
        glfwGetWindowSize(host.window(), &winW, &winH);
        initDesc.deviceDesc   = host.deviceDesc();
        initDesc.frameWidth   = static_cast<uint32_t>(fbW);
        initDesc.frameHeight  = static_cast<uint32_t>(fbH);
        initDesc.windowWidth  = static_cast<uint32_t>(winW);
        initDesc.windowHeight = static_cast<uint32_t>(winH);
        if (!RenderSystem::getInstance().init(initDesc, &err)) {
            std::cout << "Failed to init RenderSystem (GL fallback): " << err << std::endl;
            glfwTerminate();
            return -1;
        }
        useVulkan = false;   // ImGui 后端/直跑提示按实际后端走
    }
    RenderSystem::getInstance().onWindowSizeChanged(fbW, fbH);

    // 资源预载（app 层职责）+ 调试开关经 settings() 注入
    {
        auto& renderSys = RenderSystem::getInstance();
        renderSys.preloadTextures(engine::fs::utf8FromPath(
            engine::fs::pathFromUtf8(proPath) / "res"));
        // D4：两端都加载字体 face（SDF 图集需要）；GL 另建 legacy 字形纹理
        renderSys.GetFontMng()->LoadFont(engine::fs::utf8FromPath(
            engine::fs::pathFromUtf8(proPath) / "res" / "font" / "arial.ttf"), 48);
        if (const char* clip = argValue(argc, argv, "clip")) {   // D7 剖切（法线 (1,0,0)）
            renderSys.settings().clipPlaneEnabled = true;
            renderSys.settings().clipPlaneDistance = static_cast<float>(std::atof(clip));
        }
    }

    // ---- ImGui（app 层 UI）----
    if (!host.initImGui(useVulkan)) {
        RenderSystem::getInstance().shutdown();
        glfwTerminate();
        return -1;
    }

    // ---- 场景组装（app 层示例内容）----
    SceneDemo::buildScene(proPath, useVulkan);
    SceneTests::build(argc, argv, proPath);   // 测试/压测场景（--stress 等）

    // ---- 主循环：UI 帧 → renderFrame（内部 overlay 合成 + present）→ 事件 ----
    long exitAfterFrames = -1;
    if (const char* e = argValue(argc, argv, "exit-after")) exitAfterFrames = std::atol(e);
    // --resize-at=<帧>：指定帧改变窗口尺寸（swapchain 重建回归）
    long resizeAtFrame = -1;
    if (const char* e = argValue(argc, argv, "resize-at")) resizeAtFrame = std::atol(e);
    long frameIndex = 0;

    auto& renderSys = RenderSystem::getInstance();
    while (!glfwWindowShouldClose(host.window())) {
        if (exitAfterFrames >= 0 && ++frameIndex >= exitAfterFrames) {
            glfwSetWindowShouldClose(host.window(), GLFW_TRUE);
        }
        if (resizeAtFrame > 0 && frameIndex == resizeAtFrame) {
            std::printf("[UI] resize test: window -> 1100x700 at frame %ld\n", frameIndex);
            std::fflush(stdout);
            glfwSetWindowSize(host.window(), 1100, 700);
        }

        renderSys.update();

        host.newFrameImGui(useVulkan);
        ImGui::NewFrame();
        DebugPanel::draw(renderSys.settings(), renderSys.rhiDevice());
        ImGui::Render();

        renderSys.renderFrame();   // beginFrame → passes → overlay(UI) → endFrame → present

        glfwPollEvents();
    }

    // ---- 关闭（顺序即契约）：UI → 引擎（含设备）→ 窗口 ----
    host.shutdownImGui(useVulkan);
    renderSys.shutdown();          // 销毁引擎资源 + 引擎自建的设备（上下文仍存活）
    glfwTerminate();
    return 0;
}
