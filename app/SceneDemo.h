//
//  SceneDemo.h
//  app 层示例场景组装（C5：场景/模型/资源细节不进引擎）
//
#ifndef SceneDemo_h
#define SceneDemo_h

#include <string>

namespace SceneDemo {
// 组装示例场景：坐标轴/鸭子群/光源模型/天空盒（GL 模式另有地面与文字）。
// rootPath = 项目根（UTF-8）。
void buildScene(const std::string& rootPath, bool useVulkan);
// E6：骨骼动画角色显隐（UI 开关用；首次开启时加载 character_rigged.glb）
void setAnimatedDemo(bool visible);
// 大字调试文字（--text 参数 / 面板可加；默认场景不含）
void SceneDemo_addDebugText();
}

#endif /* SceneDemo_h */
