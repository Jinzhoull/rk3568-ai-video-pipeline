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

private:
    bool loadLabels(const std::string& labels_path);
    bool postprocessRawOutputs(
        const std::vector<rknn_output>& outputs,
        int source_width,
        int source_height,
        std::vector<Detection>& detections) const;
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
};

#endif
