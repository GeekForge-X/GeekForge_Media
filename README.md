# GeekForge_Media

在 RK3566 上用 GStreamer 和 Rockchip MPP 采集、编码并发布 RTSP 音视频。可选视觉模块使用 RGA 和 RKNN，向 GeekForge_Web 提供检测结果。

## 环境与目录

使用匹配板卡驱动的 ARM64 Linux。`src/` 包含主程序和视觉模块，`third_party/librga/` 提供默认 RGA 库和头文件，`models/` 包含 RKNN 接口、四个模型与标签。

在 Debian 或 Ubuntu 上安装基础编译工具和 GStreamer 开发包。

```bash
sudo apt-get update
sudo apt-get install build-essential cmake pkg-config binutils libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev gstreamer1.0-tools gstreamer1.0-plugins-base gstreamer1.0-plugins-good gstreamer1.0-plugins-bad gstreamer1.0-alsa gstreamer1.0-rtsp
```

需要 CMake ≥3.16、C++17 和板端 MPP 插件。视觉功能另需匹配 NPU 驱动的 RKNN Runtime，确保 CMake 能查找到 `rknnrt` 或 `rknn_api`，运行时动态加载器也能找到对应库。

## 构建与验收

在板端仓库根目录执行。建议将仓库放在 `geekforge` 用户的主目录下并保留 `GeekForge_Media` 目录名。

```bash
for plugin in mppjpegdec mpph264enc v4l2src h264parse rtspclientsink appsink alsasrc opusenc; do
  gst-inspect-1.0 "$plugin" >/dev/null || echo "缺少 $plugin"
done
bash build.sh bundled
test -x build/geekforge_media
cmake --build build --target geekforge_vision
test -f build/libgeekforge_vision.so
ldd build/libgeekforge_vision.so
```

缺少 RKNN 时，CMake 可能只构建普通音视频。完整视觉部署需确认上述目标存在、`ldd` 无 `not found`、RGA 解析到配套版本。运行时将视觉模块和主程序放在同一目录。

## 独立推流

先启动允许本地 RTSP 发布的服务，例如 ZLMediaKit。用实际设备替换示例参数。摄像头须支持对应分辨率的 MJPEG 30 fps，音频采集需支持 48 kHz 双声道。

```bash
./build/geekforge_media --camera-device /dev/video0 --audio-device hw:0,0 --resolution 720p --rtsp-url rtsp://127.0.0.1:554/live/camera01
```

用 RTSP 客户端检查该流，用 Ctrl+C 停止。视觉默认关闭。启用 YOLOv8 时在上面的命令末尾追加以下参数。

```text
--enable-vision true --vision-model yolov8 --model-path models/yolov8/yolov8.rknn --labels-path models/yolov8/coco_80_labels_list.txt
```

RetinaFace、姿态和分割模型使用 `src/media_config.h` 中的固定模型根目录，部署到其他账户时需先核对。Web 联调时由 `backend/config/media.ini` 指定程序和设备，先停止手动推流，避免两个进程争用摄像头。

## 仓库地址

预定地址（尚未创建） [GeekForge-X/GeekForge_Media](https://github.com/GeekForge-X/GeekForge_Media)
