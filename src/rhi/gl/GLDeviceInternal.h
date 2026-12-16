//
//  GLDeviceInternal.h -- GL 后端 .cpp 之间共享的小工具（不进公共接口）
//
#pragma once

#include <cstring>
#include <glad/glad.h>

namespace rhi {

// B2：按名字检查 GL 扩展。core profile 下 glGetString(GL_EXTENSIONS) 不可靠，
// 用 glGetStringi 逐个遍历（需 GL 3.0+，本后端上下文固定 3.3 起）
inline bool glHasExtension(const char* name) {
    GLint n = 0;
    glGetIntegerv(GL_NUM_EXTENSIONS, &n);
    for (GLint i = 0; i < n; ++i) {
        const GLubyte* ext = glGetStringi(GL_EXTENSIONS, static_cast<GLuint>(i));
        if (ext && std::strcmp(reinterpret_cast<const char*>(ext), name) == 0) {
            return true;
        }
    }
    return false;
}

}  // namespace rhi
