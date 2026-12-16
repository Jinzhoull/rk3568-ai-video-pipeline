/*
 * 逐行读取固定 schema 的 YAML 子集，保存模型、队列、多路输入和 Mosaic 参数。
 * 每行按缩进和当前区块解析，检查必填字段和数值范围，重复名称由 PipelineManager 检查。
 */
// 教学重点：仅解析项目需要的 YAML 子集，避免板端增加 yaml-cpp 依赖。
#include "config_loader.h"

#include <ctype.h>
#include <limits.h>
#include <stdlib.h>

#include <fstream>

bool parseNonNegativeInteger(const std::string& text, int& value)
{
    char* end = nullptr;
    const long parsed = strtol(text.c_str(), &end, 10);
    if(end == text.c_str() || *end != '\0' || parsed < 0 || parsed > INT_MAX)
        return false;

    value = static_cast<int>(parsed);
    return true;
}

namespace
{
enum class ConfigSection
{
    TopLevel,
    Mosaic,
    Streams
};

/**
 * @brief 删除字符串首尾空白，但保留中间内容。
 * @param text 原始行或字段。
 * @return 修剪后的新字符串。
 *
 * 所有 isspace 输入先转 unsigned char，避免带高位字节时触发 C 库未定义行为。
 */
std::string trim(const std::string& text)
{
    size_t begin = 0;
    while(begin < text.size() && isspace(static_cast<unsigned char>(text[begin])))
        ++begin;

    size_t end = text.size();
    while(end > begin && isspace(static_cast<unsigned char>(text[end - 1])))
        --end;

    return text.substr(begin, end - begin);
}

/**
 * @brief 删除当前 YAML 子集行中未被引号包围的 # 注释。
 * @param text 原始文件行。
 * @return 保留有效配置部分的字符串。
 *
 * URL/路径可能在引号中包含 #，因此跟踪单/双引号状态；本函数只满足项目固定
 * schema，不实现完整 YAML 转义和多行字符串规则。
 */
std::string stripComment(const std::string& text)
{
    char quote = '\0';
    for(size_t index = 0; index < text.size(); ++index)
    {
        const char current = text[index];
        if((current == '\'' || current == '"') &&
           (index == 0 || text[index - 1] != '\\'))
        {
            if(!quote)
                quote = current;
            else if(current == quote)
                quote = '\0';
        }
        else if(current == '#' && !quote)
        {
            return text.substr(0, index);
        }
    }

    return text;
}

/**
 * @brief 把一行固定格式的“key: value”拆成键和值。
 * @param text 已去注释和外层空白的行。
 * @param key/value 输出字段；成对首尾引号会被移除。
 * @return 找到冒号且 key 非空时为 true。
 */
bool parseKeyValue(
    const std::string& text,
    std::string& key,
    std::string& value)
{
    const size_t delimiter = text.find(':');
    if(delimiter == std::string::npos)
        return false;

    key = trim(text.substr(0, delimiter));
    value = trim(text.substr(delimiter + 1));
    if(value.size() >= 2 &&
       ((value[0] == '"' && value[value.size() - 1] == '"') ||
        (value[0] == '\'' && value[value.size() - 1] == '\'')))
    {
        value = value.substr(1, value.size() - 2);
    }

    return !key.empty();
}

/** @brief 只接受小写 true/false，避免宽松转换掩盖配置拼写错误。 */
bool parseBoolean(const std::string& text, bool& value)
{
    if(text != "true" && text != "false")
        return false;
    value = text == "true";
    return true;
}

// 字符串字段不允许空值；相机参数沿用 0 表示未设置的约定。
bool parseStreamField(PipelineConfig& stream, const std::string& key, const std::string& value)
{
    if(key == "width")
        return stream.camera_width == 0 && parseNonNegativeInteger(value, stream.camera_width);
    if(key == "height")
        return stream.camera_height == 0 && parseNonNegativeInteger(value, stream.camera_height);
    if(key == "fps")
        return stream.camera_fps == 0 && parseNonNegativeInteger(value, stream.camera_fps);

    if(key == "input" && stream.input_url.empty())
        stream.input_url = value;
    else if(key == "input_type" && stream.input_type.empty())
        stream.input_type = value;
    else if(key == "output" && stream.output_url.empty())
        stream.output_url = value;
    else
        return false;
    return true;
}

/**
 * @brief 校验一条 stream 在独立/Mosaic 模式下必需的字段组合。
 * @param config 已解析的单路配置。
 * @param stream_index 用于错误信息定位的序号。
 * @param mosaic_enabled 当前是否统一合成输出。
 * @param error_message 失败原因。
 * @return name/input 存在且 output 规则正确时为 true。
 *
 * 重复 name/output 仍交给 PipelineManager 复用其既有检查，本层只阻止结构上
 * 不完整或和 Mosaic 模式冲突的配置进入运行阶段。
 */
bool validateStream(
    const PipelineConfig& config,
    size_t stream_index,
    bool mosaic_enabled,
    std::string& error_message)
{
    if(config.input_url.empty())
    {
        error_message = "stream " + std::to_string(stream_index) +
            " must contain non-empty name and input";
        return false;
    }

    if(mosaic_enabled && !config.output_url.empty())
    {
        error_message = "stream " + std::to_string(stream_index) +
            " must not define output when mosaic is enabled";
        return false;
    }

    if(!mosaic_enabled && config.output_url.empty())
    {
        error_message = "stream " + std::to_string(stream_index) +
            " must contain a non-empty output when mosaic is disabled";
        return false;
    }

    return true;
}

/** @brief 给解析错误补上源文件行号，形成面向用户的完整错误文本。 */
std::string lineError(size_t line_number, const std::string& message)
{
    return "line " + std::to_string(line_number) + ": " + message;
}
}

/**
 * @brief 解析项目专用 YAML 子集并生成现有 PipelineConfig 列表。
 *
 * 选择轻量解析层是为了不向 RK3568 Buildroot 部署新增 yaml-cpp/libyaml 动态库。
 * 支持的结构严格限定为顶层 model/labels/max_frames/queue_capacity、可选 mosaic
 * mapping 和 streams sequence；未知、重复、缺失字段立即失败，不尝试猜测。
 * camera/rtsp/mp4 通过每路 input_type 与 input 字段区分，真正创建何种 source
 * 仍由 StreamPipeline 完成，因此这里没有第二套 Pipeline 管理逻辑。
 *
 * @param path 配置文件路径，相对路径按启动时工作目录解释。
 * @param configs 输出的每路配置；进入函数先清空。
 * @param mosaic_config 输出 Mosaic 开关与画布参数。
 * @param error_message 失败时返回明确原因。
 * @return 全文件语法、字段和必需条件均通过时为 true。
 */
bool ConfigLoader::load(
    const std::string& path,
    std::vector<PipelineConfig>& configs,
    MosaicConfig& mosaic_config,
    std::string& error_message)
{
    configs.clear();
    mosaic_config = {};
    error_message.clear();

    std::ifstream input(path.c_str());
    if(!input)
    {
        error_message = "cannot open config file: " + path;
        return false;
    }

    std::string model_path;
    std::string labels_path;
    int max_frames = 0;
    int queue_capacity = 0;
    bool has_max_frames = false;
    bool has_mosaic = false;
    bool has_mosaic_enabled = false;
    bool has_mosaic_width = false;
    bool has_mosaic_height = false;
    bool has_mosaic_fps = false;
    ConfigSection section = ConfigSection::TopLevel;
    PipelineConfig current_stream = {};

    // 遇到下一路或文件末尾时，按同样的规则验证并保存上一条配置。
    const auto finishStream = [&]()
    {
        if(current_stream.name.empty())
            return true;
        if(!validateStream(current_stream, configs.size(), mosaic_config.enabled, error_message))
            return false;
        configs.push_back(current_stream);
        return true;
    };

    std::string line;
    size_t line_number = 0;

    // 单遍状态机足以表达固定 schema：顶层字段必须先出现，mosaic 是 mapping，
    // streams 是最后的 sequence。严格顺序减少歧义，也让错误能精确定位到行。
    while(std::getline(input, line))
    {
        ++line_number;
        const std::string without_comment = stripComment(line);
        const std::string content = trim(without_comment);
        if(content.empty())
            continue;

        const bool indented = isspace(static_cast<unsigned char>(without_comment[0]));
        std::string key;
        std::string value;

        if(!indented)
        {
            // 无缩进内容只可能是顶层标量，或 mosaic:/streams: 段落入口。
            if(section == ConfigSection::Streams)
            {
                error_message = lineError(
                    line_number,
                    "top-level fields must appear before streams");
                return false;
            }
            section = ConfigSection::TopLevel;

            if(!parseKeyValue(content, key, value))
            {
                error_message = lineError(line_number, "expected key: value");
                return false;
            }

            if(key == "model")
            {
                if(!model_path.empty() || value.empty())
                {
                    error_message = lineError(
                        line_number, "model must be specified once and be non-empty");
                    return false;
                }
                model_path = value;
            }
            else if(key == "labels")
            {
                if(!labels_path.empty() || value.empty())
                {
                    error_message = lineError(
                        line_number, "labels must be specified once and be non-empty");
                    return false;
                }
                labels_path = value;
            }
            else if(key == "max_frames")
            {
                if(has_max_frames || !parseNonNegativeInteger(value, max_frames))
                {
                    error_message = lineError(
                        line_number, "max_frames must be a non-negative integer");
                    return false;
                }
                has_max_frames = true;
            }
            else if(key == "queue_capacity")
            {
                if(queue_capacity > 0 || !parseNonNegativeInteger(value, queue_capacity) ||
                   queue_capacity <= 0)
                {
                    error_message = lineError(
                        line_number, "queue_capacity must be a positive integer");
                    return false;
                }
            }
            else if(key == "mosaic")
            {
                if(has_mosaic || !value.empty())
                {
                    error_message = lineError(
                        line_number, "mosaic must appear once as an empty mapping key");
                    return false;
                }
                has_mosaic = true;
                section = ConfigSection::Mosaic;
            }
            else if(key == "streams")
            {
                if(!value.empty())
                {
                    error_message = lineError(
                        line_number, "streams must appear once as an empty mapping key");
                    return false;
                }
                section = ConfigSection::Streams;
            }
            else
            {
                error_message = lineError(
                    line_number, "unsupported top-level key: " + key);
                return false;
            }
            continue;
        }

        if(section == ConfigSection::Mosaic)
        {
            // Mosaic 只有一个共享 output 和一组画布/帧率参数；启用时各 stream
            // 不应再配置独立 output。
            if(!parseKeyValue(content, key, value) || value.empty())
            {
                error_message = lineError(
                    line_number, "expected a mosaic field with a non-empty value");
                return false;
            }

            if(key == "enabled")
            {
                if(has_mosaic_enabled || !parseBoolean(value, mosaic_config.enabled))
                {
                    error_message = lineError(
                        line_number, "mosaic.enabled must be true or false");
                    return false;
                }
                has_mosaic_enabled = true;
            }
            else if(key == "output")
            {
                if(!mosaic_config.output_url.empty())
                {
                    error_message = lineError(line_number, "duplicate mosaic.output");
                    return false;
                }
                mosaic_config.output_url = value;
            }
            else if(key == "width")
            {
                if(has_mosaic_width || !parseNonNegativeInteger(value, mosaic_config.width))
                {
                    error_message = lineError(
                        line_number, "mosaic.width must be a positive even integer");
                    return false;
                }
                has_mosaic_width = true;
            }
            else if(key == "height")
            {
                if(has_mosaic_height || !parseNonNegativeInteger(value, mosaic_config.height))
                {
                    error_message = lineError(
                        line_number, "mosaic.height must be a positive even integer");
                    return false;
                }
                has_mosaic_height = true;
            }
            else if(key == "fps")
            {
                if(has_mosaic_fps || !parseNonNegativeInteger(value, mosaic_config.fps))
                {
                    error_message = lineError(
                        line_number, "mosaic.fps must be a positive integer");
                    return false;
                }
                has_mosaic_fps = true;
            }
            else
            {
                error_message = lineError(
                    line_number, "unsupported mosaic key: " + key);
                return false;
            }
            continue;
        }

        if(section != ConfigSection::Streams)
        {
            error_message = lineError(
                line_number, "indented field must belong to mosaic or streams");
            return false;
        }

        if(content.front() == '-')
        {
            if(!finishStream())
                return false;
            current_stream = {};
            const std::string first_field = trim(content.substr(1));
            if(!parseKeyValue(first_field, key, value) || key != "name" ||
               value.empty())
            {
                error_message = lineError(
                    line_number, "each stream must begin with '- name: <name>'");
                return false;
            }
            current_stream.name = value;
            continue;
        }

        if(current_stream.name.empty() || !parseKeyValue(content, key, value) ||
           value.empty())
        {
            error_message = lineError(
                line_number, "expected a stream field with a non-empty value");
            return false;
        }

        if(!parseStreamField(current_stream, key, value))
        {
            error_message = lineError(
                line_number, "unsupported or duplicate stream key: " + key);
            return false;
        }
    }

    if(!finishStream())
        return false;

    if(model_path.empty() || labels_path.empty() || !has_max_frames ||
       queue_capacity == 0 || configs.empty())
    {
        error_message = "config must contain model, labels, max_frames, "
            "queue_capacity and at least one stream";
        return false;
    }

    if(has_mosaic && !has_mosaic_enabled)
    {
        error_message = "mosaic.enabled must be specified when mosaic is present";
        return false;
    }

    if(mosaic_config.enabled &&
       (mosaic_config.output_url.empty() ||
        mosaic_config.width <= 0 || mosaic_config.height <= 0 ||
        mosaic_config.fps <= 0 || (mosaic_config.width & 1) ||
        (mosaic_config.height & 1)))
    {
        error_message = "enabled mosaic requires non-empty output, positive even "
            "width/height and positive fps";
        return false;
    }

    // 顶层公共值复制到每条现有 PipelineConfig，之后直接交给 PipelineManager，
    // CLI 和 config 两种入口从这里起复用完全相同的运行架构。
    for(PipelineConfig& config : configs)
    {
        config.model_path = model_path;
        config.labels_path = labels_path;
        config.max_frames = max_frames;
        config.queue_capacity = queue_capacity;
    }

    return true;
}
