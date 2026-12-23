/*
 * 把配置文件转换成各路视频参数和合成输出参数。
 */
#ifndef CONFIG_LOADER_H
#define CONFIG_LOADER_H

#include <string>
#include <vector>

#include "common.h"

/** @brief 把一个字符串解析成非负的 int 整数。 */
bool parseNonNegativeInteger(const std::string& text, int& value);

/** @brief 只解析项目约定的 YAML 字段，配置有误时在启动前报告。 */
class ConfigLoader
{
public:
    /** @brief 读取配置。失败时返回出错的行号或字段。 */
    static bool load(
        const std::string& path,
        std::vector<PipelineConfig>& configs,
        MosaicConfig& mosaic_config,
        std::string& error_message);
};

#endif
