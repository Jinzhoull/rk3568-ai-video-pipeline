#ifndef BOUNDED_QUEUE_H
#define BOUNDED_QUEUE_H

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <utility>

struct BoundedQueueStats
{
    size_t pushed;
    size_t popped;
    size_t dropped;
    size_t maximum_depth;
    size_t current_depth;
};

template<typename T>
class BoundedQueue
{
public:
    explicit BoundedQueue(size_t capacity)
        : capacity_(capacity ? capacity : 1),
          closed_(false),
          pushed_(0),
          popped_(0),
          dropped_(0),
          maximum_depth_(0)
    {
    }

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

        lock.unlock();
        not_empty_.notify_one();
        return true;
    }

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

    void close()
    {
        std::unique_lock<std::mutex> lock(mutex_);
        closed_ = true;
        lock.unlock();
        not_empty_.notify_all();
    }

    void clear()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        queue_.clear();
    }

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
