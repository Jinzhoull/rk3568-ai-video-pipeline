/*
 * 固定容量 FIFO：push 满载时先弹出最旧元素，waitPop 阻塞等待新元素。
 * close 唤醒等待者；clear 释放现有元素但不关闭队列；统计值在锁内读取。
 */
// 核心模块接口：职责、数据边界与资源约束见对应实现文件和 architecture.md。
#ifndef BOUNDED_QUEUE_H
#define BOUNDED_QUEUE_H

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <utility>

/** @brief 有界队列累计状态，用于观察背压和丢帧而不干扰热路径。 */
struct BoundedQueueStats
{
    size_t pushed;
    size_t popped;
    size_t dropped;
    size_t maximum_depth;
    size_t current_depth;
};

/**
 * @brief 面向实时流的线程安全生产者/消费者队列。
 *
 * producer（生产者）负责 push，consumer（消费者）负责 waitPop。队列满时采用
 * drop-oldest：删除最旧元素并接纳新元素。视频分析更关心“现在发生什么”，
 * 因此这种策略比积压历史帧延迟更低，也能把内存占用限制在固定容量内。
 */
template<typename T>
class BoundedQueue
{
public:
    /**
     * @brief 创建固定容量队列。
     * @param capacity 最大元素数；传入 0 时按 1 处理，避免无容量队列。
     */
    explicit BoundedQueue(size_t capacity)
        : capacity_(capacity ? capacity : 1),
          closed_(false),
          pushed_(0),
          popped_(0),
          dropped_(0),
          maximum_depth_(0)
    {
    }

    /**
     * @brief 将一个对象移动进队列，并在满载时丢弃最旧对象。
     * @param value 生产者交出的对象；成功后其资源所有权转移给队列。
     * @return 队列已关闭时返回 false，否则返回 true。
     */
    bool push(T&& value)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        if(closed_)
            return false;

        if(queue_.size() >= capacity_)
        {
            queue_.pop_front();
            ++dropped_;
        }

        queue_.push_back(std::move(value));
        ++pushed_;
        if(queue_.size() > maximum_depth_)
            maximum_depth_ = queue_.size();

        // 解锁后再唤醒消费者，避免被唤醒线程立即竞争同一把 mutex。
        lock.unlock();
        not_empty_.notify_one();
        return true;
    }

    /**
     * @brief 阻塞取得队首对象。
     * @param value 接收移动出来的对象及其资源所有权。
     * @return 取得元素时为 true；关闭且已经没有元素时为 false。
     */
    bool waitPop(T& value)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        not_empty_.wait(lock, [this]()
        {
            return closed_ || !queue_.empty();
        });

        if(queue_.empty())
            return false;

        value = std::move(queue_.front());
        queue_.pop_front();
        ++popped_;
        return true;
    }

    /** @brief 标记队列关闭并唤醒所有等待者，使线程可以可靠退出。 */
    void close()
    {
        std::unique_lock<std::mutex> lock(mutex_);
        closed_ = true;
        lock.unlock();
        not_empty_.notify_all();
    }

    /**
     * @brief 丢弃当前全部元素，但保持队列可继续使用。
     *
     * 网络重连时旧帧已经属于上一代输入，清空可防止重连后 Overlay/编码混入
     * 过期内容。元素析构会按其自身 ownership 规则释放资源。
     */
    void clear()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        queue_.clear();
    }

    /** @brief 在锁保护下复制当前统计快照，避免读写数据竞争。 */
    BoundedQueueStats stats() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        BoundedQueueStats result;
        result.pushed = pushed_;
        result.popped = popped_;
        result.dropped = dropped_;
        result.maximum_depth = maximum_depth_;
        result.current_depth = queue_.size();
        return result;
    }

private:
    const size_t capacity_;
    mutable std::mutex mutex_;
    std::condition_variable not_empty_;
    std::deque<T> queue_;
    bool closed_;
    size_t pushed_;
    size_t popped_;
    size_t dropped_;
    size_t maximum_depth_;
};

#endif
