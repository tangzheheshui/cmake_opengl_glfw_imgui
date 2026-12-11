//
//  SceneTests.h
//  测试/压测场景：按命令行参数（--stress=100 等）在默认场景上追加测试对象。
//  属于测试机制，不属于正式渲染引擎 / app 的默认场景。
//
#pragma once

#include <string>

namespace SceneTests {
// 解析命令行参数并加载测试/压测场景（在 SceneDemo 的默认场景基础上追加）
void build(int argc, char** argv, const std::string& rootPath);
}
