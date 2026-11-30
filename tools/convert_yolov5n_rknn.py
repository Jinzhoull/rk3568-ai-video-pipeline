# 配置 RK3568 和输入归一化参数，加载 ONNX，使用校准列表量化并导出 RKNN。
# RKNN Toolkit2 转换工具：将既有 YOLOv5n 模型转换为项目使用的 RKNN 模型。
#!/usr/bin/env python3
"""Convert the existing YOLOv5n ONNX export to a quantized RKNN model."""

import argparse
from pathlib import Path

from rknn.api import RKNN


def parse_arguments():
    parser = argparse.ArgumentParser()
    parser.add_argument("--onnx", required=True)
    parser.add_argument("--dataset", required=True)
    parser.add_argument("--output", required=True)
    return parser.parse_args()


def check_return(operation, result):
    if result != 0:
        raise RuntimeError("{} failed: {}".format(operation, result))


def main():
    arguments = parse_arguments()
    onnx_path = Path(arguments.onnx).resolve()
    dataset_path = Path(arguments.dataset).resolve()
    output_path = Path(arguments.output).resolve()
    if not onnx_path.is_file() or not dataset_path.is_file():
        raise RuntimeError("ONNX model or calibration dataset is missing")

    output_path.parent.mkdir(parents=True, exist_ok=True)
    rknn = RKNN(verbose=True)
    try:
        # 输入预处理按 (像素-mean)/std 配置；目标平台和量化参数写入转换过程。
        check_return(
            "rknn.config",
            rknn.config(
                mean_values=[[0, 0, 0]],
                std_values=[[255, 255, 255]],
                quantized_dtype="asymmetric_quantized-8",
                quantized_algorithm="normal",
                quantized_method="channel",
                target_platform="rk3568"))
        check_return("rknn.load_onnx", rknn.load_onnx(model=str(onnx_path)))
        # dataset 是校准图片列表，build 完成后导出板端 Runtime 可加载的模型。
        check_return(
            "rknn.build",
            rknn.build(do_quantization=True, dataset=str(dataset_path)))
        check_return("rknn.export_rknn", rknn.export_rknn(str(output_path)))
    finally:
        rknn.release()

    print("output={}".format(output_path))


if __name__ == "__main__":
    main()
