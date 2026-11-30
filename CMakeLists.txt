# include_directories 指定编译头文件目录；link_directories 指定目标架构库目录。
# add_executable 收集自有 .cpp；target_link_libraries 链接 FFmpeg、RGA、MPP、RKNN 与 pthread。
# 构建入口：定义 RK3568 交叉编译目标及外部硬件库链接。
cmake_minimum_required(VERSION 3.10)

project(ai_stream_demo)


set(CMAKE_CXX_STANDARD 11)


include_directories(

    ${PROJECT_SOURCE_DIR}/include


    /home/jzl/RK3568/sysroot/usr/include


    ${PROJECT_SOURCE_DIR}/../common/rga/im2d_api


    ${PROJECT_SOURCE_DIR}/../common/rga


    ${PROJECT_SOURCE_DIR}/../common/include


    ${PROJECT_SOURCE_DIR}/../common/mpp/inc


    /home/jzl/RK3568/SDK/rk3568_linux_5.10/external/rknpu2/runtime/RK356X/Linux/librknn_api/include

)


link_directories(

    ${PROJECT_SOURCE_DIR}/../common/mpp


    ${PROJECT_SOURCE_DIR}/../common/rga


    /home/jzl/RK3568/SDK/rk3568_linux_5.10/external/rknpu2/runtime/RK356X/Linux/librknn_api/aarch64


    /home/jzl/RK3568/sysroot/usr/lib

)


add_executable(

    ai_stream_demo

    src/main.cpp

    src/common.cpp

    src/config_loader.cpp

    src/mosaic_compositor.cpp

    src/video_source.cpp

    src/camera_video_source.cpp

    src/video_decoder.cpp

    src/rga_processor.cpp

    src/rknn_detector.cpp

    src/video_overlay.cpp

    src/stream_encoder.cpp

    src/rtmp_sink.cpp

    src/stream_pipeline.cpp

    src/pipeline_manager.cpp

)


set_target_properties(

    ai_stream_demo

    PROPERTIES

    LINK_FLAGS "-Wl,--allow-shlib-undefined"

    SKIP_BUILD_RPATH TRUE

)


target_link_libraries(

    ai_stream_demo

    avformat

    avcodec

    avutil

    rga

    rockchip_mpp

    rknnrt

    pthread

)
