/*
 * 检测接口：持有一个 RKNN context，接收 RGB，输出原图坐标 Detection 列表。
 */
// 核心模块接口：职责、数据边界与资源约束见对应实现文件和 architecture.md。
#ifndef RKNN_DETECTOR_H
#define RKNN_DETECTOR_H

#include <stdint.h>

#include <string>
#include <vector>

#include "common.h"
#include "benchmark_stats.h"
#include "rknn_api.h"

/**
 * @brief 加载 RKNN YOLOv5n 模型，在 RK3568 NPU 上推理并完成 YOLO 后处理。
 *
 * RKNN 是 Rockchip 的 NPU Runtime。RGA 输出的 RGB tensor 通过
 * rknn_inputs_set 交给 context，rknn_run 启动 NPU，三个 YOLO detection head
 * 经 grid/anchor 解码、置信度筛选和 NMS 后映射回原视频坐标。
 */
class RKNNDetector
{
public:
    /** @brief 设置可选基准输出名称，不影响模型和推理参数。 */
    void setBenchmarkName(const std::string& name) { benchmark_.start(name + ".rknn"); }
    /** @brief 构造空 RKNN context 和空性能统计。 */
    RKNNDetector();
    /** @brief 销毁 RKNN context，释放 Runtime 内部模型和 NPU 资源。 */
    ~RKNNDetector();

    /** @brief 读取 .rknn/labels，初始化 context 并查询全部 tensor 属性。 */
    bool loadModel(const std::string& model_path, const std::string& labels_path);
    /**
     * @brief 对一张模型尺寸 RGB 图像执行推理并返回原视频坐标检测框。
     * @param input_data RGA 输出的 RGB888 数据。
     * @param input_size 输入字节数。
     * @param source_width/source_height 原视频尺寸，用于坐标反变换。
     * @param detections 输出 Detection 列表。
     */
    bool inference(
        const uint8_t* input_data,
        size_t input_size,
        int source_width,
        int source_height,
        std::vector<Detection>& detections);

    /** @brief 返回模型 input tensor 宽度，供 RGA 动态选择 resize 尺寸。 */
    int inputWidth() const;
    /** @brief 返回模型 input tensor 高度。 */
    int inputHeight() const;
    /** @brief 打印 RKNN API、候选框生成及 NMS 的累计耗时。 */
    void printProfilingStats() const;

private:
    /** @brief 逐行读取 COCO 类别名称，索引与模型 class_id 对齐。 */
    bool loadLabels(const std::string& labels_path);
    /**
     * @brief 解码三个 YOLO 原始输出 head，筛选候选框并执行 NMS。
     *
     * 每个 head 对应不同尺度的 feature map；grid 定位网格单元，anchor 表示先验框，
     * sigmoid 将网络输出约束为概率/偏移。NMS（非极大值抑制）删除同类别高度重叠
     * 的低置信度框，避免同一目标重复显示。
     */
    bool postprocessRawOutputs(
        const std::vector<rknn_output>& outputs,
        int source_width,
        int source_height,
        std::vector<Detection>& detections);
    /** @brief 计算两个检测框的交并比 IoU，供 NMS 判断重叠程度。 */
    static float intersectionOverUnion(const Detection& lhs, const Detection& rhs);

    rknn_context context_;
    mutable BenchmarkStats benchmark_;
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
