/*
 * 运行入口：解析位置参数、重复 --stream 参数或 --config 配置文件。
 * 解析后的 PipelineConfig 交给单路 Pipeline 或多路 Manager 执行。
 */
// 核心实现模块：保留实时性、帧所有权与硬件资源约束。
// 教学重点：入口区分旧 CLI 与配置文件模式，并把配置交给 PipelineManager。
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>

#include "config_loader.h"
#include "pipeline_manager.h"
#include "stream_pipeline.h"

extern "C"
{
#include <libavformat/avformat.h>
}

namespace
{
/**
 * @brief 打印三种互斥启动方式的命令行说明。
 * @param executable argv[0]，用于生成可直接复制的命令。
 */
void printUsage(const char* executable)
{
    printf(
        "single stream:\n"
        "  %s <input> <output> [model] [labels] [max-frames] "
        "[queue-capacity]\n"
        "multiple streams:\n"
        "  %s --stream <name> <input> <output> "
        "[--stream <name> <input> <output> ...] "
        "[--model <path>] [--labels <path>] [--max-frames <count>] "
        "[--queue-capacity <count>]\n"
        "configuration file:\n"
        "  %s --config <path>\n",
        executable,
        executable,
        executable);
}

/**
 * @brief 严格解析一个非负 int 参数。
 * @param text CLI 原始字符串。
 * @param value 成功时写入结果。
 * @return 完整字符串均为合法十进制且未溢出时为 true。
 */
bool parseInteger(const char* text, int& value)
{
    char* end = nullptr;
    long parsed = strtol(text, &end, 10);
    if(!text[0] || !end || *end != '\0' || parsed < 0 || parsed > 2147483647L)
        return false;

    value = static_cast<int>(parsed);
    return true;
}

/**
 * @brief 解析并运行向后兼容的单路位置参数模式。
 *
 * 该入口直接构造一份 PipelineConfig 并调用 StreamPipeline；模型默认为 320x320
 * INT8。它不经过 ConfigLoader，但从 Pipeline 开始与其他模式共享相同核心链路。
 *
 * @return 参数合法且 Pipeline 成功结束时为 true。
 */
bool runSingleStream(int argc, char* argv[])
{
    if(argc < 3)
        return false;

    PipelineConfig config = {};
    config.name = "stream-0";
    config.input_url = argv[1];
    config.output_url = argv[2];
    config.model_path = argc > 3 ? argv[3] : "model/yolov5n_320_int8.rknn";
    config.labels_path = argc > 4 ? argv[4] : "labels.txt";
    config.max_frames = 0;
    config.queue_capacity = 3;

    if(argc > 5 && !parseInteger(argv[5], config.max_frames))
    {
        printf("invalid max-frames: %s\n", argv[5]);
        return false;
    }

    if(argc > 6 &&
       (!parseInteger(argv[6], config.queue_capacity) ||
        config.queue_capacity <= 0))
    {
        printf("invalid queue-capacity: %s\n", argv[6]);
        return false;
    }

    if(argc > 7)
        return false;

    StreamPipeline pipeline;
    return pipeline.run(config);
}

/**
 * @brief 解析重复 --stream 形式的多路 CLI，并交给 PipelineManager。
 *
 * 每个 --stream 只保存 name/input/output；遍历完成后再把公共 model/labels/
 * max_frames/queue_capacity 复制到各路。这样参数出现顺序不影响最终配置。
 *
 * @return 参数全部合法、Manager 接收并成功运行所有 Pipeline 时为 true。
 */
bool runMultipleStreams(int argc, char* argv[])
{
    std::vector<PipelineConfig> configs;
    std::string model_path = "model/yolov5n_320_int8.rknn";
    std::string labels_path = "labels.txt";
    int max_frames = 0;
    int queue_capacity = 3;

    // 每个分支明确推进 index，未知参数立即失败；不支持与 --config 混合覆盖，
    // 避免同一字段出现两套优先级规则。
    for(int index = 1; index < argc;)
    {
        if(strcmp(argv[index], "--stream") == 0)
        {
            if(index + 3 >= argc)
                return false;

            PipelineConfig config = {};
            config.name = argv[index + 1];
            config.input_url = argv[index + 2];
            config.output_url = argv[index + 3];
            config.max_frames = 0;
            config.queue_capacity = 3;
            configs.push_back(config);
            index += 4;
        }
        else if(strcmp(argv[index], "--model") == 0)
        {
            if(index + 1 >= argc)
                return false;
            model_path = argv[index + 1];
            index += 2;
        }
        else if(strcmp(argv[index], "--labels") == 0)
        {
            if(index + 1 >= argc)
                return false;
            labels_path = argv[index + 1];
            index += 2;
        }
        else if(strcmp(argv[index], "--max-frames") == 0)
        {
            if(index + 1 >= argc ||
               !parseInteger(argv[index + 1], max_frames))
            {
                return false;
            }
            index += 2;
        }
        else if(strcmp(argv[index], "--queue-capacity") == 0)
        {
            if(index + 1 >= argc ||
               !parseInteger(argv[index + 1], queue_capacity) ||
               queue_capacity <= 0)
            {
                return false;
            }
            index += 2;
        }
        else
        {
            printf("unknown option: %s\n", argv[index]);
            return false;
        }
    }

    if(configs.empty())
        return false;

    PipelineManager manager;
    for(PipelineConfig& config : configs)
    {
        config.model_path = model_path;
        config.labels_path = labels_path;
        config.max_frames = max_frames;
        config.queue_capacity = queue_capacity;

        if(!manager.addPipeline(config))
            return false;
    }

    return manager.runAll();
}

/**
 * @brief 加载配置文件并用现有 PipelineManager 启动单路/多路/Mosaic。
 * @param path 项目 YAML 子集配置路径。
 * @return 加载、重复检查和运行都成功时为 true。
 *
 * ConfigLoader 只负责数据转换；这里没有重新实现线程或 Pipeline 生命周期。
 */
bool runConfigFile(const char* path)
{
    std::vector<PipelineConfig> configs;
    MosaicConfig mosaic_config = {};
    std::string error_message;
    if(!ConfigLoader::load(path, configs, mosaic_config, error_message))
    {
        printf("config error: %s\n", error_message.c_str());
        return false;
    }

    PipelineManager manager;
    manager.setMosaicConfig(mosaic_config);
    for(const PipelineConfig& config : configs)
    {
        if(!manager.addPipeline(config))
            return false;
    }

    return manager.runAll();
}
}

/**
 * @brief 程序入口：选择 CLI/config 模式，初始化 FFmpeg 网络并返回运行状态。
 *
 * 启动顺序：处理 help → 初始化 FFmpeg 网络层 → 忽略 SIGPIPE → 分派模式 →
 * 反初始化网络层。RTMP 对端断开时底层 write 可能触发 SIGPIPE；忽略该信号可让
 * FFmpeg 返回错误码，由 RtmpSink/StreamPipeline 正常执行重连，而不是杀死进程。
 *
 * @return 成功为 0，参数或 Pipeline 失败为 -1。
 */
int main(int argc, char* argv[])
{
    if(argc < 2)
    {
        printUsage(argv[0]);
        return -1;
    }

    if(argc == 2 &&
       (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0))
    {
        printUsage(argv[0]);
        return 0;
    }

    // FFmpeg 网络全局初始化必须覆盖 RTSP 输入和 RTMP 输出的整个生命周期。
    avformat_network_init();
    signal(SIGPIPE, SIG_IGN);//当程序发生“管道断裂”（SIGPIPE）时，直接忽略这个信号，不要终止进程。
    
    bool success = false;
    // 三种模式互斥：--config、以 --stream 开头的多路 CLI、单路位置参数。
    if(strcmp(argv[1], "--config") == 0)
    {
        if(argc != 3)
        {
            printf("--config mode cannot be combined with CLI stream options\n");
        }
        else
        {
            success = runConfigFile(argv[2]);
        }
    }
    else if(strcmp(argv[1], "--stream") == 0)
    {
        success = runMultipleStreams(argc, argv);
    }
    else
    {
        success = runSingleStream(argc, argv);
    }

    avformat_network_deinit();

    return success ? 0 : -1;
}
