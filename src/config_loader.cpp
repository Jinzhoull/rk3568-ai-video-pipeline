/*
 * 读取项目约定的 YAML 字段，生成各路输入和输出配置。
 */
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

/** @brief 独立输出要求每路填写输出地址。多路输出模式只填写合成视频的输出地址。 */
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
 * @brief 按行读取配置，检查必填项、缩进和数值范围。
 * 相对路径以程序启动目录为准，重复的流名称和输出地址由管理器检查。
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

    // 先读公共参数和合成设置，再读各路输入。streams 必须放在最后。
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
            // 多路输出模式共用一个推流地址、一张画布和同一输出帧率。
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
