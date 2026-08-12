cmake_minimum_required(VERSION 3.10)
project(rk3588_camera_zero_1.0 C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# The board runtime glibc is older than the host headers used on the build VM.
# Force pre-C23 libc entry points so strtol/sscanf do not redirect to
# __isoc23_* symbols that require GLIBC_2.38 at runtime.
add_compile_options(
    -D__GLIBC_USE_C2X_STRTOL=0
    -D__GLIBC_USE_ISOC2X=0
)

set(RK3588_SDK_ROOT "$ENV{RK3588_SDK_ROOT}" CACHE PATH
    "Path to the RK3588 Linux SDK")
set(RK3588_SYSROOT "${CMAKE_SYSROOT}" CACHE PATH
    "Target sysroot; normally provided by the toolchain file")
set(RK3588_ZLM_ROOT "${PROJECT_SOURCE_DIR}/../RK-MediaProject-master" CACHE PATH
    "Path to the RK-MediaProject/ZLMediaKit integration")
set(RK3588_NFS_DEPLOY_DIR "" CACHE PATH
    "Optional board-visible NFS deployment directory")

if(NOT RK3588_SDK_ROOT)
    message(FATAL_ERROR
        "RK3588_SDK_ROOT is not set. Pass -DRK3588_SDK_ROOT=/path/to/rk3588_linux_sdk "
        "or export RK3588_SDK_ROOT before configuring.")
endif()

set(SYSROOT "${RK3588_SYSROOT}")
set(SDK_ROOT "${RK3588_SDK_ROOT}")
set(BUILDROOT_OUTPUT_DIR "${SDK_ROOT}/buildroot/output/rockchip_atk_dlrk3588")
set(TARGET_ROOT "${BUILDROOT_OUTPUT_DIR}/target")
set(WESTON_BUILD_DIR "${BUILDROOT_OUTPUT_DIR}/build/weston-12.0.1")
set(RKNN_RUNTIME_ROOT "${SDK_ROOT}/external/rknpu2/runtime/RK3588/Linux/librknn_api")
set(RKNN_BUILDROOT_RUNTIME_ROOT
    "${BUILDROOT_OUTPUT_DIR}/build/rknpu2-1.0.0/runtime/RK3588/Linux/librknn_api")
set(LOCAL_ONNXRUNTIME_ROOT "${PROJECT_SOURCE_DIR}/third_party/onnxruntime-aarch64")
set(ZLM_REF_ROOT "${RK3588_ZLM_ROOT}")

include_directories(
    ${PROJECT_SOURCE_DIR}/include
    ${SYSROOT}/usr/include
    ${SYSROOT}/usr/include/libdrm
    ${SYSROOT}/usr/include/rockchip
    ${SYSROOT}/usr/include/rga
    ${WESTON_BUILD_DIR}/build/protocol
)

link_directories(
    ${TARGET_ROOT}/usr/lib
    ${SYSROOT}/usr/lib
)

find_library(RGA_LIB rga PATHS ${TARGET_ROOT}/usr/lib ${SYSROOT}/usr/lib NO_DEFAULT_PATH)
find_library(DRM_LIB drm PATHS ${TARGET_ROOT}/usr/lib ${SYSROOT}/usr/lib NO_DEFAULT_PATH)
find_library(WAYLAND_CLIENT_LIB wayland-client PATHS ${TARGET_ROOT}/usr/lib ${SYSROOT}/usr/lib NO_DEFAULT_PATH)
find_library(GBM_LIB gbm PATHS ${TARGET_ROOT}/usr/lib ${SYSROOT}/usr/lib NO_DEFAULT_PATH)
find_library(MALI_HOOK_LIB mali-hook PATHS ${TARGET_ROOT}/usr/lib ${SYSROOT}/usr/lib NO_DEFAULT_PATH)
find_library(MALI_LIB mali PATHS ${TARGET_ROOT}/usr/lib ${SYSROOT}/usr/lib NO_DEFAULT_PATH)
find_library(ROCKCHIP_MPP_LIB rockchip_mpp PATHS ${TARGET_ROOT}/usr/lib ${SYSROOT}/usr/lib NO_DEFAULT_PATH)
if(EXISTS "${ZLM_REF_ROOT}/lib/libmk_api.so")
    set(ZLM_MK_API_LIB "${ZLM_REF_ROOT}/lib/libmk_api.so")
else()
    find_library(ZLM_MK_API_LIB mk_api PATHS ${ZLM_REF_ROOT}/lib NO_DEFAULT_PATH)
endif()
if(EXISTS "${ZLM_REF_ROOT}/lib/libZLToolKit.so")
    set(ZLM_TOOLKIT_LIB "${ZLM_REF_ROOT}/lib/libZLToolKit.so")
else()
    find_library(ZLM_TOOLKIT_LIB ZLToolKit PATHS ${ZLM_REF_ROOT}/lib NO_DEFAULT_PATH)
endif()
find_path(ALSA_INCLUDE_DIR asoundlib.h
    PATHS
    ${TARGET_ROOT}/usr/include
    ${SYSROOT}/usr/include
    ${SYSROOT}/usr/include/alsa
    NO_DEFAULT_PATH
)
find_library(ASOUND_LIB
    NAMES asound libasound
    PATHS
    ${TARGET_ROOT}/usr/lib
    ${SYSROOT}/usr/lib
    NO_DEFAULT_PATH
)
if(EXISTS "${RKNN_RUNTIME_ROOT}/include/rknn_api.h")
    set(RKNN_INCLUDE_DIR "${RKNN_RUNTIME_ROOT}/include")
elseif(EXISTS "${RKNN_BUILDROOT_RUNTIME_ROOT}/include/rknn_api.h")
    set(RKNN_INCLUDE_DIR "${RKNN_BUILDROOT_RUNTIME_ROOT}/include")
elseif(EXISTS "${BUILDROOT_OUTPUT_DIR}/host/aarch64-buildroot-linux-gnu/sysroot/usr/include/rknn/rknn_api.h")
    set(RKNN_INCLUDE_DIR "${BUILDROOT_OUTPUT_DIR}/host/aarch64-buildroot-linux-gnu/sysroot/usr/include/rknn")
else()
    find_path(RKNN_INCLUDE_DIR rknn_api.h
        PATHS
        ${RKNN_RUNTIME_ROOT}/include
        ${RKNN_BUILDROOT_RUNTIME_ROOT}/include
        ${SDK_ROOT}/external/rknpu2/runtime/RK3588/Linux/librknn_api/include
        ${BUILDROOT_OUTPUT_DIR}/host/aarch64-buildroot-linux-gnu/sysroot/usr/include/rknn
        ${TARGET_ROOT}/usr/include
        ${SYSROOT}/usr/include
        NO_DEFAULT_PATH
    )
endif()

if(EXISTS "${RKNN_RUNTIME_ROOT}/aarch64/librknnrt.so")
    set(RKNNRT_LIB "${RKNN_RUNTIME_ROOT}/aarch64/librknnrt.so")
elseif(EXISTS "${RKNN_BUILDROOT_RUNTIME_ROOT}/aarch64/librknnrt.so")
    set(RKNNRT_LIB "${RKNN_BUILDROOT_RUNTIME_ROOT}/aarch64/librknnrt.so")
else()
    find_library(RKNNRT_LIB rknnrt
        PATHS
        ${RKNN_RUNTIME_ROOT}/aarch64
        ${RKNN_BUILDROOT_RUNTIME_ROOT}/aarch64
        ${SDK_ROOT}/external/rknpu2/runtime/RK3588/Linux/librknn_api/aarch64
        ${TARGET_ROOT}/usr/lib
        ${SYSROOT}/usr/lib
        NO_DEFAULT_PATH
    )
endif()
if(EXISTS "${LOCAL_ONNXRUNTIME_ROOT}/include/onnxruntime_cxx_api.h")
    set(ONNXRUNTIME_INCLUDE_DIR "${LOCAL_ONNXRUNTIME_ROOT}/include")
else()
    find_path(ONNXRUNTIME_INCLUDE_DIR onnxruntime_cxx_api.h
        PATHS
        ${TARGET_ROOT}/usr/include
        ${SYSROOT}/usr/include
        NO_DEFAULT_PATH
    )
endif()

if(EXISTS "${LOCAL_ONNXRUNTIME_ROOT}/lib/libonnxruntime.so.1.26.0")
    set(ONNXRUNTIME_LIB "${LOCAL_ONNXRUNTIME_ROOT}/lib/libonnxruntime.so.1.26.0")
else()
    find_library(ONNXRUNTIME_LIB
        NAMES onnxruntime libonnxruntime.so libonnxruntime.so.1.26.0
        PATHS
        ${TARGET_ROOT}/usr/lib
        ${SYSROOT}/usr/lib
        NO_DEFAULT_PATH
    )
endif()

message(STATUS "RGA_LIB: ${RGA_LIB}")
message(STATUS "DRM_LIB: ${DRM_LIB}")
message(STATUS "WAYLAND_CLIENT_LIB: ${WAYLAND_CLIENT_LIB}")
message(STATUS "GBM_LIB: ${GBM_LIB}")
message(STATUS "MALI_HOOK_LIB: ${MALI_HOOK_LIB}")
message(STATUS "MALI_LIB: ${MALI_LIB}")
message(STATUS "ROCKCHIP_MPP_LIB: ${ROCKCHIP_MPP_LIB}")
message(STATUS "ZLM_MK_API_LIB: ${ZLM_MK_API_LIB}")
message(STATUS "ZLM_TOOLKIT_LIB: ${ZLM_TOOLKIT_LIB}")
message(STATUS "ALSA_INCLUDE_DIR: ${ALSA_INCLUDE_DIR}")
message(STATUS "ASOUND_LIB: ${ASOUND_LIB}")
message(STATUS "RKNN_INCLUDE_DIR: ${RKNN_INCLUDE_DIR}")
message(STATUS "RKNNRT_LIB: ${RKNNRT_LIB}")
message(STATUS "ONNXRUNTIME_INCLUDE_DIR: ${ONNXRUNTIME_INCLUDE_DIR}")
message(STATUS "ONNXRUNTIME_LIB: ${ONNXRUNTIME_LIB}")

if(RKNN_INCLUDE_DIR)
    include_directories(${RKNN_INCLUDE_DIR})
endif()

if(ALSA_INCLUDE_DIR)
    include_directories(${ALSA_INCLUDE_DIR})
endif()

if(ONNXRUNTIME_INCLUDE_DIR AND NOT ONNXRUNTIME_INCLUDE_DIR MATCHES "-NOTFOUND$")
    include_directories(${ONNXRUNTIME_INCLUDE_DIR})
endif()

if(EXISTS "${ZLM_REF_ROOT}/include")
    include_directories(
        ${ZLM_REF_ROOT}/include
        ${ZLM_REF_ROOT}/include/ZLM
    )
endif()

set(RTSP_PREVIEW_SOURCES "")
set(RTSP_PREVIEW_LIBS "")
if(ROCKCHIP_MPP_LIB AND ZLM_MK_API_LIB AND ZLM_TOOLKIT_LIB
   AND NOT ROCKCHIP_MPP_LIB MATCHES "-NOTFOUND$"
   AND NOT ZLM_MK_API_LIB MATCHES "-NOTFOUND$"
   AND NOT ZLM_TOOLKIT_LIB MATCHES "-NOTFOUND$")
    list(APPEND RTSP_PREVIEW_SOURCES
        ${ZLM_REF_ROOT}/src/rkrga.cpp
        ${ZLM_REF_ROOT}/src/rkmppenc.cpp
        ${ZLM_REF_ROOT}/src/zlm_publisher.cpp
    )
    list(APPEND RTSP_PREVIEW_LIBS
        ${ROCKCHIP_MPP_LIB}
        ${ZLM_MK_API_LIB}
        ${ZLM_TOOLKIT_LIB}
    )
endif()

find_package(Threads REQUIRED)

set(SOURCE_FILES
    src/main.cpp
    src/audio_mode_runner.cpp
    src/rtsp_preview_runner.cpp
    src/audio_live_runner.cpp
    src/audio_capture.cpp
    src/audio_feature_extractor.cpp
    src/audio_inferencer.cpp
    src/audio_wav_loader.cpp
    src/risk_fusion.cpp
    src/video_mode_runner.cpp
    src/video_excavator_inferencer.cpp
    src/app_config.cpp
    src/frame_analyzer.cpp
    src/camera_tuning.cpp
    src/camera_preview_app.cpp
    src/gbm_test_pattern_runner.cpp
    src/v4l2_capture.cpp
    src/rga_filter.cpp
    src/drm_display.cpp
    ${RTSP_PREVIEW_SOURCES}
    ${WESTON_BUILD_DIR}/build/protocol/fullscreen-shell-unstable-v1-protocol.c
    ${WESTON_BUILD_DIR}/build/protocol/xdg-shell-protocol.c
    ${WESTON_BUILD_DIR}/build/protocol/linux-dmabuf-unstable-v1-protocol.c
    ${WESTON_BUILD_DIR}/build/protocol/weston-direct-display-protocol.c
)

add_executable(${PROJECT_NAME} ${SOURCE_FILES})

add_executable(fb0_white_test
    src/fb0_white_test.cpp
)

if(RKNN_INCLUDE_DIR AND RKNNRT_LIB)
    target_compile_definitions(${PROJECT_NAME} PRIVATE RK3588_HAVE_RKNN=1)
endif()

if(ALSA_INCLUDE_DIR AND ASOUND_LIB)
    target_compile_definitions(${PROJECT_NAME} PRIVATE RK3588_HAVE_ALSA=1)
endif()

if(ONNXRUNTIME_INCLUDE_DIR AND ONNXRUNTIME_LIB
   AND NOT ONNXRUNTIME_INCLUDE_DIR MATCHES "-NOTFOUND$"
   AND NOT ONNXRUNTIME_LIB MATCHES "-NOTFOUND$")
    target_compile_definitions(${PROJECT_NAME} PRIVATE RK3588_HAVE_ONNXRUNTIME=1)
endif()

if(ROCKCHIP_MPP_LIB AND ZLM_MK_API_LIB AND ZLM_TOOLKIT_LIB
   AND NOT ROCKCHIP_MPP_LIB MATCHES "-NOTFOUND$"
   AND NOT ZLM_MK_API_LIB MATCHES "-NOTFOUND$"
   AND NOT ZLM_TOOLKIT_LIB MATCHES "-NOTFOUND$")
    target_compile_definitions(${PROJECT_NAME} PRIVATE RK3588_HAVE_RTSP_PREVIEW=1)
endif()

target_link_libraries(${PROJECT_NAME}
    PRIVATE
    Threads::Threads
    ${RGA_LIB}
    ${DRM_LIB}
    ${WAYLAND_CLIENT_LIB}
    ${GBM_LIB}
    ${MALI_HOOK_LIB}
    ${MALI_LIB}
    ${RTSP_PREVIEW_LIBS}
    ${RKNNRT_LIB}
    dl
)

if(ASOUND_LIB)
    target_link_libraries(${PROJECT_NAME} PRIVATE ${ASOUND_LIB})
endif()

if(ONNXRUNTIME_LIB AND NOT ONNXRUNTIME_LIB MATCHES "-NOTFOUND$")
    target_link_libraries(${PROJECT_NAME} PRIVATE ${ONNXRUNTIME_LIB})
endif()

target_compile_options(${PROJECT_NAME} PRIVATE -Wall -O3)
target_compile_options(fb0_white_test PRIVATE -Wall -O3)

set(NFS_DEPLOY_DIR "${RK3588_NFS_DEPLOY_DIR}")
if(NFS_DEPLOY_DIR)
    add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory ${NFS_DEPLOY_DIR}
        COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:${PROJECT_NAME}> ${NFS_DEPLOY_DIR}
    )
endif()

if(NFS_DEPLOY_DIR AND ZLM_MK_API_LIB AND NOT ZLM_MK_API_LIB MATCHES "-NOTFOUND$")
    add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${ZLM_MK_API_LIB} ${NFS_DEPLOY_DIR}
    )
endif()

if(NFS_DEPLOY_DIR AND ZLM_TOOLKIT_LIB AND NOT ZLM_TOOLKIT_LIB MATCHES "-NOTFOUND$")
    add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${ZLM_TOOLKIT_LIB} ${NFS_DEPLOY_DIR}
    )
endif()

if(NFS_DEPLOY_DIR AND ONNXRUNTIME_LIB AND NOT ONNXRUNTIME_LIB MATCHES "-NOTFOUND$")
    add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory ${NFS_DEPLOY_DIR}
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${ONNXRUNTIME_LIB} ${NFS_DEPLOY_DIR}
    )
    if(EXISTS "${LOCAL_ONNXRUNTIME_ROOT}/lib/libonnxruntime_providers_shared.so")
        add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${LOCAL_ONNXRUNTIME_ROOT}/lib/libonnxruntime_providers_shared.so
            ${NFS_DEPLOY_DIR}
        )
    endif()
    set_target_properties(${PROJECT_NAME} PROPERTIES
        BUILD_RPATH "\$ORIGIN"
    )
endif()

if(NFS_DEPLOY_DIR)
    add_custom_command(TARGET fb0_white_test POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory ${NFS_DEPLOY_DIR}
        COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:fb0_white_test> ${NFS_DEPLOY_DIR}
    )
endif()
