# 按视频总帧数均匀选择校准帧，保存 JPG，并写出 RKNN 使用的图片路径列表。
# 校准集准备工具：从测试素材生成 INT8 量化所需的代表性样本列表。
#!/usr/bin/env python3
"""Create a temporally distributed RKNN calibration image list from a video."""

import argparse
from pathlib import Path

import cv2


def parse_arguments():
    parser = argparse.ArgumentParser()
    parser.add_argument("--video", required=True)
    parser.add_argument("--output-dir", required=True)
    parser.add_argument("--count", type=int, default=80)
    return parser.parse_args()


def main():
    arguments = parse_arguments()
    if arguments.count <= 0:
        raise ValueError("--count must be positive")

    video_path = Path(arguments.video).resolve()
    output_dir = Path(arguments.output_dir).resolve()
    capture = cv2.VideoCapture(str(video_path))
    if not capture.isOpened():
        raise RuntimeError("cannot open video: {}".format(video_path))

    frame_count = int(capture.get(cv2.CAP_PROP_FRAME_COUNT))
    if frame_count <= 0:
        raise RuntimeError("video does not report a positive frame count")

    selected_count = min(arguments.count, frame_count)
    # 将索引分布在首帧到末帧之间；只有一个样本时分母按 1 处理。
    indices = [
        round(index * (frame_count - 1) / max(selected_count - 1, 1))
        for index in range(selected_count)
    ]

    output_dir.mkdir(parents=True, exist_ok=True)
    paths = []
    for output_index, frame_index in enumerate(indices):
        capture.set(cv2.CAP_PROP_POS_FRAMES, frame_index)
        success, frame = capture.read()
        if not success or frame is None:
            raise RuntimeError("cannot read frame {}".format(frame_index))

        image_path = output_dir / "frame_{:03d}.jpg".format(output_index)
        if not cv2.imwrite(str(image_path), frame):
            raise RuntimeError("cannot write image: {}".format(image_path))
        paths.append(image_path)

    capture.release()
    dataset_path = output_dir / "dataset.txt"
    # RKNN build 接收文本列表：每行一张校准图片的完整路径。
    dataset_path.write_text(
        "\n".join(str(path) for path in paths) + "\n",
        encoding="utf-8")
    print("calibration_images={}".format(len(paths)))
    print("dataset={}".format(dataset_path))


if __name__ == "__main__":
    main()
