# RK3588 Multimodal Perception

面向挖掘机施工场景的 RK3588 边缘侧音视频实时感知系统。项目覆盖视频采集与显示、NPU 目标检测、音频分类、音视频风险融合以及 RTSP 远程预览。

## 主要链路

```text
Video: V4L2 -> DMA-BUF -> RGA -> Wayland/DRM
                              -> RKNN/NPU -> detection overlay
                              -> MPP H.264 -> RTSP

Audio: ALSA -> PCM -> float waveform -> ring buffer
             -> log-Mel -> ONNX Runtime/CPU -> event classification
```

应用采用单进程多线程架构。采集、渲染、推理与音频线程通过有界任务队列、缓冲区池、互斥锁和条件变量协作，大块图像数据保留在可复用缓冲区中，线程间仅传递缓冲区编号与帧号。

## 已验证指标

- YOLOv8 挖掘机检测验证集：Precision 97.61%，Recall 91.58%，mAP@0.5 96.78%，mAP@0.5:0.95 81.76%。
- 三类音频分类独立测试集：219 个 1 秒样本，Accuracy 85.39%，Macro-F1 85.11%。
- RK3588 千兆以太网吞吐测试：iperf3 接收吞吐约 927 Mbit/s。

模型指标来自训练/测试数据集，不能等同于未经标注的现场识别率。

## 环境依赖

- RK3588 Linux BSP / Buildroot SDK
- AArch64 Buildroot 交叉编译工具链
- Rockchip RGA、MPP、RKNN Runtime
- Wayland/Weston、DRM/GBM、ALSA
- ONNX Runtime AArch64
- ZLMediaKit（启用 RTSP 时）

SDK、工具链、模型、数据集和预编译动态库不包含在本仓库中，需要按本地环境单独提供。

## 交叉编译

```bash
export RK3588_SDK_ROOT=/path/to/rk3588_linux_sdk
export RK3588_TOOLCHAIN_ROOT=/path/to/aarch64-buildroot-toolchain

cmake -S . -B build \
  -DCMAKE_TOOLCHAIN_FILE=arm64_toolchain.cmake \
  -DRK3588_ZLM_ROOT=/path/to/RK-MediaProject-master
cmake --build build -j4
```

如果需要在编译后自动复制到板端可见的 NFS 目录，可额外传入：

```bash
-DRK3588_NFS_DEPLOY_DIR=/path/to/nfs/test_camera
```

## 模型配置

模型文件不纳入仓库。视频检测模型可通过参数或环境变量指定：

```bash
export RK3588_EXCAVATOR_MODEL=/path/to/best.rknn
```

音频模型通过 `--audio-model /path/to/model.onnx` 指定。

## 代码结构

- `src/`：采集、显示、推理、音频、风险融合与 RTSP 实现。
- `include/`：模块接口与数据结构。
- `RTSP_GLIBC_TROUBLESHOOTING.md`：交叉编译时 GLIBC 版本问题记录。

## 说明

本仓库仅公开工程源码和接口说明，不包含训练数据、模型权重、RK3588 SDK、第三方预编译库和板端部署产物。
