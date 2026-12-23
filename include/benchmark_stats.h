/*
 * 性能采样工具：用于在程序运行期间统计指定"预热 + 窗口期"内的事件频率和数值分布，
 * 并在结束时输出可供外部脚本解析的统计行。
 */
#ifndef BENCHMARK_STATS_H
#define BENCHMARK_STATS_H

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#include <unistd.h>

/** @brief 可选短时性能窗口；不改变队列/调度，仅在结束时输出具名统计。 */
class BenchmarkStats
{
public:
    typedef std::chrono::steady_clock Clock;
    /** @brief 默认关闭；只有显式设置测试环境变量才采样。 */
    BenchmarkStats() : seconds_(0), warmup_(5) {}
    /** @brief 在工作线程启动前设定同一进程内各模块的测量起点。 */
    void start(const std::string& name)
    {
        name_ = name;
        const char* value = std::getenv("AI_BENCHMARK_SECONDS");
        seconds_ = value ? std::atoi(value) : 0;
        if(seconds_ < 1 || seconds_ > 120)
            seconds_ = 0;
        value = std::getenv("AI_BENCHMARK_WARMUP");
        warmup_ = value ? std::max(0, std::atoi(value)) : 5;
        // 每个模块均在启动时获取该进程内同一个静态单调时钟原点。
        origin_ = processOrigin();
    }
    /** @brief 记录窗口内事件及数值；数值可为耗时、深度或本次增量。 */
    void add(const char* key, double value = 0.0)
    {
        if(!seconds_)
            return;
        const double elapsed = std::chrono::duration<double>(Clock::now() - origin_).count() - warmup_;
        if(elapsed < 0.0 || elapsed >= seconds_)
            return;
        std::lock_guard<std::mutex> lock(mutex_);
        Metric& metric = metrics_[key];
        if(metric.buckets.empty())
            metric.buckets.resize(seconds_, 0);
        ++metric.count;
        ++metric.buckets[static_cast<size_t>(elapsed)];
        metric.sum += value;
        metric.maximum = std::max(metric.maximum, value);
        // 仅检测来源年龄保存全部样本供分位数计算，其他指标保存累计值和秒桶。
        if(std::string(key) == "detection_age_ms")
            metric.values.push_back(value);
    }
    /** @brief 把一次操作的steady_clock耗时转换为毫秒；成功/失败由调用点区分。 */
    void latency(const char* key, const Clock::time_point& start)
    {
        add(key, std::chrono::duration<double, std::milli>(Clock::now() - start).count());
    }
    /** @brief 线程结束后打印所有具名事件、均值、上界与每秒计数。 */
    void dump()
    {
        if(!seconds_)
            return;
        std::lock_guard<std::mutex> lock(mutex_);
        flockfile(stdout);
        const double covered = std::chrono::duration<double>(Clock::now() - origin_).count();
        std::printf("[bench:%s] window=%d warmup=%d covered=%.3f clk_tck=%ld\n",
                    name_.c_str(), seconds_, warmup_, covered, sysconf(_SC_CLK_TCK));
        for(auto& entry : metrics_)
        {
            Metric& metric = entry.second;
            double p50 = 0.0, p95 = 0.0;
            if(!metric.values.empty())
            {
                std::sort(metric.values.begin(), metric.values.end());
                p50 = metric.values[(metric.values.size() - 1) / 2];
                p95 = metric.values[(metric.values.size() - 1) * 95 / 100];
            }
            std::printf("[bench:%s] %s count=%zu rate=%.4f sum=%.4f avg=%.4f max=%.4f p50=%.4f p95=%.4f buckets=",
                        name_.c_str(), entry.first.c_str(), metric.count,
                        static_cast<double>(metric.count) / seconds_, metric.sum,
                        metric.count ? metric.sum / metric.count : 0.0,
                        metric.maximum, p50, p95);
            for(size_t i = 0; i < metric.buckets.size(); ++i)
                std::printf("%s%zu", i ? "," : "", metric.buckets[i]);
            std::printf("\n");
        }
        funlockfile(stdout);
    }
private:
    struct Metric
    {
        size_t count = 0;
        double sum = 0.0;
        double maximum = 0.0;
        std::vector<size_t> buckets;
        std::vector<double> values;
    };
    /** @brief C++11局部静态变量初始化线程安全，各Pipeline共享时间原点。 */
    static Clock::time_point processOrigin()
    {
        static const Clock::time_point value = Clock::now();
        return value;
    }
    int seconds_;
    int warmup_; //预热秒数，避免启动阶段的异常值污染统计
    std::string name_;
    Clock::time_point origin_;
    std::mutex mutex_;
    std::map<std::string, Metric> metrics_;
};
#endif
