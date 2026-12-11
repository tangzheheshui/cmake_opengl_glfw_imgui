//
//  RenderSettings.h
//  渲染调试设置（ImGui 面板读写，渲染流程消费）
//
//  原则：只放"渲染管线级"开关。业务层（相机/光照）参数下一阶段再接入。
//
#include <cstdint>
#include <string>

#ifndef RenderSettings_h
#define RenderSettings_h

struct RenderSettings {
    // 资源根目录（含 res/ 的绝对路径；面板换材质时拼接贴图路径用）
    std::string assetRoot;

    // ---- RHI ----
    bool rhiSmokeTriangle = false;  // RHI 冒烟测试三角形（验证抽象层链路）
    bool rhiTexQuad = false;        // RHI 贴图四边形（M4：验证纹理采样 + 描述符链路）
    // 去后端化：模型/线/文字只有一条 RHI 路径，legacy 切换开关已删

    // ---- 帧级 Pass 开关 ----
    bool drawShadowPass = true;
    bool drawSkyPass    = true;

    // ---- CAD 剖切平面（D7）----
    // 世界空间平面，保留满足 dot(normal, p) + distance >= 0 的一侧
    bool  clipPlaneEnabled  = false;
    float clipPlaneNormal[3] = {1.0f, 0.0f, 0.0f};
    float clipPlaneDistance  = 0.0f;

    // ---- CAD 显示模式（D5）：0=着色 1=线框 2=着色+边线 ----
    int displayMode = 0;

    // ---- X-ray / 幻影模式：全部模型半透明透视（复用 D3 透明管线）----
    bool  xrayEnabled = false;
    float xrayOpacity = 0.35f;

    // ---- E3：CPU 视锥剔除（模型级 AABB 保守测试；像素结果不变，只省 draw）----
    bool frustumCull = true;

    // ---- LOD（E4）：远处模型换用顶点聚簇简化网格 ----
    bool  lodEnabled  = false;   // 默认关；RHI_LOD=1 或面板打开
    float lodDistance = 12.0f;   // 相机到模型中心的距离阈值
    float lodRatio    = 0.06f;   // 聚簇格子大小 = 包围盒对角线 × 该比例（越小越精细）

    // ---- CAD 选中高亮（D8）----
    // selectedId = 拾取命中的对象 ID（BaseDraw::GetID，0 = 无选中）；
    // selectionStyle：0=混色（默认，PBR 贴图上不明显）1=描边（inverted hull 轮廓）
    //                 2=线框叠加 3=呼吸混色（脉冲）；描边/线框对动画模型自动转线框
    uint16_t selectedId        = 0;
    int16_t  selectedInstance  = -1;   // E7：实例级选中（-1 = 整组/无；多实例模型单选一只）
    float    highlightStrength = 0.40f;
    int      selectionStyle    = 0;
    int16_t  hoverInstance     = -1;   // E7：实例级悬停
    // 拾取诊断：最近一次点击的结果（-1=未尝试, 0=未命中, >0=命中的对象 ID）
    int      lastPickResult    = -1;
    // 悬停高亮（D8 扩展）：鼠标悬停对象淡提示色；默认关（频繁 vkQueueWaitIdle 回读
    // 既卡又易崩）；需要时面板手动开
    bool     hoverEnabled      = false;
    uint16_t hoverId           = 0;
    float    hoverStrength     = 0.18f;

    // ---- 渲染开关（面板控制，替代环境变量）----
    uint32_t viewportCount = 1;    // 多视口 1/2/4（原 RHI_VIEWPORTS）
    int      mtThreads     = 0;    // 多线程录制线程数（原 RHI_MT；0=关）
    bool     frameStats    = false; // 帧统计（原 RHI_FRAME_STATS）
    bool     cullStats     = false; // 剔除统计（原 RHI_CULL_STATS）
    bool     mtStats       = false; // 多线程计时（原 RHI_MT_STATS）
    bool     emptyScene    = false; // 空场景调试（原 RHI_EMPTY）
    bool     alphaDemo     = false; // 透明排序调试（原 RHI_ALPHA_DEMO）
    bool     pickTest      = false; // 拾取自检（原 RHI_PICK_TEST）
    bool     autoTest      = false; // 自动交互自检（原 RHI_AUTOTEST）
    // 验证设施（启动期一次性，原 RHI_RT_TEST / RHI_RT_MSAA / RHI_CHURN）
    bool     rtTest        = false;
    uint32_t rtMsaaSamples = 1;
    uint32_t churnRounds   = 0;

    // ---- 全局 ----
    bool vsync          = true;
    // 注：UI 相关状态（如 ImGui Demo 窗口开关）不属于引擎设置，由 app 层面板自持

    // TODO 下一阶段接入（业务层）：
    // bool lightOpen / camera 相关 / 材质参数等
};

#endif /* RenderSettings_h */
