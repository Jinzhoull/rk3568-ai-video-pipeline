#include "shared_npu_scheduler.h"

#include <stdio.h>

SharedNpuScheduler::Task::Task(
    const std::string& task_stream_name,
    const uint8_t* task_input_data,
    size_t task_input_size,
    int task_source_width,
    int task_source_height)
    : stream_name(task_stream_name),
      input_data(task_input_data),
      input_size(task_input_size),
      source_width(task_source_width),
      source_height(task_source_height),
      completed(false),
      success(false)
{
}

SharedNpuScheduler::SharedNpuScheduler()
    : accepting_tasks_(false),
      stopping_(false),
      failed_(false),
      submitted_(0),
      completed_(0),
      failed_tasks_(0),
      maximum_queue_depth_(0),
      timing_started_(false)
{
}

SharedNpuScheduler::~SharedNpuScheduler()
{
    shutdown();
}

bool SharedNpuScheduler::initialize(
    const std::string& model_path,
    const std::string& labels_path)
{
    if(!detector_.loadModel(model_path, labels_path))
    {
        return false;
    }

    if(detector_.inputWidth() <= 0 || detector_.inputHeight() <= 0)
        return false;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        accepting_tasks_ = true;
        stopping_ = false;
        failed_ = false;
        submitted_ = 0;
        completed_ = 0;
        failed_tasks_ = 0;
        maximum_queue_depth_ = 0;
        timing_started_ = false;
    }

    worker_ = std::thread(&SharedNpuScheduler::workerLoop, this);
    printf(
        "Shared NPU Scheduler initialized: one RKNN context, input=%dx%d\n",
        detector_.inputWidth(), detector_.inputHeight());
    return true;
}

bool SharedNpuScheduler::infer(
    const std::string& stream_name,
    const uint8_t* input_data,
    size_t input_size,
    int source_width,
    int source_height,
    std::vector<Detection>& detections)
{
    detections.clear();
    std::shared_ptr<Task> task(new Task(
        stream_name,
        input_data,
        input_size,
        source_width,
        source_height));

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if(!accepting_tasks_ || stopping_ || failed_)
            return false;

        tasks_.push_back(task);
        ++submitted_;
        if(tasks_.size() > maximum_queue_depth_)
            maximum_queue_depth_ = tasks_.size();
    }
    task_available_.notify_one();

    std::unique_lock<std::mutex> lock(task->mutex);
    task->completion.wait(lock, [&task]()
    {
        return task->completed;
    });

    if(task->success)
        detections = task->detections;
    return task->success;
}

void SharedNpuScheduler::shutdown()
{
    std::vector<std::shared_ptr<Task>> cancelled_tasks;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if(!accepting_tasks_ && !worker_.joinable())
            return;

        accepting_tasks_ = false;
        stopping_ = true;
        cancelQueuedTasksLocked(cancelled_tasks);
    }

    for(const std::shared_ptr<Task>& task : cancelled_tasks)
    {
        std::vector<Detection> detections;
        completeTask(task, false, detections);
    }

    task_available_.notify_all();
    if(worker_.joinable())
        worker_.join();
}

bool SharedNpuScheduler::ready() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return accepting_tasks_ && !stopping_ && !failed_;
}

int SharedNpuScheduler::inputWidth() const
{
    return detector_.inputWidth();
}

int SharedNpuScheduler::inputHeight() const
{
    return detector_.inputHeight();
}

SharedNpuSchedulerStats SharedNpuScheduler::stats() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    SharedNpuSchedulerStats result;
    result.submitted = submitted_;
    result.completed = completed_;
    result.failed = failed_tasks_;
    result.maximum_queue_depth = maximum_queue_depth_;
    result.aggregate_inference_fps = aggregateInferenceFpsLocked();
    return result;
}

void SharedNpuScheduler::printProfilingStats() const
{
    const SharedNpuSchedulerStats scheduler_stats = stats();
    printf(
        "[Shared NPU Scheduler] submitted=%zu completed=%zu failed=%zu "
        "maximum_queue_depth=%zu aggregate_ai_fps=%.3f\n",
        scheduler_stats.submitted,
        scheduler_stats.completed,
        scheduler_stats.failed,
        scheduler_stats.maximum_queue_depth,
        scheduler_stats.aggregate_inference_fps);
    detector_.printProfilingStats();
}

void SharedNpuScheduler::workerLoop()
{
    while(true)
    {
        std::shared_ptr<Task> task;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            task_available_.wait(lock, [this]()
            {
                return stopping_ || !tasks_.empty();
            });

            if(tasks_.empty())
            {
                if(stopping_)
                    break;
                continue;
            }

            task = tasks_.front();
            tasks_.pop_front();
        }

        std::vector<Detection> detections;
        const bool success = detector_.inference(
            task->input_data,
            task->input_size,
            task->source_width,
            task->source_height,
            detections);

        std::vector<std::shared_ptr<Task>> cancelled_tasks;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if(success)
            {
                ++completed_;
                const std::chrono::steady_clock::time_point now =
                    std::chrono::steady_clock::now();
                if(!timing_started_)
                {
                    first_inference_time_ = now;
                    timing_started_ = true;
                }
                last_inference_time_ = now;
            }
            else
            {
                ++failed_tasks_;
                failed_ = true;
                accepting_tasks_ = false;
                stopping_ = true;
                cancelQueuedTasksLocked(cancelled_tasks);
            }
        }

        completeTask(task, success, detections);
        for(const std::shared_ptr<Task>& cancelled_task : cancelled_tasks)
        {
            std::vector<Detection> cancelled_detections;
            completeTask(cancelled_task, false, cancelled_detections);
        }

        if(!success)
        {
            task_available_.notify_all();
            break;
        }
    }
}

void SharedNpuScheduler::completeTask(
    const std::shared_ptr<Task>& task,
    bool success,
    std::vector<Detection>& detections)
{
    {
        std::lock_guard<std::mutex> lock(task->mutex);
        task->success = success;
        task->detections.swap(detections);
        task->completed = true;
    }
    task->completion.notify_one();
}

void SharedNpuScheduler::cancelQueuedTasksLocked(
    std::vector<std::shared_ptr<Task>>& cancelled_tasks)
{
    while(!tasks_.empty())
    {
        cancelled_tasks.push_back(tasks_.front());
        tasks_.pop_front();
        ++failed_tasks_;
    }
}

double SharedNpuScheduler::aggregateInferenceFpsLocked() const
{
    if(!timing_started_ || completed_ < 2)
        return 0.0;

    const double seconds = std::chrono::duration_cast<std::chrono::microseconds>(
        last_inference_time_ - first_inference_time_).count() / 1000000.0;
    return seconds > 0.0 ? (completed_ - 1) / seconds : 0.0;
}
