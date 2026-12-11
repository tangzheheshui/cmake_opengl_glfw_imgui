# ============================================================
# tests/CMakeLists.txt —— 测试/压测场景
#
# 职责：压测/验证场景（--stress 等命令行参数驱动），不属于正式引擎/app 默认场景
# ============================================================

add_library(scene_tests STATIC SceneTests.cpp)

# 测试场景通过引擎公共接口（RenderSystem 等）组装，链接 engine
target_link_libraries(scene_tests PUBLIC engine)

# 让 app 能以 "tests/SceneTests.h" 形式 include
target_include_directories(scene_tests PUBLIC ${CMAKE_SOURCE_DIR})
