/*
 * 配置接口：把固定格式文本解析成 PipelineConfig 列表及 MosaicConfig。
 */
#ifndef CONFIG_LOADER_H
#define CONFIG_LOADER_H

#include <string>
#include <vector>

#include "common.h"

/** @brief CLI 和配置文件共用的非负十进制整数解析，拒绝溢出和尾随字符。 */
bool parseNonNegativeInteger(const std::string& text, int& value);

/**
 * @brief 把项目固定 YAML 子集加载成现有 PipelineConfig/MosaicConfig。
 *
 * 为避免在 Buildroot 板端增加 yaml-cpp 等动态依赖，解析器只支持本项目配置
 * schema，不声称兼容完整 YAML。所有字段在启动 PipelineManager 前完成校验，
 * 因而错误配置不会进入硬件初始化阶段。
 */
class ConfigLoader
{
public:
    /**
     * @brief 读取并校验配置文件。
     * @param path YAML 子集文件路径；相对路径按进程工作目录解释。
     * @param configs 输出每路 Pipeline 配置。
     * @param mosaic_config 输出可选 Mosaic 配置。
     * @param error_message 失败时返回包含行号/字段的可读错误。
     */
    static bool load(
        const std::string& path,
        std::vector<PipelineConfig>& configs,
        MosaicConfig& mosaic_config,
        std::string& error_message);
};

#endif
