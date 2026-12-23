//
//  threadPool.h
//  轻量线程池：持久工作线程 + 任务队列，避免每帧创建线程的开销。
//
//  用法（每帧）：
//    pool.submit(fn1); pool.submit(fn2); ...   // 提交任务（pending 计数）
//    pool.waitAll();                            // 等所有已提交任务完成
//  v4 起主线程不自录一段：只提交 + 等待（池内 N 线程 = N 路并行录制）。
//
//  约定：submit 全部调用完之后再 waitAll（pending 计数回到 0 才返回）。
//
#ifndef threadPool_h
#define threadPool_h

#include <thread>
#include <mutex>
#ifdef __APPLE__
#include <pthread.h>
#endif
#include <condition_variable>
#include <queue>
#include <functional>
#include <vector>
#include <atomic>

class ThreadPool {
public:
    explicit ThreadPool(int n) {
        for (int i = 0; i < n; ++i)
            m_threads.emplace_back([this, i] { workerLoop(i); });
    }
    ~ThreadPool() { stop(); }
    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    // v4：任务闭包带 worker 下标（0..N-1）。当前分发按段取上下文、不用该参数
    //（RenderSystem 用捕获的段号）——保留它是给后续动态领取改造留的钩子
    //（那时上下文才真正跟线程走）。
    using Task = std::function<void(int workerIndex)>;
    void submit(Task fn) {
        m_pending.fetch_add(1, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_tasks.push(std::move(fn));
        }
        m_cv.notify_one();
    }

    void waitAll() {
        std::unique_lock<std::mutex> lk(m_doneMutex);
        m_doneCv.wait(lk, [this] { return m_pending.load(std::memory_order_acquire) == 0; });
    }

    int threadCount() const { return static_cast<int>(m_threads.size()); }

private:
    void workerLoop(int workerIndex) {
#ifdef __APPLE__
        // 录制是用户可感知的关键路径：显式声明 QoS，避免被调度到能效核
        // （实测 std::thread 默认策略下工作线程每笔绘制慢 ~4 倍，蒙皮核心全在 P 核忙别的）
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
        while (true) {
            Task fn;
            {
                std::unique_lock<std::mutex> lk(m_mutex);
                m_cv.wait(lk, [this] { return m_stop || !m_tasks.empty(); });
                if (m_stop && m_tasks.empty()) return;
                fn = std::move(m_tasks.front());
                m_tasks.pop();
            }
            fn(workerIndex);
            if (m_pending.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                std::lock_guard<std::mutex> lk(m_doneMutex);
                m_doneCv.notify_all();
            }
        }
    }

    void stop() {
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_stop = true;
        }
        m_cv.notify_all();
        for (auto& t : m_threads) if (t.joinable()) t.join();
    }

    std::vector<std::thread> m_threads;
    std::queue<Task> m_tasks;
    std::mutex m_mutex;
    std::condition_variable m_cv;
    bool m_stop = false;
    std::atomic<int> m_pending{0};
    std::mutex m_doneMutex;
    std::condition_variable m_doneCv;
};

#endif /* threadPool_h */
