#ifndef RKNN_DETECTOR_H
#define RKNN_DETECTOR_H

#include <stdint.h>

#include <string>
#include <vector>

#include "common.h"
#include "rknn_api.h"

class RKNNDetector
{
public:
    RKNNDetector();
    ~RKNNDetector();

    bool loadModel(const std::string& model_path, const std::string& labels_path);
    bool inference(
        const uint8_t* input_data,
        size_t input_size,
        int source_width,
        int source_height,
        std::vector<Detection>& detections);

    int inputWidth() const;
    int inputHeight() const;
    void printProfilingStats() const;

private:
    bool loadLabels(const std::string& labels_path);
    bool postprocessRawOutputs(
        const std::vector<rknn_output>& outputs,
        int source_width,
        int source_height,
        std::vector<Detection>& detections);
    static float intersectionOverUnion(const Detection& lhs, const Detection& rhs);

    rknn_context context_;
    rknn_input_output_num io_count_;
    rknn_tensor_attr input_attribute_;
    std::vector<rknn_tensor_attr> output_attributes_;
    std::vector<std::string> labels_;
    int input_width_;
    int input_height_;
    int input_channels_;
    bool initialized_;
    bool runtime_perf_run_available_;
    LatencyStats inputs_set_stats_;
    LatencyStats rknn_run_stats_;
    LatencyStats outputs_get_stats_;
    LatencyStats inference_api_stats_;
    LatencyStats runtime_perf_run_stats_;
    LatencyStats candidate_generation_stats_;
    LatencyStats sort_nms_stats_;
    LatencyStats postprocess_stats_;
};

#endif
