//
//  SceneDemo.cpp
//  默认场景：鸭子群 + 坐标轴 + 光源标记 + 天空盒 + 调试文字。
//  测试/压测场景见 tests/SceneTests.cpp（--stress 等命令行参数）。
//
#include "SceneDemo.h"

#include <chrono>
#include <memory>
#include <vector>

#include "RenderSystem.h"
#include "scene.h"
#include "object/Line.h"
#include "object/Sky.h"
#include "object/Text.h"
#include "model/model.h"
#include "Light.h"
#include "taskQueue.h"
#include "camera/camera.h"
#include "fs/FilePathUtil.h"

// ---- E6：骨骼动画角色显隐（面板菜单控制）----
namespace {
std::shared_ptr<Model> g_animMan;
std::string g_animRootPath;
}

namespace SceneDemo {

void SceneDemo_addDebugText() {
    auto scene = RenderSystem::getInstance().GetCurScene();
    if (!scene || g_animRootPath.empty()) return;
    auto fontMng = RenderSystem::getInstance().GetFontMng();
    auto objText = std::make_shared<CText>(std::weak_ptr<FontManager>(fontMng));
    objText->SetText("test");
    scene->AddObj(objText);
}


void buildScene(const std::string& rootPath, bool useVulkan) {
    (void)useVulkan;   // 地面已统一走 RHI，此参数暂不再区分后端
    g_animRootPath = rootPath;   // E6：面板动画开关要用
    auto pScene = RenderSystem::getInstance().GetCurScene();
    if (!pScene) return;

    // 坐标轴
    std::vector<unsigned int> indices = {0, 1};
    const float len = 15;
    const glm::vec3 pZero = {0, 0, 0};
    const glm::vec3 pX = {len, 0, 0};
    const glm::vec3 pY = {0, len, 0};
    const glm::vec3 pZ = {0, 0, len};
    auto line_x = std::make_shared<Line>();
    auto line_y = std::make_shared<Line>();
    auto line_z = std::make_shared<Line>();
    line_x->setData({pZero, pX}, indices);
    line_y->setData({pZero, pY}, indices);
    line_z->setData({pZero, pZ}, indices);
    line_x->setColor({1, 0, 0});
    line_y->setColor({0, 1, 0});
    line_z->setColor({0, 0, 1});

    const auto start = std::chrono::high_resolution_clock::now();

    // 鸭子群
    auto objDuck = std::make_shared<Model>();
    objDuck->LoadFile(engine::fs::utf8FromPath(engine::fs::pathFromUtf8(rootPath) / "res" / "model" / "duck.dae"));
    TaskQueue::instance().pushTask([start](){});
    objDuck->setCount(4);
    objDuck->setPosition(0, {0, 0, 2});
    objDuck->setScale(0, 0.01);
    objDuck->setPosition(1, {-2, 0, 2});
    objDuck->setScale(1, 0.01);
    objDuck->setPosition(2, {2, 0, 2});
    objDuck->setScale(2, 0.01);
    objDuck->setPosition(3, {0, 0, -2});
    objDuck->setScale(3, 0.01);
    objDuck->setRotateY(3, 90);

    // 光源模型
    auto objLight = std::make_shared<Model>();
    objLight->LoadFile(engine::fs::utf8FromPath(engine::fs::pathFromUtf8(rootPath) / "res" / "model" / "duck.dae"));
    objLight->setCount(1);
    objLight->setLightOpen(false);
    const auto lightPos = Light::GlobalLight().position;
    objLight->setPosition(0, {lightPos.x, lightPos.y, lightPos.z});
    objLight->setScale(0, 0.02);   // 小尺寸才像"标记"

    // 天空盒
    const auto texPath = engine::fs::pathFromUtf8(rootPath) / "res" / "textures";
    const auto skyboxPath = texPath / "skybox";
    auto objSky = std::make_shared<Sky>();
    objSky->setCubeImage({
        engine::fs::utf8FromPath(skyboxPath / "right.jpg"),
        engine::fs::utf8FromPath(skyboxPath / "left.jpg"),
        engine::fs::utf8FromPath(skyboxPath / "top.jpg"),
        engine::fs::utf8FromPath(skyboxPath / "bottom.jpg"),
        engine::fs::utf8FromPath(skyboxPath / "front.jpg"),
        engine::fs::utf8FromPath(skyboxPath / "back.jpg")
    });

    pScene->AddObj(objDuck);
    pScene->AddObj(line_x);
    pScene->AddObj(line_y);
    pScene->AddObj(line_z);
    pScene->AddObj(objLight);
    pScene->SetSkyBox(objSky);



    // 默认加载骨骼动画角色（cesiumman），静态 bind pose 显示（animationEnabled=false）
    setAnimatedDemo(true);
}

void SceneDemo::setAnimatedDemo(bool visible) {
    auto scene = RenderSystem::getInstance().GetCurScene();
    if (!scene) return;
    if (visible && !g_animMan && !g_animRootPath.empty()) {
        g_animMan = std::make_shared<Model>();
        g_animMan->LoadFile(engine::fs::utf8FromPath(
            engine::fs::pathFromUtf8(g_animRootPath) / "res" / "model" / "cesiumman.glb"));
        g_animMan->setCount(1);
        g_animMan->setPosition(0, {4.0f, 0.0f, 0.0f});
        g_animMan->setScale(0, 4.0f);
        scene->AddObj(g_animMan);
        ENGINE_LOG_INFO("[ANIM] 角色已显示 (cesiumman.glb; CC-BY, Analytical Graphics)");
    } else if (!visible && g_animMan) {
        scene->RemoveObj(g_animMan);
        g_animMan.reset();
        ENGINE_LOG_INFO("[ANIM] 角色已隐藏");
    }
}

} // namespace SceneDemo
