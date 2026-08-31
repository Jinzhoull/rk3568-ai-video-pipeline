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

bool parseInteger(const char* text, int& value)
{
    char* end = nullptr;
    long parsed = strtol(text, &end, 10);
    if(!text[0] || !end || *end != '\0' || parsed < 0 || parsed > 2147483647L)
        return false;

    value = static_cast<int>(parsed);
    return true;
}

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

bool runMultipleStreams(int argc, char* argv[])
{
    std::vector<PipelineConfig> configs;
    std::string model_path = "model/yolov5n_320_int8.rknn";
    std::string labels_path = "labels.txt";
    int max_frames = 0;
    int queue_capacity = 3;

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

    avformat_network_init();
    signal(SIGPIPE, SIG_IGN);

    bool success = false;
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
