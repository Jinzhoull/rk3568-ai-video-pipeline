#include "config_loader.h"

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>

#include <fstream>

namespace
{
enum class ConfigSection
{
    TopLevel,
    Mosaic,
    Streams
};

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

std::string stripComment(const std::string& text)
{
    bool quoted = false;
    char quote = '\0';
    for(size_t index = 0; index < text.size(); ++index)
    {
        const char current = text[index];
        if((current == '\'' || current == '"') &&
           (index == 0 || text[index - 1] != '\\'))
        {
            if(!quoted)
            {
                quoted = true;
                quote = current;
            }
            else if(current == quote)
            {
                quoted = false;
            }
        }
        else if(current == '#' && !quoted)
        {
            return text.substr(0, index);
        }
    }

    return text;
}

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

bool parseNonNegativeInteger(const std::string& text, int& value)
{
    char* end = nullptr;
    const long parsed = strtol(text.c_str(), &end, 10);
    if(text.empty() || !end || *end != '\0' || parsed < 0 || parsed > INT_MAX)
        return false;

    value = static_cast<int>(parsed);
    return true;
}

bool parseBoolean(const std::string& text, bool& value)
{
    if(text == "true")
    {
        value = true;
        return true;
    }
    if(text == "false")
    {
        value = false;
        return true;
    }
    return false;
}

bool validateStream(
    const PipelineConfig& config,
    size_t stream_index,
    bool mosaic_enabled,
    std::string& error_message)
{
    if(config.name.empty() || config.input_url.empty())
    {
        char buffer[128] = {0};
        snprintf(
            buffer,
            sizeof(buffer),
            "stream %zu must contain non-empty name and input",
            stream_index);
        error_message = buffer;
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

std::string lineError(size_t line_number, const std::string& message)
{
    return "line " + std::to_string(line_number) + ": " + message;
}
}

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
    bool has_model = false;
    bool has_labels = false;
    bool has_max_frames = false;
    bool has_queue_capacity = false;
    bool has_mosaic = false;
    bool has_mosaic_enabled = false;
    bool has_mosaic_output = false;
    bool has_mosaic_width = false;
    bool has_mosaic_height = false;
    bool has_mosaic_fps = false;
    bool has_streams = false;
    bool has_current_stream = false;
    ConfigSection section = ConfigSection::TopLevel;
    PipelineConfig current_stream = {};
    std::string line;
    size_t line_number = 0;

    while(std::getline(input, line))
    {
        ++line_number;
        const std::string without_comment = stripComment(line);
        const std::string content = trim(without_comment);
        if(content.empty())
            continue;

        const bool indented = !without_comment.empty() &&
            isspace(static_cast<unsigned char>(without_comment[0]));
        std::string key;
        std::string value;

        if(!indented)
        {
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
                if(has_model || value.empty())
                {
                    error_message = lineError(
                        line_number, "model must be specified once and be non-empty");
                    return false;
                }
                model_path = value;
                has_model = true;
            }
            else if(key == "labels")
            {
                if(has_labels || value.empty())
                {
                    error_message = lineError(
                        line_number, "labels must be specified once and be non-empty");
                    return false;
                }
                labels_path = value;
                has_labels = true;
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
                if(has_queue_capacity || !parseNonNegativeInteger(value, queue_capacity) ||
                   queue_capacity <= 0)
                {
                    error_message = lineError(
                        line_number, "queue_capacity must be a positive integer");
                    return false;
                }
                has_queue_capacity = true;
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
                if(has_streams || !value.empty())
                {
                    error_message = lineError(
                        line_number, "streams must appear once as an empty mapping key");
                    return false;
                }
                has_streams = true;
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
                if(has_mosaic_output)
                {
                    error_message = lineError(line_number, "duplicate mosaic.output");
                    return false;
                }
                mosaic_config.output_url = value;
                has_mosaic_output = true;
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

        if(content.compare(0, 1, "-") == 0)
        {
            if(has_current_stream)
            {
                if(!validateStream(
                    current_stream,
                    configs.size(),
                    mosaic_config.enabled,
                    error_message))
                {
                    return false;
                }
                configs.push_back(current_stream);
            }

            current_stream = {};
            has_current_stream = true;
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

        if(!has_current_stream || !parseKeyValue(content, key, value) ||
           value.empty())
        {
            error_message = lineError(
                line_number, "expected a stream field with a non-empty value");
            return false;
        }

        if(key == "input" && current_stream.input_url.empty())
            current_stream.input_url = value;
        else if(key == "input_type" && current_stream.input_type.empty())
            current_stream.input_type = value;
        else if(key == "width" && current_stream.camera_width == 0 && parseNonNegativeInteger(value, current_stream.camera_width))
            ;
        else if(key == "height" && current_stream.camera_height == 0 && parseNonNegativeInteger(value, current_stream.camera_height))
            ;
        else if(key == "fps" && current_stream.camera_fps == 0 && parseNonNegativeInteger(value, current_stream.camera_fps))
            ;
        else if(key == "output" && current_stream.output_url.empty())
            current_stream.output_url = value;
        else
        {
            error_message = lineError(
                line_number, "unsupported or duplicate stream key: " + key);
            return false;
        }
    }

    if(has_current_stream)
    {
        if(!validateStream(
            current_stream,
            configs.size(),
            mosaic_config.enabled,
            error_message))
        {
            return false;
        }
        configs.push_back(current_stream);
    }

    if(!has_model || !has_labels || !has_max_frames || !has_queue_capacity ||
       !has_streams || configs.empty())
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
       (!has_mosaic_output || !has_mosaic_width || !has_mosaic_height ||
        !has_mosaic_fps || mosaic_config.output_url.empty() ||
        mosaic_config.width <= 0 || mosaic_config.height <= 0 ||
        mosaic_config.fps <= 0 || (mosaic_config.width & 1) ||
        (mosaic_config.height & 1)))
    {
        error_message = "enabled mosaic requires non-empty output, positive even "
            "width/height and positive fps";
        return false;
    }

    for(PipelineConfig& config : configs)
    {
        config.model_path = model_path;
        config.labels_path = labels_path;
        config.max_frames = max_frames;
        config.queue_capacity = queue_capacity;
    }

    return true;
}
