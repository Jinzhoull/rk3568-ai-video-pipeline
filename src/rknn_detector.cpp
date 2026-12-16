/*
 * RKNN 推理端：加载模型与标签，提交 UINT8 NHWC 输入，取得浮点检测头。
 * 后处理解析三个原始头，筛选置信度，映射原图坐标并执行同类 NMS。
 */
// 核心实现模块：保留实时性、帧所有权与硬件资源约束。
// 教学重点：RKNN 输入 RGB tensor，输出 YOLO head；后处理负责解码、NMS 和坐标映射。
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

/** @brief 构造空 RKNN detector，并清零尚未查询的 tensor 属性。 */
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

/**
 * @brief 销毁 RKNN context。
 *
 * context 拥有 Runtime 中的模型、tensor 和 NPU 调度资源；只有 rknn_init 成功后
 * initialized_ 才为 true，从而保证加载中途失败也不会销毁无效句柄。
 */
RKNNDetector::~RKNNDetector()
{
    if(initialized_)
        rknn_destroy(context_);
}

/**
 * @brief 从磁盘加载 RKNN 模型、建立 context 并查询输入输出 tensor 元数据。
 *
 * 工作流程：读取完整 .rknn → rknn_init → 查询 Runtime/Driver 版本 → 查询 I/O
 * 数量与 tensor 属性 → 根据 NHWC/NCHW 得到模型输入尺寸 → 读取 labels。
 * tensor 是多维数组的描述；type 表示元素类型，fmt 表示维度布局，qnt_type/
 * scale/zero point 描述 INT8 量化。模型 context 随本对象存在，供每帧 inference
 * 串行复用，避免重复加载模型。
 *
 * @param model_path RKNN Toolkit2 转换出的模型文件。
 * @param labels_path 与 class_id 顺序一致的标签文件。
 * @return 模型具有一个三通道有效输入并成功初始化时为 true。
 */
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

    // rknn_init 在 RKNN Runtime 内创建 context；NPU 是 RK3568 的神经网络加速器，
    // rknn_run 会把已编译模型提交给它执行。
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

    // NHWC 与 NCHW 只是维度排列不同，RGA resize 尺寸不能硬编码为 640，必须
    // 从当前 320 INT8 或历史对照模型的实际 input tensor 推导。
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

    // 保存每个输出的元素数量和量化信息，后处理据此推导三个 detection head
    // 的 feature-map grid，而不是把 640 模型的 80/40/20 写死。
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

    // 实际属性同时用于确认模型是否为 INT8 affine 输出；日志是部署环境的
    // 可复现证据，不依赖模型文件名猜测精度类型。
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

/**
 * @brief 对一帧 RGB tensor 执行 RKNN 推理并返回原图坐标 Detection。
 *
 * 数据流：RGA RGB888 → rknn_inputs_set → rknn_run(NPU) →
 * rknn_outputs_get → YOLO postprocess → Detection snapshot。
 * outputs_get 使用 want_float=1，让 Runtime 把量化输出反量化为 float，后处理可
 * 对 FP16/INT8 对照模型共用同一套数学逻辑。Runtime 分配的 output buffer 必须
 * 在后处理完成后用 rknn_outputs_release 归还，不能跨下一次 inference 保存。
 *
 * @param input_data RGA 输出的 RGB888 buffer。
 * @param input_size 输入 buffer 可用字节数。
 * @param source_width/source_height 原视频有效尺寸。
 * @param detections 输出当前帧检测结果，进入函数时先清空。
 * @return RKNN 三阶段和 YOLO 后处理均成功时为 true。
 */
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

    //  配置输入
    rknn_input input;
    memset(&input, 0, sizeof(input));
    input.index = 0;
    input.buf = const_cast<uint8_t*>(input_data);
    input.size = expected_size;
    input.type = RKNN_TENSOR_UINT8;//数据是 uint8
    input.fmt = RKNN_TENSOR_NHWC; //内存排列NHWC
    input.pass_through = 0;//不直接传递给 NPU，Runtime 会把 UINT8 转为 FP32

    const std::chrono::steady_clock::time_point api_start =
        std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point operation_start = api_start;
    int ret = rknn_inputs_set(context_, 1, &input);//设置输入
    inputs_set_stats_.add(std::chrono::steady_clock::now() - operation_start);
    benchmark_.latency("inputs_set_ms", operation_start);
    if(ret < 0)
    {
        printf("rknn_inputs_set failed: %d\n", ret);
        return false;
    }

    //NPU 同步执行
    operation_start = std::chrono::steady_clock::now();
    ret = rknn_run(context_, nullptr);//阻塞的，调用线程会一直等到 NPU 算完才返回
    rknn_run_stats_.add(std::chrono::steady_clock::now() - operation_start);
    benchmark_.latency("run_ms", operation_start);
    if(ret < 0)
    {
        printf("rknn_run failed: %d\n", ret);
        return false;
    }

    // 构造 output 描述符
    std::vector<rknn_output> outputs(io_count_.n_output);//模型输出个数
    memset(outputs.data(), 0, outputs.size() * sizeof(rknn_output));
    for(uint32_t index = 0; index < io_count_.n_output; ++index)
    {
        outputs[index].index = index;
        outputs[index].want_float = 1;//让 Runtime 把量化输出反量化成 float
        outputs[index].is_prealloc = 0;//Runtime 自己分配 buffer，调用方不预分配
    }

    //取输出
    operation_start = std::chrono::steady_clock::now();
    ret = rknn_outputs_get(
        context_, io_count_.n_output, outputs.data(), nullptr);
    outputs_get_stats_.add(
        std::chrono::steady_clock::now() - operation_start);
    benchmark_.latency("outputs_get_ms", operation_start);
    if(ret < 0)
    {
        printf("rknn_outputs_get failed: %d\n", ret);
        return false;
    }
    inference_api_stats_.add(std::chrono::steady_clock::now() - api_start);
    benchmark_.latency("api_total_ms", api_start);

    // 查询 NPU上一次执行耗时
    rknn_perf_run perf_run = {};
    ret = rknn_query(
        context_, RKNN_QUERY_PERF_RUN, &perf_run, sizeof(perf_run));
    if(ret == 0 && perf_run.run_duration >= 0)
    {
        runtime_perf_run_available_ = true;
        runtime_perf_run_stats_.add(std::chrono::microseconds(
            perf_run.run_duration));
    }

    // 后处理 把 RKNN 的原始输出（YOLO 的 grid/box/class 张量）解码成 Detection
    bool success = postprocessRawOutputs(
        outputs,
        source_width,
        source_height,
        detections);

    //归还输出 buffer
    rknn_outputs_release(context_, io_count_.n_output, outputs.data());
    return success;
}

/** @brief 返回 input tensor 宽度，RgaProcessor 用它选择动态 resize 目标。 */
int RKNNDetector::inputWidth() const
{
    return input_width_;
}

/** @brief 返回 input tensor 高度。 */
int RKNNDetector::inputHeight() const
{
    return input_height_;
}

/**
 * @brief 在 Pipeline 结束时输出 RKNN API、YOLO 解码/NMS 的累计性能分解。
 *
 * 不在逐帧热路径打印，避免日志锁和终端 I/O 影响 AI FPS。
 */
void RKNNDetector::printProfilingStats() const
{
    benchmark_.dump();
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

/**
 * @brief 读取每行一个类别名称的标签文件。
 * @param labels_path labels.txt 路径。
 * @return 至少读取到一个非空标签时为 true。
 *
 * 标签缺失不阻止 NPU 推理，后处理会退回 class_N 文本；因此 loadModel 记录
 * 错误但仍能用于诊断模型输出。
 */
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

/**
 * @brief 把 YOLOv5 的三个原始 detection head 解码成原视频坐标检测框。
 *
 * 本模型 output[1..3] 是三个尺度 head，分别擅长小/中/大目标；每个 grid cell
 * 对应 3 个 anchor，每个候选包含 4 个框参数、1 个 objectness 和 80 个类别分数。
 * grid 尺寸由 tensor 元素总数推导，所以 320/640 输入共用此实现。候选框先经过
 * sigmoid、阈值和有限数检查，再按 x/y 独立比例映射回 source_width/height，
 * 最后按置信度排序执行同类别 NMS。
 *
 * NMS（Non-Maximum Suppression，非极大值抑制）保留最高分框，并删除与其 IoU
 * 超过阈值的同类别重复框，从而让 Overlay 不会给同一目标画大量重叠框。
 *
 * @param outputs 本次 Runtime 分配的 float 输出，函数返回前仍有效。
 * @param source_width/source_height 原视频尺寸，用于坐标映射和边界裁剪。
 * @param detections 输出最终最多 kMaximumDetections 个结果。
 * @return 三个 head 的形状与内容合法时为 true。
 */
bool RKNNDetector::postprocessRawOutputs(
    const std::vector<rknn_output>& outputs,
    int source_width,
    int source_height,
    std::vector<Detection>& detections)
{   //模型输出至少 4个，output[0] 是额外输出（不用），output[1..3] 是三个 YOLO head
    if(outputs.size() < 4 || output_attributes_.size() < 4)
    {
        printf("YOLOv5 requires three raw detection-head outputs\n");
        return false;
    }
    //YOLOv5s 的标准 anchor
    static const float anchors[3][3][2] = {
        {{10.0f, 13.0f}, {16.0f, 30.0f}, {33.0f, 23.0f}}, // 小目标（P3/8）
        {{30.0f, 61.0f}, {62.0f, 45.0f}, {59.0f, 119.0f}}, // 中目标（P4/16）
        {{116.0f, 90.0f}, {156.0f, 198.0f}, {373.0f, 326.0f}}  // 大目标（P5/32）
    };

    std::vector<Detection> candidates;
    candidates.reserve(256);

    // 坐标缩放 模型当前采用直接 resize
    const float x_scale =
        static_cast<float>(source_width) / input_width_;
    const float y_scale =
        static_cast<float>(source_height) / input_height_;

    // sigmoid 把网络的任意实数 logit 映射到 0~1，供位置偏移和概率解释。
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
        //推导 grid 尺寸
        // output 0 是当前模型导出的额外输出；经过板端验证的原始 YOLO 三头位于
        // 1~3。每头的 grid 从 n_elems / (3 anchors * 85 values) 求平方根得到。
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
        //grid = sqrt(element_count / 255)
        const size_t grid_cells = element_count / values_per_grid_cell;
        const int grid = static_cast<int>(std::sqrt(grid_cells));
        //校验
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
        const float x_stride = static_cast<float>(input_width_) / grid;
        const float y_stride = static_cast<float>(input_height_) / grid;
        for(int anchor = 0; anchor < 3; ++anchor)
        {
            for(int y = 0; y < grid; ++y)
            {
                for(int x = 0; x < grid; ++x)
                {
                    // 遍历 anchor / y / x
                    const size_t row = static_cast<size_t>(anchor) * grid + y;
                    const size_t candidate_index = row * grid + x;
                    const float* values = output +
                        candidate_index * kYoloValuesPerCandidate;

                    // 置信度筛选
                    float raw_objectness = values[4];
                    if(!std::isfinite(raw_objectness))
                        continue;

                    float objectness = sigmoid(raw_objectness);
                    if(objectness < kConfidenceThreshold)
                        continue;
                    // 找最高类别分数
                    int best_class = 0;
                    float first_score = values[5];
                    if(!std::isfinite(first_score))
                        continue;
                    float best_class_score = sigmoid(first_score);
                    bool valid_scores = true;
                    for(int class_id = 1;
                        class_id < kYoloClassCount;
                        ++class_id)
                    {
                        float raw_score = values[5 + class_id];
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
                    //最终置信度
                    float confidence = objectness * best_class_score;
                    if(!std::isfinite(confidence) ||
                       confidence < kConfidenceThreshold)
                    {
                        continue;
                    }

                    float raw_x = values[0];
                    float raw_y = values[1];
                    float raw_width = values[2];
                    float raw_height = values[3];
                    if(!std::isfinite(raw_x) || !std::isfinite(raw_y) ||
                       !std::isfinite(raw_width) ||
                       !std::isfinite(raw_height))
                    {
                        continue;
                    }

                    // 根据YOLOv5 解码公式计算解码框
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

                    // 映射回原视频坐标
                    center_x *= x_scale;
                    center_y *= y_scale;
                    width *= x_scale;
                    height *= y_scale;

                    Detection detection;
                    detection.class_id = best_class;
                    detection.confidence = confidence;
                    //裁剪到 [0, source_width-1] × [0, source_height-1]，防止框越界。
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
                    //丢弃无效框    
                    if(detection.x2 <= detection.x1 ||
                       detection.y2 <= detection.y1)
                    {
                        continue;
                    }
                    //填 label,有标签文件就用标签名，否则用 class_N 兜底。
                    if(best_class < static_cast<int>(labels_.size()))
                        detection.label = labels_[best_class];
                    else
                        detection.label = "class_" + std::to_string(best_class);
                    //加入候选    
                    candidates.push_back(detection);
                }
            }
        }
    }

    candidate_generation_stats_.add(
        std::chrono::steady_clock::now() - candidate_start);
    benchmark_.latency("candidate_ms", candidate_start);

    const std::chrono::steady_clock::time_point nms_start =
        std::chrono::steady_clock::now();
    // NMS：按置信度排序 + 同类别抑制
    // 按置信度从高到低排序
    std::sort(
        candidates.begin(), candidates.end(),
        [](const Detection& lhs, const Detection& rhs)
        {
            return lhs.confidence > rhs.confidence;
        });

    //同类别框，计算交并比，大于阈值（同一个目标），丢弃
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
    benchmark_.latency("nms_ms", nms_start);
    postprocess_stats_.add(
        std::chrono::steady_clock::now() - postprocess_start);
    benchmark_.latency("postprocess_ms", postprocess_start);

    return true;
}

/**
 * @brief 计算两个矩形的交并比（Intersection over Union）。
 * @param lhs/rhs 两个原视频坐标检测框。
 * @return 交集面积 / 并集面积；无有效并集时返回 0。
 *
 * IoU 与目标绝对尺寸无关，适合 NMS 判断两个框是否描述同一目标。
 */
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
