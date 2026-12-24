//
//  SceneTests.cpp
//  测试/压测场景：按命令行参数（--stress=100 等）在默认场景上追加测试对象。
//
#include "SceneTests.h"

#include <cstdlib>
#include <cstring>
#include <cmath>
#include <memory>
#include <vector>

#include "RenderSystem.h"

#include "app/SceneDemo.h"   // 大字调试文字开关（--text）+ 动画开关
#include "scene.h"
#include "model/model.h"
#include "object/Text.h"
#include "FontManager.h"
#include "RenderSystem.h"
#include "Light.h"
#include "camera/camera.h"
#include "fs/FilePathUtil.h"
#include "core/math/matrix.h"

namespace {

// 从 argv 取 --name=value（无 = 时返回 "1" 表示开关打开）；没找到返回 nullptr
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

// 生成 UV 规整的立方体 MeshData（展示 PBR 纹理用）
std::shared_ptr<MeshData> makeCube(float size) {
    auto md = std::make_shared<MeshData>();
    const float h = size * 0.5f;
    struct Face { glm::vec3 n, u, v; };
    const Face faces[6] = {
        {{ 1,0,0}, {0,0,-1}, {0,1,0}},
        {{-1,0,0}, {0,0, 1}, {0,1,0}},
        {{0, 1,0}, {1,0,0}, {0,0,1}},
        {{0,-1,0}, {1,0,0}, {0,0,-1}},
        {{0,0, 1}, {1,0,0}, {0,1,0}},
        {{0,0,-1}, {-1,0,0}, {0,1,0}},
    };
    const glm::vec2 uvs[4] = {{0,0},{1,0},{1,1},{0,1}};
    for (const auto& f : faces) {
        const glm::vec3 corners[4] = {
            (-f.u - f.v) * h, (f.u - f.v) * h, (f.u + f.v) * h, (-f.u + f.v) * h,
        };
        const uint32_t base = static_cast<uint32_t>(md->positions.size());
        for (int i = 0; i < 4; ++i) {
            md->positions.push_back(f.n * h + corners[i]);
            md->normals.push_back(f.n);
            md->coords.push_back(uvs[i]);
        }
        md->indices.insert(md->indices.end(), {base, base+1, base+2, base, base+2, base+3});
    }
    return md;
}

// 生成长方体（UV 平铺重复，用于院子地面/墙面）
std::shared_ptr<MeshData> makeBox(const glm::vec3& size, float tileSize) {
    auto md = std::make_shared<MeshData>();
    const glm::vec3 h = size * 0.5f;
    struct Face { glm::vec3 n, u, v; };
    const Face faces[6] = {
        {{ 1,0,0}, {0,0,-1}, {0,1,0}},
        {{-1,0,0}, {0,0, 1}, {0,1,0}},
        {{ 0,1,0}, {1,0,0},  {0,0,1}},
        {{ 0,-1,0},{1,0,0},  {0,0,-1}},
        {{ 0,0,1}, {1,0,0},  {0,1,0}},
        {{ 0,0,-1},{-1,0,0}, {0,1,0}},
    };
    for (const auto& f : faces) {
        const float hn = glm::dot(glm::abs(f.n), h);
        const float hu = glm::dot(glm::abs(f.u), h);
        const float hv = glm::dot(glm::abs(f.v), h);
        const glm::vec3 c = f.n * hn;
        const glm::vec3 corners[4] = {
            c - f.u * hu - f.v * hv,
            c + f.u * hu - f.v * hv,
            c + f.u * hu + f.v * hv,
            c - f.u * hu + f.v * hv,
        };
        const glm::vec2 uv = glm::vec2(2.0f * hu, 2.0f * hv) / tileSize;
        const glm::vec2 uvs[4] = {{0,0},{uv.x,0},{uv.x,uv.y},{0,uv.y}};
        const uint32_t base = static_cast<uint32_t>(md->positions.size());
        for (int i = 0; i < 4; ++i) {
            md->positions.push_back(corners[i]);
            md->normals.push_back(f.n);
            md->coords.push_back(uvs[i]);
        }
        md->indices.insert(md->indices.end(), {base, base+1, base+2, base, base+2, base+3});
    }
    return md;
}

// 贴满 PBR 贴图的长方体
std::shared_ptr<Model> makePbrBox(const std::string& base, const glm::vec3& size,
                                  const glm::vec3& pos, float tileSize) {
    auto m = std::make_shared<Model>();
    auto mat = std::make_shared<Material>();
    m->addMeshData(makeBox(size, tileSize), mat);
    m->setCount(1);
    m->setPosition(0, pos);
    m->setPbrTexture("albedo",     base + "_Color.jpg");
    m->setPbrTexture("normal",     base + "_NormalGL.jpg");
    m->setPbrTexture("metalrough", base + "_MetalRough.jpg");
    m->setPbrTexture("ao",         base + "_AmbientOcclusion.jpg");
    return m;
}

} // namespace

namespace SceneTests {

void build(int argc, char** argv, const std::string& rootPath) {
    auto pScene = RenderSystem::getInstance().GetCurScene();
    if (!pScene) return;
    auto& settings = RenderSystem::getInstance().settings();
    // E7/M1：多线程与透明压测开关（脚本化基准用）
    if (const char* v = argValue(argc, argv, "mt")) {
        settings.mtThreads = std::atoi(v);
    }
    if (const char* v = argValue(argc, argv, "graph")) {   // v5：帧图数据驱动录制（1=开）
        settings.useGraph = std::atoi(v) != 0;
    }
    // --pure-model：清掉非 Model 可绘制物（坐标轴等 demo 物件）——
    // DrawList 双轨验证用纯 Model 场景（资格门禁要求全 Model）
    if (argValue(argc, argv, "pure-model")) {
        for (auto& obj : pScene->GetObjs())          // GetObjs 返回拷贝，遍历安全
            if (!std::dynamic_pointer_cast<Model>(obj))
                pScene->RemoveObj(obj);
    }
    if (argValue(argc, argv, "mt-stats"))    settings.mtStats = true;
    if (argValue(argc, argv, "frame-stats")) settings.frameStats = true;
    if (argValue(argc, argv, "xray"))        settings.xrayEnabled = true;   // 全场景透明 → M1 透明拆批
    if (argValue(argc, argv, "text")) {
        // 调试文字（D4 SDF）默认关闭：巨大字样遮挡场景
        SceneDemo::SceneDemo_addDebugText();
    }
    if (argValue(argc, argv, "pick-test"))   settings.pickTest = true;      // D2：拾取自检（帧 40 自动点选）
    if (const char* v = argValue(argc, argv, "viewports")) settings.viewportCount = std::atoi(v);  // C2：2/4 分屏
    const auto texPath = engine::fs::pathFromUtf8(rootPath) / "res" / "textures";

    // 骨骼动画（--anim-demo）：加载 character_rigged.glb（参数化人形角色）
    if (argValue(argc, argv, "anim-static")) {
        RenderSystem::getInstance().settings().animationEnabled = false;   // 静态 bind pose 调试
    }
    if (argValue(argc, argv, "anim")) {
        RenderSystem::getInstance().settings().animationEnabled = true;    // --anim：播放动画
    }
    if (argValue(argc, argv, "anim-demo")) {
        // E7 修复：改走 SceneDemo::setAnimatedDemo 统一路径（g_animMan 防重入）。
        // 旧实现自己 new 一个 Model，与 buildScene 默认加载的动画角色
        // 叠在同一位置 z-fighting——两份拷贝马赛克混色 = "拉扯"观感。
        SceneDemo::setAnimatedDemo(true);
    }

    // 压测场景（--stress=N）：N 个独立鸭子 = N 次 draw call，量化 CPU 录制瓶颈
    if (const char* v = argValue(argc, argv, "stress")) {
        const int n = std::atoi(v);
        if (n > 0) {
            settings.frustumCull = false;
            const int side = static_cast<int>(std::ceil(std::sqrt(static_cast<double>(n))));
            for (int i = 0; i < n; ++i) {
                auto m = std::make_shared<Model>();
                m->LoadFile(engine::fs::utf8FromPath(
                    engine::fs::pathFromUtf8(rootPath) / "res" / "model" / "duck.dae"));
                m->setCount(1);
                const int row = i / side, col = i % side;
                m->setPosition(0, {(col - side * 0.5f) * 1.0f, 0.0f,
                                   (row - side * 0.5f) * 1.0f});
                m->setScale(0, 0.006f);
                pScene->AddObj(m);
            }
            ENGINE_LOG_INFO("[STRESS] %d ducks (%d draw calls) in %dx%d grid, cull off", n, n, side, side);
        }
    }

    // PBR 演示（--pbr-demo）：一排不同金属度/粗糙度的鸭子
    if (argValue(argc, argv, "pbr-demo")) {
        const float metallic[]  = {0.0f, 0.0f, 0.0f, 1.0f, 1.0f};
        const float roughness[] = {0.9f, 0.3f, 0.05f, 0.3f, 0.05f};
        for (int i = 0; i < 5; ++i) {
            auto m = std::make_shared<Model>();
            m->LoadFile(engine::fs::utf8FromPath(
                engine::fs::pathFromUtf8(rootPath) / "res" / "model" / "duck.dae"));
            m->setCount(1);
            m->setPosition(0, {(i - 2) * 1.5f, 0.0f, 0.0f});
            m->setScale(0, 0.01);
            m->setMetallic(metallic[i]);
            m->setRoughness(roughness[i]);
            pScene->AddObj(m);
        }
        ENGINE_LOG_INFO("[PBR] 5 ducks: 粗糙木 -> 光滑塑料 -> 陶瓷 -> 金属 -> 镜面金属");
    }

    // PBR 贴图演示（--pbr-tex）：6 个 ambientCG 材质立方体
    if (argValue(argc, argv, "pbr-tex")) {
        const char* mats[] = {
            "Bricks102_1K-JPG", "Metal048A_1K-JPG", "WoodSiding001_1K-JPG",
            "Bamboo001C_1K-JPG", "Tiles001_1K-JPG", "WoodSiding006_1K-JPG",
        };
        const auto pbrDir = texPath / "pbr";
        for (int i = 0; i < 6; ++i) {
            auto m = std::make_shared<Model>();
            auto mat = std::make_shared<Material>();
            m->addMeshData(makeCube(1.6f), mat);
            m->setCount(1);
            m->setPosition(0, {(i - 2.5f) * 2.6f, 0.0f, 15.0f});
            m->setRotateY(0, 20.0f * (i - 2.5f));
            const std::string base = engine::fs::utf8FromPath(pbrDir / std::string(mats[i]));
            m->setPbrTexture("albedo",     base + "_Color.jpg");
            m->setPbrTexture("normal",     base + "_NormalGL.jpg");
            m->setPbrTexture("metalrough", base + "_MetalRough.jpg");
            m->setPbrTexture("ao",         base + "_AmbientOcclusion.jpg");
            m->setMetallic(1.0f);
            m->setRoughness(1.0f);
            pScene->AddObj(m);
        }
        ENGINE_LOG_INFO("[PBR_TEX] 6 ambientCG 材质：砖墙/金属/木×2/竹/瓷砖");
    }

    // 院子场景（--courtyard）
    if (argValue(argc, argv, "courtyard")) {
        const auto pbrDir = texPath / "pbr";
        auto pbrBase = [&](const char* name) {
            return engine::fs::utf8FromPath(pbrDir / std::string(name));
        };
        Light::GlobalLight().setPosition({0.f, 16.0f, 26.0f});
        Light::GlobalLight().cosTheta = cos(degrees_to_radians(40.0f));
        Light::GlobalLight().ambient = glm::vec3(0.45f);
        settings.drawShadowPass = false;
        pScene->AddObj(makePbrBox(pbrBase("Tiles001_1K-JPG"), {20.0f, 0.4f, 20.0f}, {0.f, -0.2f, 0.f}, 1.6f));
        pScene->AddObj(makePbrBox(pbrBase("Bricks102_1K-JPG"), {18.0f, 4.5f, 0.5f}, {0.f, 2.25f, -9.0f}, 1.5f));
        pScene->AddObj(makePbrBox(pbrBase("Bamboo001C_1K-JPG"), {0.5f, 4.5f, 18.0f}, {-9.0f, 2.25f, 0.f}, 1.5f));
        pScene->AddObj(makePbrBox(pbrBase("WoodSiding001_1K-JPG"), {0.5f, 4.5f, 18.0f}, {9.0f, 2.25f, 0.f}, 1.5f));
        pScene->AddObj(makePbrBox(pbrBase("Metal048A_1K-JPG"), {3.0f, 1.4f, 2.0f}, {0.f, 0.7f, 2.0f}, 1.5f));
        pScene->AddObj(makePbrBox(pbrBase("WoodSiding006_1K-JPG"), {4.0f, 0.9f, 1.6f}, {-3.0f, 0.45f, 6.0f}, 1.5f));
        ENGINE_LOG_INFO("[COURTYARD] 石头地面 + 砖/竹/木三面墙 + 金属摆件 + 木长凳");
    }

    // 阴影演示（--shadow-demo）：光源下方放投影物
    if (argValue(argc, argv, "shadow-demo")) {
        auto caster = std::make_shared<Model>();
        caster->LoadFile(engine::fs::utf8FromPath(
            engine::fs::pathFromUtf8(rootPath) / "res" / "model" / "duck.dae"));
        caster->setCount(1);
        caster->setPosition(0, {0, 5, 0});
        caster->setScale(0, 0.3f);
        pScene->AddObj(caster);
    }

    // 多视口辅助相机（--viewport-cams）
    if (argValue(argc, argv, "viewport-cams")) {
        auto right = std::make_shared<Camera>(); right->setPosition({40, 0, 0});
        auto top   = std::make_shared<Camera>(); top->setPosition({0, 40, 0});
        auto back  = std::make_shared<Camera>(); back->setPosition({-40, 0, 0});
        pScene->addViewportCamera(right);
        pScene->addViewportCamera(top);
        pScene->addViewportCamera(back);
    }

    // 透明演示（--alpha-demo，--alpha=<0..1> 覆盖透明度）
    if (argValue(argc, argv, "alpha-demo")) {
        auto objAlpha = std::make_shared<Model>();
        objAlpha->LoadFile(engine::fs::utf8FromPath(
            engine::fs::pathFromUtf8(rootPath) / "res" / "model" / "duck.dae"));
        objAlpha->setCount(1);
        objAlpha->setPosition(0, {-4, 0, 2});
        objAlpha->setScale(0, 0.01);
        const char* av = argValue(argc, argv, "alpha");
        objAlpha->setAlpha(av ? static_cast<float>(std::atof(av)) : 0.45f);
        pScene->AddObj(objAlpha);
    }

    // 显示/选中/透视/剔除 等设置开关
    if (const char* v = argValue(argc, argv, "display-mode")) settings.displayMode = std::atoi(v);
    if (const char* v = argValue(argc, argv, "sel-style")) settings.selectionStyle = std::atoi(v);
    if (argValue(argc, argv, "xray")) {
        settings.xrayEnabled = true;
        if (const char* o = argValue(argc, argv, "xray-opacity"))
            settings.xrayOpacity = static_cast<float>(std::atof(o));
    }
    if (argValue(argc, argv, "hover-off")) settings.hoverEnabled = false;
    if (argValue(argc, argv, "cull-off")) settings.frustumCull = false;
    if (argValue(argc, argv, "cull-demo") && !argValue(argc, argv, "cull-off")) {
        auto objBehind = std::make_shared<Model>();
        objBehind->LoadFile(engine::fs::utf8FromPath(
            engine::fs::pathFromUtf8(rootPath) / "res" / "model" / "duck.dae"));
        objBehind->setCount(1);
        objBehind->setPosition(0, {0, 0, 50});
        objBehind->setScale(0, 0.01);
        pScene->AddObj(objBehind);
    }
}

} // namespace SceneTests
