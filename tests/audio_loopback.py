"""仅在回环地址发布已知非零 Opus，ALSA null 不访问物理扬声器。"""
import ctypes as c
import math
import os
import socket
import subprocess
import tempfile
import threading
import time
from pathlib import Path

# ==================== 本地合成音源 ====================
pointer = c.c_void_p
port = 18786
binary = Path("build/audio_branch")


def bind(library, name, result, *arguments):
    """绑定系统已有的 GStreamer 测试接口，不要求安装 Python GI。"""
    function = getattr(c.CDLL(library + ".so.0"), name)
    function.restype = result
    function.argtypes = arguments
    return function


def rtsp(name, result, *arguments):
    """绑定本地 RTSP 服务函数。"""
    return bind("libgstrtspserver-1.0", "gst_rtsp_" + name, result, *arguments)


def start_source():
    """启动 440 Hz、幅度 0.25 的单声道正弦波，理论 RMS 约 -15 dBFS。"""
    bind("libgstreamer-1.0", "gst_init", None, pointer, pointer)(None, None)
    server = rtsp("server_new", pointer)()
    rtsp("server_set_address", None, pointer, c.c_char_p)(server, b"127.0.0.1")
    rtsp("server_set_service", None, pointer, c.c_char_p)(server, str(port).encode())
    mount = rtsp("server_get_mount_points", pointer, pointer)(server)
    factory = rtsp("media_factory_new", pointer)()
    launch = (b"( audiotestsrc wave=sine freq=440 volume=0.25 is-live=true ! audioconvert ! "
              b"audio/x-raw,rate=48000,channels=1 ! opusenc bitrate=32000 ! rtpopuspay name=pay0 pt=96 )")
    rtsp("media_factory_set_launch", None, pointer, c.c_char_p)(factory, launch)
    rtsp("mount_points_add_factory", None, pointer, c.c_char_p, pointer)(mount, b"/test", factory)
    if not rtsp("server_attach", c.c_uint, pointer, pointer)(server, None):
        raise RuntimeError("无法监听回环端口")
    loop = bind("libglib-2.0", "g_main_loop_new", pointer, pointer, c.c_int)(None, 0)
    run = bind("libglib-2.0", "g_main_loop_run", None, pointer)
    threading.Thread(target=run, args=(loop,), daemon=True).start()


# ==================== 音量与渲染验证 ====================
def fields(line):
    """提取诊断键值。"""
    return dict(token.split("=", 1) for token in line.split() if "=" in token)


def verify(lines, volume, sync):
    """验证每级有非零 PCM、实测增益及 ALSA 渲染计数。"""
    header = fields(lines[0])
    stages = {line.split()[1]: fields(line) for line in lines[1:]}
    assert len(stages) == 5, lines
    assert float(header["volume"]) == volume / 100 and header["mute"] == "0"
    assert int(header["sync"]) == sync
    for stage in stages.values():
        assert int(stage["nonzero"]) > 0 and stage["rate"] == "48000", stage
    before = float(stages["before_volume"]["rms_db"])
    final = float(stages["before_alsa"]["rms_db"])
    print(volume, before, final, header["rendered"], header["dropped"], header["shared_clock"], flush=True)
    assert abs(before + 15) < 3
    assert abs(final - before - 20 * math.log10(volume / 100)) < 1
    if header["rendered"] != "NA":
        assert int(header["rendered"]) > 0


def exercise(video, sync):
    """同一个进程连续三轮播放，视频模式延迟三秒再请求第一轮。"""
    command = [str(binary)]
    if video:
        command.append("video")
    print("video", video, "sync", sync, flush=True)
    parent, child = socket.socketpair(type=socket.SOCK_SEQPACKET)
    parent.settimeout(12)
    env = dict(os.environ, GF_SPEAKER_DEVICE="null", GF_AUDIO_FD=str(child.fileno()),
               GF_AUDIO_DEBUG="1", GF_AUDIO_SYNC=str(sync), GF_AUDIO_SETTINGS="20 1 1 1 1 0")
    with tempfile.TemporaryFile() as log:
        process = subprocess.Popen(command, env=env, pass_fds=[child.fileno()], stderr=log)
        child.close()
        try:
            assert parent.recv(128).startswith(b"idle 1 1 1")
            if video:
                time.sleep(3)
            for volume in (20, 50, 100):
                if volume != 20:
                    parent.send(f"set {volume} 1 1 1 1 0".encode())
                parent.send(f"play rtsp://127.0.0.1:{port}/test".encode())
                assert parent.recv(128).startswith(b"starting")
                assert parent.recv(128).startswith(b"playing")
                time.sleep(2.2)
                parent.send(b"stop")
                assert parent.recv(128).startswith(b"idle")
                offset = max(0, os.fstat(log.fileno()).st_size - 2000000)
                records = os.pread(log.fileno(), 2000000, offset).decode(errors="replace").splitlines()
                lines = [line for line in records if line.startswith(("AUDIO volume=", "PCM "))]
                verify(lines[-6:], volume, sync)
        finally:
            parent.close()
            try:
                process.wait(5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
            log.seek(0)
            print(log.read().decode(), flush=True)
            assert process.returncode == 0


if __name__ == "__main__":
    start_source()
    for sync_enabled in (1, 0):
        for video_enabled in (False, True):
            exercise(video_enabled, sync_enabled)
