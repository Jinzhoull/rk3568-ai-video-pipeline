# RK3568 AI Video Project Environment

## Host Environment

OS: Ubuntu 20.04

Virtual Machine: VMware

Workspace:

\~/RK3568/workspace

## Target Board

Board: Topeet RK3568

SoC: Rockchip RK3568

CPU: 4 x Cortex-A55

Architecture: aarch64

RAM: 4GB (实际约3.8GiB)

System: Buildroot 2021.11

Kernel: Linux 5.10

## Network

Ubuntu: 192.168.50.10

RK3568: 192.168.50.20

SSH:

ssh rk3568

User: root

## SDK

Path:

\~/RK3568/SDK/rk3568_linux_5.10

Toolchain:

aarch64-none-linux-gnu-gcc

Version:

10.3.1

CMake:

3.22.1

## Build Rule

RK3568工程必须使用交叉编译。

正确：

cmake .. -DCMAKE_TOOLCHAIN_FILE=../../common/toolchain.cmake

禁止：

cmake ..

原因： RK3568依赖ARM64架构库。

## Deployment

Copy:

scp ai_stream_demo rk3568:/root/apps/ai_stream_demo/

Run:

ssh rk3568

cd /root/apps/ai_stream_demo

./ai_stream_demo

## Available Libraries

MPP: librockchip_mpp.so

Status: H264硬解码验证成功。

RGA: librga.so

Status: NV12转换验证成功。

RKNN: librknnrt.so

Status: 模型加载和NPU运行验证成功。

## Current Project Status

Environment Baseline Completed:

-   RK3568环境配置
-   SSH连接
-   交叉编译环境
-   MPP验证
-   RGA验证
-   RKNN Runtime验证
-   YOLOv5n模型转换
-   ai_stream_demo创建

Current Stage:

阶段5 最终展示与性能基线整理。

MVP Completed:

-   单路完整AI视频链路
-   模块化封装
-   多路并发与异常隔离
-   Frame生命周期管理
-   BoundedQueue与Backpressure
-   MPP DMA32到RGA Reduced-Copy
-   单路、双路文件输出与真实RTMP验证
-   README、架构说明和性能基线报告

Remaining Validation:

-   真实RTSP源验证
-   阶段延迟P50/P95/P99埋点
-   小时级长期稳定性测试
-   温升、功耗和断流重连测试
