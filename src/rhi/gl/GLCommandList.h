//
//  GLCommandList.h
//  RHI OpenGL 后端 - 命令录制实现
//
//  实现策略（M2）：
//  - VAO 按 (pipeline, vertexBuffer) 组合缓存，bind 后每次 draw 显式重绑
//    ELEMENT_ARRAY_BUFFER（它是 VAO 状态，无法跨 VAO 复用判断）
//  - setUniform 先攒队列，draw 时统一翻译为 glUniform*
//
#ifndef GLCommandList_h
#define GLCommandList_h

#include "../IDeviceContext.h"
#include <map>
#include <string>
#include <utility>
#include <vector>
#include <glad/glad.h>

namespace rhi {

class GLDevice;
struct GLPipeline;   // v5 DrawList 翻译器参数（定义见 GLDevice.h）

class GLCommandList final : public IDeviceContext {
public:
    explicit GLCommandList(GLDevice* device);
    ~GLCommandList() override;

    void beginRenderPass(const RenderPassDesc& desc) override;
    void endRenderPass() override;

    void bindPipeline(PipelineStateHandle pipeline) override;
    void setUniform(const char* name, const UniformValue& value) override;
    void setDrawConstants(const void* data, uint32_t size) override;
    void updateBuffer(BufferHandle buffer, const void* data,
                      uint32_t size, uint32_t offset = 0) override;
    bool bindDynamicVertexBuffer(uint32_t binding, const void* data, uint32_t size) override;
    bool bindDynamicIndexBuffer(const void* data, uint32_t size) override;
    void setShaderBinding(ShaderBindingHandle binding) override;
    void bindVertexBuffer(BufferHandle buffer, uint32_t binding = 0) override;
    void bindIndexBuffer(BufferHandle buffer) override;
    void bindTexture(TextureHandle texture, uint32_t slot = 0,
                     const char* samplerName = nullptr) override;
    void setViewport(float x, float y, float w, float h) override;
    void setScissor(int x, int y, int w, int h) override;   // C2：坐标 = 目标左上原点
    void setSrgbWrite(bool enabled) override;               // 场景编码开 / UI 关
    void viewportSize(uint32_t& w, uint32_t& h) const override;   // 宽线展开换算用
    void setBoneData(const void* data, uint32_t size) override;   // 骨骼动画（E6）

    // ---- v5 DrawList：数据驱动翻译（GL = 立即执行，串行；能力门禁恒不并行）----
    void beginStep(const RenderStep& step) override;
    void endStep() override;
    void executePackets(const DrawList& list, const DrawPacket* pkts, uint32_t count) override;

    void draw(uint32_t vertexCount, uint32_t firstVertex = 0) override;
    void drawIndexed(uint32_t indexCount, uint32_t instanceCount = 1, uint32_t firstIndex = 0) override;

    void pushDebugLabel(const char* label) override;
    void popDebugLabel() override;

    // V3-0：buffer/pipeline 销毁后清理引用它的 VAO 缓存条目。
    // VAO 的属性指针/绑定在创建期固化为 GL 对象名，源资源删除后复用该 VAO
    // 会画出垃圾（悬空引用）。
    void invalidateVAOForBuffer(uint32_t bufferId);
    void invalidateVAOForPipeline(uint32_t pipelineId);

private:
    // 按 (pipeline, vertexBuffer) 组合缓存 VAO（M2：替换 v1 的单 VAO 重配置）
    // key: <pipelineId, vertexBufferId>，value: 配置好的 VAO
    GLuint obtainVAO();

    void flushUniforms();           // 攒的 uniform 翻译成 glUniform*

    // ---- v5 DrawList（GL 特有：program uniform 状态持久）----
    // 步级常量：VK 一次 vkCmdPushConstants；GL 必须对「本步内每个管线」各喂一次
    // （glUniform 存在 program 对象上，换管线就丢）——惰性，首次 bindPipeline 时喂。
    void feedStepConstants(const GLPipeline& pipe);
    // 采样器槽位约定：SRB 路径不带采样器名（GLSL sampler uniform 值 = 纹理单元号），
    // 每管线首次包时按约定写一次（program 状态持久，跨帧有效）。
    void applySamplerConvention(const GLPipeline& pipe);

    const RenderStep*     _step = nullptr;          // 当前步（beginStep..endStep）
    std::vector<uint32_t> _stepFedPipes;            // 本步已喂过步级常量的管线 id
    std::vector<uint32_t> _samplerConvDone;         // 已应用采样器约定的管线 id

    // GL 是状态机，而 Vulkan 语义里 Pass 边界外的状态不该被 Pass 内的管线改变。
    // beginRenderPass 保存、endRenderPass 恢复这些状态，
    // 保证 RHI Pass 对周边遗留 GL 代码"状态中性"（否则 depthMask 等会泄漏）。
    struct GLStateSnapshot {
        GLboolean depthTest  = GL_FALSE;
        GLboolean depthMask  = GL_TRUE;
        GLboolean blend      = GL_FALSE;
        GLboolean cullFace   = GL_FALSE;
        GLint     cullMode   = GL_BACK;
        GLint     framebuffer = 0;   // D2：FBO 绑定纳入 Pass 边界（RT pass 后恢复，
                                     // 否则 ImGui 等宿主渲染会画进离屏 RT）
        GLint     viewport[4] = {0, 0, 0, 0};   // C2：视口纳入 Pass 边界
        GLboolean scissorTest = GL_FALSE;       // C2：裁剪测试纳入 Pass 边界
        GLint     scissorBox[4] = {0, 0, 0, 0};
        // D5：多边形模式 + 线偏移纳入 Pass 边界（线框模式不泄漏给遗留 GL 代码）
        GLint     polygonMode[2] = {GL_FILL, GL_FILL};
        GLboolean polyOffsetLine = GL_FALSE;
        // Z（去后端化）：sRGB 写编码纳入 Pass 边界——场景 Pass 默认开、
        // 宿主 UI 通过 setSrgbWrite(false) 关闭
        GLboolean srgbWrite = GL_FALSE;
    };
    void saveState(GLStateSnapshot& s);
    void restoreState(const GLStateSnapshot& s);

    GLDevice* _device = nullptr;
    // v4：动态顶点/索引 scratch（bindDynamic* 按需创建/扩容）
    BufferHandle _dynVB, _dynIB;
    uint32_t _dynVBSize = 0, _dynIBSize = 0;

    PipelineStateHandle _curPipeline;
    BufferHandle   _curVertexBuffer;
    BufferHandle   _curInstanceBuffer;   // 实例率数据流（binding1）
    BufferHandle   _curIndexBuffer;

    // VAO 缓存：同一管线+同一顶点流+同一实例流复用同一 VAO
    std::map<std::tuple<uint32_t, uint32_t, uint32_t>, GLuint> _vaoCache;

    std::vector<std::pair<std::string, UniformValue>> _pendingUniforms;

    GLStateSnapshot _savedState;
    bool _stateSaved = false;
    int  _curTargetHeight = 0;   // C2：当前 pass 目标高度（scissor 坐标换算用）

    // B2：本次 Pass 内绑定过独立采样器的纹理单元（endRenderPass 统一解绑为 0，
    // 把"Pass 边界状态中性"约定扩展到 GL_SAMPLER_BINDING）
    bool _samplerSlotsTouched[32] = {};

    // V3-12：当前 Pass 的离屏目标与附件格式校验结果
    RenderTargetHandle _curRenderTarget;
    bool               _inPass         = false;
    bool               _formatMismatch = false;
    uint32_t           _passSamples    = 1;
    // 纯深度 Pass（阴影）：GL 后端内部改用 Reversed-Z（清 0 + GREATER），
    // 与 VK 的深度语义一致——否则"无遮挡"区域清成 1 会被当成全遮挡
    bool               _depthOnlyPass  = false;
    uint32_t           _vpW = 0, _vpH = 0;   // 最近一次视口（viewportSize 查询）
};

} // namespace rhi

#endif /* GLCommandList_h */
