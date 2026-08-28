#ifndef SHARED_NPU_SCHEDULER_H
#define SHARED_NPU_SCHEDULER_H

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "common.h"
#include "rknn_detector.h"

struct SharedNpuSchedulerStats
{
    size_t submitted;
    size_t completed;
    size_t failed;
    size_t maximum_queue_depth;
    double aggregate_inference_fps;
};

class SharedNpuScheduler
{
public:
    SharedNpuScheduler();
    ~SharedNpuScheduler();

    bool initialize(
        const std::string& model_path,
        const std::string& labels_path);
    bool infer(
        const std::string& stream_name,
        const uint8_t* input_data,
        size_t input_size,
        int source_width,
        int source_height,
        std::vector<Detection>& detections);
    void shutdown();

    bool ready() const;
    int inputWidth() const;
    int inputHeight() const;
    SharedNpuSchedulerStats stats() const;
    void printProfilingStats() const;

private:
    struct Task
    {
        Task(
            const std::string& stream_name,
            const uint8_t* input_data,
            size_t input_size,
            int source_width,
            int source_height);

        std::string stream_name;
        const uint8_t* input_data;
        size_t input_size;
        int source_width;
        int source_height;
        std::vector<Detection> detections;
        bool completed;
        bool success;
        std::mutex mutex;
        std::condition_variable completion;
    };

    void workerLoop();
    void completeTask(
        const std::shared_ptr<Task>& task,
        bool success,
        std::vector<Detection>& detections);
    void cancelQueuedTasksLocked(
        std::vector<std::shared_ptr<Task>>& cancelled_tasks);
    double aggregateInferenceFpsLocked() const;

    RKNNDetector detector_;
    mutable std::mutex mutex_;
    std::condition_variable task_available_;
    std::deque<std::shared_ptr<Task>> tasks_;
    std::thread worker_;
    bool accepting_tasks_;
    bool stopping_;
    bool failed_;
    size_t submitted_;
    size_t completed_;
    size_t failed_tasks_;
    size_t maximum_queue_depth_;
    bool timing_started_;
    std::chrono::steady_clock::time_point first_inference_time_;
    std::chrono::steady_clock::time_point last_inference_time_;
};

#endif
