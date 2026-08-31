#ifndef CONFIG_LOADER_H
#define CONFIG_LOADER_H

#include <string>
#include <vector>

#include "common.h"

class ConfigLoader
{
public:
    static bool load(
        const std::string& path,
        std::vector<PipelineConfig>& configs,
        MosaicConfig& mosaic_config,
        std::string& error_message);
};

#endif
