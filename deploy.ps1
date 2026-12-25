# 仅上传必要源码并在 RK3566 编译。
param(
    [Parameter(Mandatory)][string]$SshTarget,
    [switch]$ModelZooRga
)
$ErrorActionPreference = 'Stop'
$remoteRoot = '/home/geekforge/GeekForge_Media'
$sourceFiles = @(
    'src/publisher_rtcp.h'
    'src/audio.cpp'
    'src/audio.h'
    'src/audio_debug.h'
    'src/feedback_guard.h'
    'src/feedback_guard.cpp'
    'src/main.cpp'
    'src/media_config.cpp'
    'src/media_config.h'
    'src/pipeline.cpp'
    'src/pipeline.h'
)

# 视觉源码按目录上传，不上传只读 reference。
$visionFiles = @(
    'src/yolov8/vision.cpp'
    'src/yolov8/vision_decode.cpp'
    'src/yolov8/vision_decode.h'
    'src/yolov8/vision.h'
    'src/yolov8/yolov8.h'
    'src/yolov8/yolov8_zero_copy.cc'
    'src/yolov8/postprocess.h'
    'src/yolov8/postprocess.cc'
    'src/yolov8/common.h'
    'src/yolov8/image_utils.h'
    'src/yolov8/image_utils.cpp'
    'src/yolov8/file_utils.h'
    'src/yolov8/file_utils.c'
)

# 外部命令失败时停止，避免编译不完整的源码。
function Assert-MediaStep([string]$StepName) {
    if ($LASTEXITCODE -ne 0) {
        throw "$StepName 失败，退出码 $LASTEXITCODE"
    }
}

# ==================== 上传与编译 ====================
Push-Location -LiteralPath $PSScriptRoot
try {
    ssh.exe $SshTarget "mkdir -p '$remoteRoot/src/yolov8' '$remoteRoot/models/yolov8'"
    Assert-MediaStep '创建目录'
    scp.exe CMakeLists.txt build.sh "${SshTarget}:$remoteRoot/"
    Assert-MediaStep '上传构建文件'
    scp.exe @sourceFiles "${SshTarget}:$remoteRoot/src/"
    Assert-MediaStep '上传源码'
    scp.exe @visionFiles "${SshTarget}:$remoteRoot/src/yolov8/"
    Assert-MediaStep '上传视觉源码'
    $rgaSource = 'bundled'
    if ($ModelZooRga) {
        # 切换 RGA 时保留板端模型和已翻译的标签。
        $rgaSource = 'model-zoo'
        scp.exe models/yolov8/rknn_api.h "${SshTarget}:$remoteRoot/models/yolov8/"
    } else {
        ssh.exe $SshTarget "mkdir -p '$remoteRoot/third_party/librga'"
        Assert-MediaStep '创建 RGA 目录'
        scp.exe -r third_party/librga/include third_party/librga/librga.so "${SshTarget}:$remoteRoot/third_party/librga/"
        Assert-MediaStep '上传工程内 RGA 头文件和动态库'
        # 只补齐缺少的模型和标签，避免覆盖板端已调好的模型及中文标签。
        $assets = @('models/yolov8/rknn_api.h')
        foreach ($asset in @('yolov8.rknn', 'coco_80_labels_list.txt')) {
            $exists = ssh.exe $SshTarget "if test -f '$remoteRoot/models/yolov8/$asset'; then echo present; fi"
            Assert-MediaStep '检查板端视觉资源'
            if ($exists -notcontains 'present') {
                $assets += "models/yolov8/$asset"
            }
        }
        scp.exe @assets "${SshTarget}:$remoteRoot/models/yolov8/"
    }
    Assert-MediaStep '上传视觉资源'
    # 按模型分目录部署，已有自定义标签不覆盖。
    foreach ($name in 'retinaface', 'yolov8_pose', 'yolov8_seg') {
        $destination = "$remoteRoot/models/$name"
        ssh.exe $SshTarget "mkdir -p '$destination'"
        Assert-MediaStep '创建模型目录'
        $resources = Get-ChildItem -LiteralPath "models/$name" -File |
            Where-Object { $_.Extension -in '.rknn', '.txt' }
        foreach ($resource in $resources) {
            $filename = $resource.Name
            if ($filename -notmatch '^[a-zA-Z0-9_.-]+$') { throw '模型文件名无效' }
            $exists = ssh.exe $SshTarget "if test -f '$destination/$filename'; then echo present; fi"
            Assert-MediaStep '检查板端模型'
            if ($exists -notcontains 'present') {
                scp.exe $resource.FullName "${SshTarget}:$destination/"
                Assert-MediaStep '上传模型'
            }
        }
    }
    ssh.exe $SshTarget "cd '$remoteRoot' && sed -i 's/\r$//' build.sh && bash build.sh $rgaSource"
    Assert-MediaStep '本机编译'
} finally {
    Pop-Location
}
