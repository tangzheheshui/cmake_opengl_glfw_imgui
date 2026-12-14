# 渲染引擎

一个 C++ 渲染引擎，同时支持 OpenGL 和 Vulkan 两种底层图形接口，中间用自研的 RHI 层统一。目标是做成一个库，嵌进 ZW3D 这类 CAD 软件（窗口由宿主软件提供）。

## 怎么构建、运行

```bash
# 构建
cmake --preset mac-clang && cmake --build --preset mac-clang

# 运行（默认 OpenGL）
./build/app/Debug/my_app

# 运行（Vulkan）
./build/app/Debug/my_app --backend=vulkan
```

更多细节（三平台预设、命令行参数、Vulkan SDK 探测）见 [CLAUDE.md](CLAUDE.md)。

## 文档

两份 HTML，浏览器打开：

- [架构设计](docs/架构设计.html) —— 分几层、每层干什么、边界与关键机制
- [架构图解](docs/架构图解.html) —— 左侧目录 + 全屏大图：一帧总览 / 列表·池·缓冲 / 帧槽位 / 100 对象分线程（目录可收起，快捷键 `[`）

构建与运行细节见 [CLAUDE.md](CLAUDE.md)。
