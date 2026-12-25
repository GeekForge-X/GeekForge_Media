# GeekForge Media

在 RK3566 上用 GStreamer 和 Rockchip MPP 采集、编码并发布 RTSP 音视频。可选视觉模块使用 RGA 和 RKNN，向 GeekForge_Web 提供检测结果。

## 环境与目录

当前提供源码，需要在匹配板卡驱动的 ARM64 Linux 上编译一次。`src/` 包含主程序和视觉模块，`third_party/librga/` 提供默认 RGA 库和头文件，`models/` 包含 RKNN 接口、四个模型与标签。

在 Debian 或 Ubuntu 上安装基础编译工具和 GStreamer 开发包。

```bash
sudo apt-get update
sudo apt-get install -y git build-essential cmake pkg-config binutils libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev gstreamer1.0-tools gstreamer1.0-plugins-base gstreamer1.0-plugins-good gstreamer1.0-plugins-bad gstreamer1.0-alsa gstreamer1.0-rtsp
```

需要 CMake ≥3.16、C++17 和板端 MPP 插件。视觉功能另需匹配 NPU 驱动的 RKNN Runtime，确保 CMake 能查找到 `rknnrt` 或 `rknn_api`，运行时动态加载器也能找到对应库。

## 构建与验收

首次安装按以下步骤检查插件并下载源码。已有仓库时跳过克隆，进入仓库根目录再运行构建命令。

```bash
for plugin in mppjpegdec mpph264enc v4l2src h264parse rtspclientsink appsink alsasrc opusenc; do
  gst-inspect-1.0 "$plugin" >/dev/null || echo "缺少 $plugin"
done
cd "$HOME"
git clone https://github.com/GeekForge-X/GeekForge_Media.git
cd GeekForge_Media
bash build.sh bundled
test -x build/geekforge_media
```

仅需普通音视频时可跳过以下视觉检查。需要推理时继续执行。

```bash
test -x build/geekforge_media
cmake --build build --target geekforge_vision
test -f build/libgeekforge_vision.so
ldd build/libgeekforge_vision.so
```

缺少 RKNN 时，CMake 可能只构建普通音视频。完整视觉部署需确认上述目标存在、`ldd` 无 `not found`、RGA 解析到配套版本。运行时将视觉模块和主程序放在同一目录。

## 启动媒体服务

先检查 `pgrep -x MediaServer`。若已有 ZLMediaKit 实例，请直接复用。以下示例假设程序与配置均放在 `$HOME/ZLMediaKit`。请在该目录运行，使用与 Web 匹配的 RTSP、HTTP API 与 WebRTC 配置。

```bash
cd "$HOME/ZLMediaKit"
./MediaServer
```

默认 RTSP 端口 554 可能需要低端口绑定权限。优先使用已配置权限的服务。随 Web 使用时启动 Web 后端，在页面上开启音视频即可，跳过手动推流。

## 独立推流

确认 ZLMediaKit 允许本地 RTSP 发布后，另开终端。用实际设备替换示例参数。摄像头须支持对应分辨率的 MJPEG 30 fps，音频采集需支持 48 kHz 双声道。

```bash
cd "$HOME/GeekForge_Media"
./build/geekforge_media --camera-device /dev/video0 --audio-device hw:0,0 --resolution 720p --rtsp-url rtsp://127.0.0.1:554/live/camera01
```

用 RTSP 客户端检查该流，用 Ctrl+C 停止。视觉默认关闭。启用 YOLOv8 时在上面的命令末尾追加以下参数。

```text
--enable-vision true --vision-model yolov8 --model-path models/yolov8/yolov8.rknn --labels-path models/yolov8/coco_80_labels_list.txt
```

RetinaFace、姿态和分割模型使用 `src/media_config.h` 中的固定模型根目录，部署到其他账户时需先核对。Web 联调时由 `backend/config/media.ini` 指定程序和设备，先停止手动推流，避免两个进程争用摄像头。

## 停止与更新

先在 Web 停止采集，或在手动推流终端按 Ctrl+C。仅在没有其他客户端时停止手动启动的 MediaServer。更新后重新构建，让主程序和视觉模块保持同一版本。

```bash
cd "$HOME/GeekForge_Media"
git pull --ff-only
bash build.sh bundled
```

需要视觉时再次执行视觉目标和动态库检查。若没有画面，先核对摄像头访问权限、MPP 插件与 RTSP 地址。
