# 普通媒体独立构建，按需加载同目录的视觉模块。
cmake_minimum_required(VERSION 3.16)
project(geekforge_media LANGUAGES CXX C)

find_package(PkgConfig REQUIRED)
pkg_check_modules(GST REQUIRED IMPORTED_TARGET
    gstreamer-1.0
    gstreamer-base-1.0
    gstreamer-fft-1.0
    gstreamer-app-1.0
    gstreamer-video-1.0
    gstreamer-allocators-1.0
)
find_package(Threads REQUIRED)

add_executable(geekforge_media
    src/audio.cpp src/feedback_guard.cpp
    src/main.cpp src/media_config.cpp src/pipeline.cpp)
target_compile_features(geekforge_media PRIVATE cxx_std_17)
target_compile_options(geekforge_media PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(geekforge_media PRIVATE PkgConfig::GST Threads::Threads ${CMAKE_DL_LIBS})

find_library(RKNN_LIBRARY NAMES rknnrt rknn_api)
# 只为视觉模块选择 RGA，不能把 Model Zoo 的目录加入系统搜索路径。
set(VISION_RGA_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/librga" CACHE PATH "视觉模块的 RGA 目录")
if(VISION_RGA_ROOT)
    set(RGA_INCLUDE_DIR "${VISION_RGA_ROOT}/include")
    set(RGA_LIBRARY "${VISION_RGA_ROOT}/librga.so")
    if(NOT EXISTS "${RGA_LIBRARY}")
        set(RGA_LIBRARY "${VISION_RGA_ROOT}/Linux/aarch64/librga.so")
    endif()
    get_filename_component(RGA_LIBRARY_DIR "${RGA_LIBRARY}" DIRECTORY)
    foreach(required_file IN ITEMS "${RGA_LIBRARY}" "${RGA_INCLUDE_DIR}/im2d.h" "${RGA_INCLUDE_DIR}/rga.h")
        if(NOT EXISTS "${required_file}")
            message(FATAL_ERROR "Missing vision RGA file: ${required_file}")
        endif()
    endforeach()
else()
    find_library(RGA_LIBRARY NAMES rga)
    find_path(RGA_INCLUDE_DIR NAMES im2d.h PATH_SUFFIXES rga)
endif()
message(STATUS "Vision RGA include: ${RGA_INCLUDE_DIR}")
message(STATUS "Vision RGA library: ${RGA_LIBRARY}")
if(RKNN_LIBRARY AND RGA_LIBRARY AND RGA_INCLUDE_DIR)
    add_library(geekforge_vision MODULE
        src/yolov8/vision.cpp
        src/yolov8/vision_decode.cpp
        src/yolov8/yolov8_zero_copy.cc
        src/yolov8/postprocess.cc
        src/yolov8/image_utils.cpp
        src/yolov8/file_utils.c
    )
    target_compile_features(geekforge_vision PRIVATE cxx_std_17)
    target_compile_definitions(geekforge_vision PRIVATE ZERO_COPY DISABLE_LIBJPEG)
    target_include_directories(geekforge_vision BEFORE PRIVATE models/yolov8 ${RGA_INCLUDE_DIR})
    if(VISION_RGA_ROOT)
        target_compile_definitions(geekforge_vision PRIVATE USE_MODEL_ZOO_RGA)
        set_target_properties(geekforge_vision PROPERTIES
            BUILD_RPATH "${RGA_LIBRARY_DIR};${CMAKE_BINARY_DIR}/vision-rga")
    endif()
    target_link_libraries(geekforge_vision PRIVATE PkgConfig::GST ${RKNN_LIBRARY} ${RGA_LIBRARY})
else()
    message(WARNING "RKNN/RGA 缺失，仅编译普通音视频")
endif()
