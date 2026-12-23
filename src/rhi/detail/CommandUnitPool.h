//
//  CommandUnitPool.h
//  RHI 内部值对象（GL/VK 共用）—— 延迟提交后端的通用「录制单元池」
//
//  为什么要有这一层（v3 通用架构）：
//    一个后端只要满足"命令先录进缓冲、帧末才执行"，就需要同一套簿记：
//      · 单元数量管理（跨帧复用，不每帧新建）
//      · 帧开始通知（换槽位：重置命令缓冲 / 归零数据环 / 清绑定缓存）
//      · 按创建顺序收集"本帧录过内容的单元"（顺序 = 执行顺序）
//      · 设备销毁时延迟回收（等 GPU 用完）
//    这些东西与 API 无关。抽出来之后，接 Metal / D3D12 只需提供"怎么建一条单元"
//    和"怎么提交"，簿记代码不必再写第二遍——这就是"新增后端 = 新增实现"的落点。
//
//  单元怎么建、长什么样、池怎么分配，全部由后端决定（VulkanCommandList 自带
//  命令池 + 帧槽位命令缓冲；Metal 侧会是一个 MTLCommandBuffer 包装）。
//
//  纯 CPU 簿记 + 少量内联，无 .cpp：GL-only 构建不编译 rhi/detail/*.cpp
//  （见 src/CMakeLists.txt），放在头里对两种构建都成立。
//
#ifndef RhiCommandUnitPool_h
#define RhiCommandUnitPool_h

#include "../IDeviceContext.h"
#include "DeletionQueue.h"
#include <functional>
#include <memory>
#include <vector>

namespace rhi {
namespace detail {

class CommandUnitPool {
public:
    // 后端提供：创建一条单元（返回 nullptr = 该后端不支持多单元，池保持为空）
    using Factory = std::function<IDeviceContext*()>;

    void setFactory(Factory f) { _factory = std::move(f); }

    // 扩到 want 条（只增不减：单元随设备存活，避免每帧分配与句柄抖动）。
    // 返回实际数量；工厂失败时提前停止，返回值可能小于 want。
    int ensure(int want) {
        if (!_factory) return static_cast<int>(_units.size());
        while (static_cast<int>(_units.size()) < want) {
            IDeviceContext* u = _factory();
            if (!u) break;
            _units.emplace_back(u);   // 所有权交给池
        }
        return static_cast<int>(_units.size());
    }

    int count() const { return static_cast<int>(_units.size()); }

    IDeviceContext* at(int index) const {
        if (index < 0 || index >= count()) return nullptr;
        return _units[static_cast<size_t>(index)].get();
    }

    // 帧开始：通知每条单元进入本槽位
    void beginAll(uint32_t slot) {
        for (auto& u : _units) u->beginFrameSlot(slot);
    }

    // 按创建顺序收集本帧录过内容的单元（顺序 = 执行顺序，不能排序）
    void collectRecorded(std::vector<IDeviceContext*>& out) const {
        out.reserve(out.size() + _units.size());
        for (auto& u : _units) {
            if (u->recordingHasContent()) out.push_back(u.get());
        }
    }

    // 设备析构：立即释放全部单元（调用方保证 GPU 已空闲 / waitIdle 已执行）
    void clearNow() { _units.clear(); }

    // 设备销毁：等 GPU 用完再删（与资源销毁同一套帧滞后期规则）
    void destroyAll(DeletionQueue& q, uint64_t dueFrame) {
        for (auto& u : _units) {
            q.push(dueFrame, [p = u.release()] { delete p; });
        }
        _units.clear();
    }

private:
    std::vector<std::unique_ptr<IDeviceContext>> _units;
    Factory _factory;
};

} // namespace detail
} // namespace rhi

#endif /* RhiCommandUnitPool_h */