#!/usr/bin/env bash
# 只切换视觉模块依赖，保留系统库和普通音视频环境。
set -euo pipefail
cd "$(dirname "$0")"
rga_root=""
case "${1:-bundled}" in
    bundled)
        rga_root="$PWD/third_party/librga"
        rga_library="$rga_root/librga.so"
        echo "Bundled RGA: $rga_library"
        strings "$rga_library" | grep -i 'rga_api version' || true
        ;;
    model-zoo)
        rga_root="${MODEL_ZOO_RGA_ROOT:-$HOME/workspace/AI/rknn_model_zoo/3rdparty/librga}"
        rga_library="$rga_root/Linux/aarch64/librga.so"
        echo "Model Zoo RGA: $rga_library"
        # 有的安装包只提供 librga.so，但 ELF 需要带版本号的文件名。
        soname=$(LC_ALL=C readelf -d "$rga_library" | awk -F '[][]' '/SONAME/ {print $2}')
        if [[ "$soname" =~ ^librga\.so(\.[0-9]+)+$ ]]; then
            mkdir -p build/vision-rga
            ln -sfn "$(realpath "$rga_library")" "build/vision-rga/$soname"
        fi
        strings "$rga_library" | grep -i 'rga_api version' || true
        ;;
    system) ;;
    *) echo "Usage: bash build.sh [bundled|model-zoo|system]" >&2; exit 2 ;;
esac

cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DVISION_RGA_ROOT:PATH="$rga_root"
cmake --build build --parallel 2
if [[ -n "$rga_root" && -f build/libgeekforge_vision.so ]]; then
    # 检查 SONAME 解析，避免编译用新头文件、运行却意外解析到系统库。
    dependencies=$(ldd build/libgeekforge_vision.so)
    echo "$dependencies" | grep -E 'librga|librknn|not found' || true
    resolved=$(awk '/librga[.]so/ {if ($2 == "=>") print $3; else print $1; exit}' <<< "$dependencies")
    if [[ ! "$resolved" -ef "$rga_library" ]]; then
        echo "RGA library mismatch: $resolved (expected $rga_library)" >&2
        exit 1
    fi
fi
