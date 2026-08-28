#include "rknn_detector.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace
{
const float kConfidenceThreshold = 0.25f;
const float kNmsThreshold = 0.45f;
const size_t kMaximumDetections = 100;
const int kYoloValuesPerCandidate = 85;
const int kYoloClassCount = 80;
}

RKNNDetector::RKNNDetector()
    : context_(0),
      input_width_(0),
      input_height_(0),
      input_channels_(0),
      initialized_(false),
      runtime_perf_run_available_(false)
{
    memset(&io_count_, 0, sizeof(io_count_));
    memset(&input_attribute_, 0, sizeof(input_attribute_));
}

RKNNDetector::~RKNNDetector()
{
    if(initialized_)
        rknn_destroy(context_);
}

bool RKNNDetector::loadModel(
    const std::string& model_path,
    const std::string& labels_path)
{
    FILE* fp = fopen(model_path.c_str(), "rb");
    if(!fp)
    {
        printf("open RKNN model failed: %s\n", model_path.c_str());
        return false;
    }

    fseek(fp, 0, SEEK_END);
    long model_size = ftell(fp);
    rewind(fp);

    if(model_size <= 0)
    {
        fclose(fp);
        return false;
    }

    std::vector<uint8_t> model_data(model_size);
    size_t read_size = fread(model_data.data(), 1, model_data.size(), fp);
    fclose(fp);

    if(read_size != model_data.size())
    {
        printf("read RKNN model failed\n");
        return false;
    }

    int ret = rknn_init(
        &context_, model_data.data(), model_data.size(), 0, nullptr);
    if(ret < 0)
    {
        printf("rknn_init failed: %d\n", ret);
        return false;
    }

    initialized_ = true;

    rknn_sdk_version sdk_version = {};
    ret = rknn_query(
        context_, RKNN_QUERY_SDK_VERSION,
        &sdk_version, sizeof(sdk_version));
    if(ret == 0)
    {
        printf("RKNN Runtime version: %s\n", sdk_version.api_version);
        printf("RKNN Driver version: %s\n", sdk_version.drv_version);
    }
    else
    {
        printf("query RKNN Runtime/Driver version failed: %d\n", ret);
    }

    ret = rknn_query(
        context_, RKNN_QUERY_IN_OUT_NUM, &io_count_, sizeof(io_count_));
    if(ret < 0 || io_count_.n_input != 1 || io_count_.n_output == 0)
    {
        printf("query RKNN input/output count failed: %d\n", ret);
        return false;
    }

    input_attribute_.index = 0;
    ret = rknn_query(
        context_, RKNN_QUERY_INPUT_ATTR,
        &input_attribute_, sizeof(input_attribute_));
    if(ret < 0)
    {
        printf("query RKNN input attribute failed: %d\n", ret);
        return false;
    }

    if(input_attribute_.fmt == RKNN_TENSOR_NHWC)
    {
        input_height_ = input_attribute_.dims[1];
        input_width_ = input_attribute_.dims[2];
        input_channels_ = input_attribute_.dims[3];
    }
    else
    {
        input_channels_ = input_attribute_.dims[1];
        input_height_ = input_attribute_.dims[2];
        input_width_ = input_attribute_.dims[3];
    }

    output_attributes_.resize(io_count_.n_output);
    for(uint32_t index = 0; index < io_count_.n_output; ++index)
    {
        memset(&output_attributes_[index], 0, sizeof(rknn_tensor_attr));
        output_attributes_[index].index = index;
        ret = rknn_query(
            context_, RKNN_QUERY_OUTPUT_ATTR,
            &output_attributes_[index], sizeof(rknn_tensor_attr));
        if(ret < 0)
        {
            printf("query RKNN output %u failed: %d\n", index, ret);
            return false;
        }
    }

    loadLabels(labels_path);

    printf(
        "RKNN model loaded: input=%dx%dx%d, outputs=%u\n",
        input_width_, input_height_, input_channels_, io_count_.n_output);
    printf("RKNN input: index=%u dims=", input_attribute_.index);
    for(uint32_t dim = 0; dim < input_attribute_.n_dims; ++dim)
        printf("%s%u", dim ? "x" : "", input_attribute_.dims[dim]);
    printf(
        " type=%s format=%s qnt_type=%s scale=%g zero_point=%d\n",
        get_type_string(input_attribute_.type),
        get_format_string(input_attribute_.fmt),
        get_qnt_type_string(input_attribute_.qnt_type),
        input_attribute_.scale,
        input_attribute_.zp);

    bool all_outputs_int8_affine = !output_attributes_.empty();
    for(uint32_t index = 0; index < io_count_.n_output; ++index)
    {
        const rknn_tensor_attr& attribute = output_attributes_[index];
        printf("RKNN output %u: dims=", index);
        for(uint32_t dim = 0; dim < attribute.n_dims; ++dim)
            printf("%s%u", dim ? "x" : "", attribute.dims[dim]);
        printf(
            " elements=%u type=%s format=%s qnt_type=%s scale=%g "
            "zero_point=%d\n",
            attribute.n_elems,
            get_type_string(attribute.type),
            get_format_string(attribute.fmt),
            get_qnt_type_string(attribute.qnt_type),
            attribute.scale,
            attribute.zp);
        all_outputs_int8_affine = all_outputs_int8_affine &&
            attribute.type == RKNN_TENSOR_INT8 &&
            attribute.qnt_type == RKNN_TENSOR_QNT_AFFINE_ASYMMETRIC;
    }
    printf(
        "RKNN model tensor quantization: %s\n",
        all_outputs_int8_affine ? "INT8 affine outputs" :
        "mixed or non-INT8 outputs");

    return input_width_ > 0 && input_height_ > 0 && input_channels_ == 3;
}

bool RKNNDetector::inference(
    const uint8_t* input_data,
    size_t input_size,
    int source_width,
    int source_height,
    std::vector<Detection>& detections)
{
    detections.clear();

    size_t expected_size = input_width_ * input_height_ * input_channels_;
    if(!initialized_ || !input_data || input_size < expected_size)
        return false;

    rknn_input input;
    memset(&input, 0, sizeof(input));
    input.index = 0;
    input.buf = const_cast<uint8_t*>(input_data);
    input.size = expected_size;
    input.type = RKNN_TENSOR_UINT8;
    input.fmt = RKNN_TENSOR_NHWC;
    input.pass_through = 0;

    const std::chrono::steady_clock::time_point api_start =
        std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point operation_start = api_start;
    int ret = rknn_inputs_set(context_, 1, &input);
    inputs_set_stats_.add(std::chrono::steady_clock::now() - operation_start);
    if(ret < 0)
    {
        printf("rknn_inputs_set failed: %d\n", ret);
        return false;
    }

    operation_start = std::chrono::steady_clock::now();
    ret = rknn_run(context_, nullptr);
    rknn_run_stats_.add(std::chrono::steady_clock::now() - operation_start);
    if(ret < 0)
    {
        printf("rknn_run failed: %d\n", ret);
        return false;
    }

    std::vector<rknn_output> outputs(io_count_.n_output);
    memset(outputs.data(), 0, outputs.size() * sizeof(rknn_output));
    for(uint32_t index = 0; index < io_count_.n_output; ++index)
    {
        outputs[index].index = index;
        outputs[index].want_float = 1;
        outputs[index].is_prealloc = 0;
    }

    operation_start = std::chrono::steady_clock::now();
    ret = rknn_outputs_get(
        context_, io_count_.n_output, outputs.data(), nullptr);
    outputs_get_stats_.add(
        std::chrono::steady_clock::now() - operation_start);
    if(ret < 0)
    {
        printf("rknn_outputs_get failed: %d\n", ret);
        return false;
    }
    inference_api_stats_.add(std::chrono::steady_clock::now() - api_start);

    rknn_perf_run perf_run = {};
    ret = rknn_query(
        context_, RKNN_QUERY_PERF_RUN, &perf_run, sizeof(perf_run));
    if(ret == 0 && perf_run.run_duration >= 0)
    {
        runtime_perf_run_available_ = true;
        runtime_perf_run_stats_.add(std::chrono::microseconds(
            perf_run.run_duration));
    }

    bool success = postprocessRawOutputs(
        outputs,
        source_width,
        source_height,
        detections);

    rknn_outputs_release(context_, io_count_.n_output, outputs.data());
    return success;
}

int RKNNDetector::inputWidth() const
{
    return input_width_;
}

int RKNNDetector::inputHeight() const
{
    return input_height_;
}

void RKNNDetector::printProfilingStats() const
{
    printLatencyStats("rknn_inputs_set", inputs_set_stats_);
    printLatencyStats("rknn_run", rknn_run_stats_);
    printLatencyStats("rknn_outputs_get", outputs_get_stats_);
    printLatencyStats("RKNN inference API total (inputs_set through outputs_get)",
                      inference_api_stats_);
    printLatencyStats("YOLO decode / candidate generation",
                      candidate_generation_stats_);
    printLatencyStats("YOLO sort + NMS", sort_nms_stats_);
    printLatencyStats("YOLO postprocess total", postprocess_stats_);
    if(runtime_perf_run_available_)
        printLatencyStats("RKNN runtime reported NPU run", runtime_perf_run_stats_);
    else
        printf("[AI profile] RKNN runtime reported NPU run: unavailable\n");
}

bool RKNNDetector::loadLabels(const std::string& labels_path)
{
    labels_.clear();

    FILE* file = fopen(labels_path.c_str(), "r");
    if(!file)
    {
        printf("labels unavailable, detections will use class ids\n");
        return false;
    }

    char line[256];
    while(fgets(line, sizeof(line), file))
    {
        std::string label(line);
        while(!label.empty() &&
              (label.back() == '\n' || label.back() == '\r'))
        {
            label.pop_back();
        }

        if(!label.empty())
            labels_.push_back(label);
    }

    fclose(file);
    return !labels_.empty();
}

bool RKNNDetector::postprocessRawOutputs(
    const std::vector<rknn_output>& outputs,
    int source_width,
    int source_height,
    std::vector<Detection>& detections)
{
    if(outputs.size() < 4 || output_attributes_.size() < 4)
    {
        printf("YOLOv5 requires three raw detection-head outputs\n");
        return false;
    }

    static const float anchors[3][3][2] = {
        {{10.0f, 13.0f}, {16.0f, 30.0f}, {33.0f, 23.0f}},
        {{30.0f, 61.0f}, {62.0f, 45.0f}, {59.0f, 119.0f}},
        {{116.0f, 90.0f}, {156.0f, 198.0f}, {373.0f, 326.0f}}
    };

    std::vector<Detection> candidates;
    candidates.reserve(256);

    const float x_scale =
        static_cast<float>(source_width) / input_width_;
    const float y_scale =
        static_cast<float>(source_height) / input_height_;

    const auto sigmoid = [](float value)
    {
        return 1.0f / (1.0f + std::exp(-value));
    };

    const std::chrono::steady_clock::time_point postprocess_start =
        std::chrono::steady_clock::now();
    const std::chrono::steady_clock::time_point candidate_start =
        std::chrono::steady_clock::now();
    for(int head_index = 0; head_index < 3; ++head_index)
    {
        const int output_index = head_index + 1;
        const size_t values_per_grid_cell = static_cast<size_t>(3) *
            kYoloValuesPerCandidate;
        const size_t element_count = output_attributes_[output_index].n_elems;
        if(!outputs[output_index].buf ||
           element_count == 0 || element_count % values_per_grid_cell != 0)
        {
            printf(
                "unsupported YOLOv5 head %d: elements=%u\n",
                head_index,
                output_attributes_[output_index].n_elems);
            return false;
        }

        const size_t grid_cells = element_count / values_per_grid_cell;
        const int grid = static_cast<int>(std::sqrt(grid_cells));
        if(grid <= 0 || static_cast<size_t>(grid) * grid != grid_cells ||
           input_width_ % grid != 0 || input_height_ % grid != 0)
        {
            printf(
                "unsupported YOLOv5 head %d grid: elements=%u\n",
                head_index,
                output_attributes_[output_index].n_elems);
            return false;
        }

        const float* output = static_cast<const float*>(
            outputs[output_index].buf);
        const auto valueAt = [&](int anchor, int value, int y, int x)
        {
            size_t index =
                (((static_cast<size_t>(anchor) * grid + y) * grid + x) *
                 kYoloValuesPerCandidate) + value;
            return output[index];
        };

        const float x_stride = static_cast<float>(input_width_) / grid;
        const float y_stride = static_cast<float>(input_height_) / grid;
        for(int anchor = 0; anchor < 3; ++anchor)
        {
            for(int y = 0; y < grid; ++y)
            {
                for(int x = 0; x < grid; ++x)
                {
                    float raw_objectness = valueAt(anchor, 4, y, x);
                    if(!std::isfinite(raw_objectness))
                        continue;

                    float objectness = sigmoid(raw_objectness);
                    if(objectness < kConfidenceThreshold)
                        continue;

                    int best_class = 0;
                    float first_score = valueAt(anchor, 5, y, x);
                    if(!std::isfinite(first_score))
                        continue;
                    float best_class_score = sigmoid(first_score);
                    bool valid_scores = true;
                    for(int class_id = 1;
                        class_id < kYoloClassCount;
                        ++class_id)
                    {
                        float raw_score = valueAt(
                            anchor, 5 + class_id, y, x);
                        if(!std::isfinite(raw_score))
                        {
                            valid_scores = false;
                            break;
                        }

                        float class_score = sigmoid(raw_score);
                        if(class_score > best_class_score)
                        {
                            best_class_score = class_score;
                            best_class = class_id;
                        }
                    }

                    if(!valid_scores)
                        continue;

                    float confidence = objectness * best_class_score;
                    if(!std::isfinite(confidence) ||
                       confidence < kConfidenceThreshold)
                    {
                        continue;
                    }

                    float raw_x = valueAt(anchor, 0, y, x);
                    float raw_y = valueAt(anchor, 1, y, x);
                    float raw_width = valueAt(anchor, 2, y, x);
                    float raw_height = valueAt(anchor, 3, y, x);
                    if(!std::isfinite(raw_x) || !std::isfinite(raw_y) ||
                       !std::isfinite(raw_width) ||
                       !std::isfinite(raw_height))
                    {
                        continue;
                    }

                    float center_x =
                        (sigmoid(raw_x) * 2.0f - 0.5f + x) * x_stride;
                    float center_y =
                        (sigmoid(raw_y) * 2.0f - 0.5f + y) * y_stride;
                    float width = std::pow(
                        sigmoid(raw_width) * 2.0f, 2.0f) *
                        anchors[head_index][anchor][0];
                    float height = std::pow(
                        sigmoid(raw_height) * 2.0f, 2.0f) *
                        anchors[head_index][anchor][1];

                    center_x *= x_scale;
                    center_y *= y_scale;
                    width *= x_scale;
                    height *= y_scale;

                    Detection detection;
                    detection.class_id = best_class;
                    detection.confidence = confidence;
                    detection.x1 = std::max(
                        0.0f, center_x - width * 0.5f);
                    detection.y1 = std::max(
                        0.0f, center_y - height * 0.5f);
                    detection.x2 = std::min(
                        static_cast<float>(source_width - 1),
                        center_x + width * 0.5f);
                    detection.y2 = std::min(
                        static_cast<float>(source_height - 1),
                        center_y + height * 0.5f);
                    if(detection.x2 <= detection.x1 ||
                       detection.y2 <= detection.y1)
                    {
                        continue;
                    }

                    detection.label =
                        best_class < static_cast<int>(labels_.size())
                        ? labels_[best_class]
                        : std::string("class_") +
                          std::to_string(best_class);
                    candidates.push_back(detection);
                }
            }
        }
    }

    candidate_generation_stats_.add(
        std::chrono::steady_clock::now() - candidate_start);

    const std::chrono::steady_clock::time_point nms_start =
        std::chrono::steady_clock::now();
    std::sort(
        candidates.begin(), candidates.end(),
        [](const Detection& lhs, const Detection& rhs)
        {
            return lhs.confidence > rhs.confidence;
        });

    for(const Detection& candidate : candidates)
    {
        bool suppressed = false;
        for(const Detection& selected : detections)
        {
            if(candidate.class_id == selected.class_id &&
               intersectionOverUnion(candidate, selected) > kNmsThreshold)
            {
                suppressed = true;
                break;
            }
        }

        if(!suppressed)
        {
            detections.push_back(candidate);
            if(detections.size() >= kMaximumDetections)
                break;
        }
    }

    sort_nms_stats_.add(std::chrono::steady_clock::now() - nms_start);
    postprocess_stats_.add(
        std::chrono::steady_clock::now() - postprocess_start);

    return true;
}

float RKNNDetector::intersectionOverUnion(
    const Detection& lhs,
    const Detection& rhs)
{
    float intersection_x1 = std::max(lhs.x1, rhs.x1);
    float intersection_y1 = std::max(lhs.y1, rhs.y1);
    float intersection_x2 = std::min(lhs.x2, rhs.x2);
    float intersection_y2 = std::min(lhs.y2, rhs.y2);
    float intersection_width = std::max(0.0f, intersection_x2 - intersection_x1);
    float intersection_height = std::max(0.0f, intersection_y2 - intersection_y1);
    float intersection = intersection_width * intersection_height;
    float lhs_area = std::max(0.0f, lhs.x2 - lhs.x1) *
                     std::max(0.0f, lhs.y2 - lhs.y1);
    float rhs_area = std::max(0.0f, rhs.x2 - rhs.x1) *
                     std::max(0.0f, rhs.y2 - rhs.y1);
    float union_area = lhs_area + rhs_area - intersection;

    return union_area > 0.0f ? intersection / union_area : 0.0f;
}
