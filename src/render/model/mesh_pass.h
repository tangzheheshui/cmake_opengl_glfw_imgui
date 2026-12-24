//
//  pass.hpp
//  OpenglLearn
//
//  Created by liuhaifeng02 on 2024/1/22.
//

#ifndef pass_hpp
#define pass_hpp

#include <vector>
#include <mutex>
#include <map>
#include "rhi/RhiTypes.h"
#include "rhi/detail/DrawList.h"
#include "glm/glm.hpp"
#include "camera/camera.h"
#include "model_data.h"
#include "math/matrix.h"

namespace rhi { class IRenderDevice; }
namespace rhi { class IDeviceContext; }

class MeshPass {
public:
    MeshPass(std::shared_ptr<MeshData> meshData, std::shared_ptr<Material> matData);
    // 绘制入口（GL/VK 同一 RHI 路径）
    bool draw(rhi::IDeviceContext* cmd, const std::vector<Matrix> &matModel, const Matrix &mtx, uint32_t flags, int numViewpoit, float opacity = 1.0f);
    // D3：opacity < 1 走 blend 管线变体（depthWrite 关 + srcAlpha 混合）
    bool drawImpl(rhi::IDeviceContext* cmd, const std::vector<Matrix> &matModel, const Matrix &mtx, uint32_t flags, float opacity = 1.0f);
    // 选中效果叠加层（D8 扩展）：style 1=描边（inverted hull 轮廓）2=线框叠加。
    // 场景透明之后录制，颜色固定橙（PBR 贴图上依然醒目）。
    // 动画模型自动转线框（线框管线按动画布局另建；蒙皮描边未做）。
    bool drawSelection(rhi::IDeviceContext* cmd, const Matrix& viewProj,
                          const std::vector<Matrix>& matModel, int style);
    // D2: RHI 拾取绘制（pick 管线 + ID 色直出；调用方管理 RT/pass）
    bool drawPick(rhi::IDeviceContext* cmd, rhi::PipelineStateHandle pickPipeline,
                     const Matrix& viewProj, const std::vector<Matrix>& matModel,
                     uint16_t pickID);
    // V3-18：阴影 Pass 绘制（深度专用管线 + 光空间矩阵）
    bool drawShadow(rhi::IDeviceContext* cmd, rhi::PipelineStateHandle shadowPipeline,
                       const Matrix& lightVP, const std::vector<Matrix>& matModel);
    // ---- v5：帧图 emit（drawImpl/drawShadow 的 Build 期版本——组装数据进包，
    // 录制期翻译。displayMode/选中线框路径暂不 emit，分发器遇之回退闭包路径）----
    bool emitScenePacket(rhi::DrawList& list, uint32_t tile, rhi::StepSlot slot,
                         rhi::IRenderDevice* device, const Matrix& viewProj,
                         const std::vector<Matrix>& matModel,
                         uint32_t flags, float opacity);
    bool emitShadowPacket(rhi::DrawList& list, rhi::StepSlot slot, rhi::IRenderDevice* device,
                          rhi::PipelineStateHandle shadowPipeline, const Matrix& lightVP,
                          const std::vector<Matrix>& matModel);
    // drawSelection 的 Build 版（描边 hull / 线框叠加；管线惰性创建同款）
    bool emitSelectionPacket(rhi::DrawList& list, uint32_t tile, rhi::StepSlot slot,
                             rhi::IRenderDevice* device, const Matrix& viewProj,
                             const std::vector<Matrix>& matModel, int style);
    // drawPick 的 Build 版（ID 色直出进拾取 RT；pick 管线归 PickPass）
    bool emitPickPacket(rhi::DrawList& list, uint32_t tile, rhi::StepSlot slot,
                        rhi::IRenderDevice* device,
                        rhi::PipelineStateHandle pickPipeline, const Matrix& viewProj,
                        const std::vector<Matrix>& matModel, uint16_t pickID);
    // recordWireframePass 的 Build 版（D5 显示模式；恒静态 VB）
    bool emitWireframePacket(rhi::DrawList& list, uint32_t tile, rhi::StepSlot slot,
                             rhi::IRenderDevice* device, const Matrix& viewProj,
                             const std::vector<Matrix>& matModel);
protected:
    void ensureGpuResources(rhi::IRenderDevice* device);   // 惰性创建 RHI 资源
    bool ensureAnimResources(rhi::IRenderDevice* device);  // E6：骨骼资源独立惰性建
    // 绘制管线选择 + 变体惰性建（透明 blend / 线框；并发首建加锁 + double-check）
    rhi::PipelineStateHandle ensureDrawPipeline(rhi::IRenderDevice* device, bool anim, bool transparent);
    void ensureWirePipeline(rhi::IRenderDevice* device, int displayMode);
    // D5：线框一遍（纯线框与"着色+边线"第二遍共用）
    void recordWireframePass(rhi::IDeviceContext* cmd, const glm::mat4& vp,
                             const std::vector<Matrix>& matModel);
public:
    std::shared_ptr<Material> m_material;
    std::shared_ptr<MeshData> m_mesh_data;
    bool m_textured = false;   // 材质带纹理 → 贴图着色器；否则纯色着色器
    std::shared_ptr<std::vector<glm::mat4>> m_matBone;

    // ---- RHI 资源（M4.2 迁移）----
    rhi::BufferHandle m_rhiVB;
    rhi::BufferHandle m_rhiInstanceVB;
    rhi::BufferHandle m_rhiIB;
    rhi::PipelineStateHandle m_rhiPipelineState;
    rhi::PipelineStateHandle m_rhiPipelineStateBlend;   // D3：透明变体（blend+depthWrite off，惰性建）
    rhi::PipelineStateHandle m_rhiPipelineStateWire;    // D5：线框变体（solid 着色器 + Line 模式，惰性建）
    rhi::GraphicsPipelineDesc _lastPipelineDesc;   // D3：blend 变体从 opaque desc 复制改状态
    // E6 骨骼动画：专用管线（vert_model_anim）+ 专用交错 VB（带 boneIds/weights）。
    // 静态 VB 仍保留供阴影/拾取（bind pose）；透明变体同样从动画 desc 惰性建。
    bool hasBones() const { return m_matBone && !m_matBone->empty(); }
    int  boneCount() const { return m_boneCount > 0 ? m_boneCount
                              : (m_matBone ? static_cast<int>(m_matBone->size()) : 0); }
    int  m_boneCount = -1;          // R2：实际骨骼数（-1 = 未指定）
    void invalidateTexBinds();      // R1：材质纹理变化 → 失效绑定缓存
    // R1：绑定清单缓存（材质纹理循环每帧重复 → 建一次直接用）
    struct TexBind { rhi::TextureHandle th; uint32_t slot = 0; std::string name; };
    std::vector<TexBind> m_texBinds;
    // v4 SRB：静态材质纹理绑定包（按管线变体缓存；阴影槽 4 逐帧动态走 bindTexture）
    std::map<uint32_t, rhi::ShaderBindingHandle> m_srbByPipe;
    std::mutex m_srbMutex;   // v4：MT 下选中任务与主块任务可能并发插入（同对象两路绘制）
    bool m_texBindsBuilt = false;
    bool m_flagsNormal = false, m_flagsMetalrough = false, m_flagsAo = false;
    void ensureTexBinds(rhi::IRenderDevice* device);
    // H1：实例缓冲按需容量（v1 契约 buffer 大小固定 → 超容时重建）
    uint32_t m_instCapacity = 0;
    bool ensureInstanceCapacity(rhi::IRenderDevice* device, size_t instanceCount);
    rhi::PipelineStateHandle m_rhiPipelineStateAnim;
    rhi::PipelineStateHandle m_rhiPipelineStateAnimBlend;
    rhi::BufferHandle   m_rhiVBAnim;
    rhi::GraphicsPipelineDesc _animPipelineDesc;
    // E6：动画阴影管线（顶点先蒙皮再投影光空间），影子跟随动画
    rhi::PipelineStateHandle m_rhiShadowPipelineAnim;
    // D8 扩展：选中效果管线（描边 inverted hull / 线框叠加），惰性建
    rhi::PipelineStateHandle m_rhiOutlinePipeline;      // 静态布局（inverted hull）
    rhi::PipelineStateHandle m_rhiSelWirePipeline;      // 线框叠加（静态布局，深度只读）
    rhi::PipelineStateHandle m_rhiWirePipelineAnim;     // 线框叠加（动画布局）
    rhi::UniformBlockHandle m_rhiUniformBlock;
    // E4：LOD——顶点聚簇简化网格（惰性构建，首次需要时生成）
    rhi::BufferHandle m_rhiVB1;
    rhi::BufferHandle m_rhiIB1;
    uint32_t          m_lod0Tris = 0;
    uint32_t          m_lod1Tris = 0;
    bool              m_lodBuilt = false;
    bool ensureLodGeometry(rhi::IRenderDevice* device);
    bool m_rhiBuilt = false;
    std::map<std::string, rhi::TextureHandle> m_rhiTexCache;   // 材质纹理缓存（文件名 → RHI 纹理）
};

#endif /* pass_hpp */
