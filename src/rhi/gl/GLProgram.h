//
//  GLProgram.h
//  RHI OpenGL 后端 - GLSL 编译/链接 + uniform 设置
//
//  L0（docs/架构设计.html §3.7）：把 render/shader.h 的 GLSL
//  编译逻辑下沉进 RHI，src/rhi 不再依赖 render 层。
//  与旧 Shader 类的差异：
//  - uniform location 首次查询后缓存（热路径省 glGetUniformLocation）
//  - 编译/链接失败返回 false + 日志（不再 assert(0) 中止进程）
//  - setMat4/setMat4Array 直接接收原始 float*（去 Matrix/glm 依赖）
//
#ifndef GLProgram_h
#define GLProgram_h

#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <glad/glad.h>

namespace rhi {

class GLProgram {
public:
    GLProgram() = default;
    ~GLProgram();

    GLProgram(const GLProgram&) = delete;
    GLProgram& operator=(const GLProgram&) = delete;

    // 编译 + 链接（vert/frag 必需；geom 可选——注意 MoltenVK 不支持几何着色器，
    // GL 侧保留能力）。任一阶段失败返回 false 并记录日志，program 置 0。
    bool compile(const std::string& vertPath,
                 const std::string& fragPath,
                 const std::string& geomPath = "");

    void use() const;
    GLuint id() const { return _id; }
    bool   valid() const { return _id != 0; }

    // ---- uniform 设置（location 缓存）----
    void setBool(const char* name, bool v) const;
    void setInt(const char* name, int v) const;
    void setFloat(const char* name, float v) const;
    void setFloat3(const char* name, float x, float y, float z) const;
    void setFloat4(const char* name, float x, float y, float z, float w) const;
    void setMat4(const char* name, const float m[16]) const;
    void setMat4Array(const char* name, const float* m, int count) const;
    // uniform 数组的实际元素数（glGetUniformLocation(name + "[0]")）。
    // 着色器未声明该数组时返回 -1；E6 骨骼上传按它截断，防越界。
    GLint arrayElementCount(const char* name) const;

    // DrawList 打包用：按名查 location（同 loc 缓存；-1 = 管线未用该名）
    GLint locationOf(const char* name) const { return loc(name); }
    // DrawList 翻译用：活动 sampler uniform 清单（GLSL 采样器 uniform 的值 =
    // 纹理单元号，链接后枚举一次缓存；翻译器按槽位约定写一次，program 状态持久）
    const std::vector<std::pair<std::string, GLint>>& samplerUniforms() const;

private:
    GLint loc(const char* name) const;   // 首查缓存

    GLuint _id = 0;
    mutable std::unordered_map<std::string, GLint> _locs;
    mutable std::vector<std::pair<std::string, GLint>> _samplers;
    mutable bool _samplersEnumerated = false;
};

} // namespace rhi

#endif /* GLProgram_h */
