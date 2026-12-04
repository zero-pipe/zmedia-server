#!/usr/bin/env python3
"""Goal 4 异常/压测门禁：慢消费者、弱网断连、超大抖动（源重启）。

与 tests/flv_ws_soak.py 的纯 churn 不同，本脚本针对三类会撕开会话/GOP 边界的
异常场景，断言「服务不崩、无卡死、后续新连接仍能正常出流」：
  1. slow consumer：客户端拉到 FLV 头后停止读取数秒，让服务端 outbox/GOP 积压，
     然后恢复读取；测试期间另有正常消费者，验证慢消费者不饿死同 poller 上的会话。
  2. weak network：读取中途用 SO_LINGER=0 发 RST 强断，反复多次，暴露 close 竞态。
  3. jitter burst：反复 kill/重启推流 ffmpeg（秒级空白 + 时间戳大跳），
     验证新 GOP 到达后新连接仍能拉到流、服务端不崩。

无 ffmpeg / 无服务二进制时 SKIP。环境变量：
  ZMS_SOAK_SERVER, ZMS_FFMPEG, ZMS_SOAK_HTTP_PORT, ZMS_SOAK_RTMP_PORT,
  ZMS_EX_SLOW_SEC, ZMS_EX_ROUNDS
"""
import os
import socket
import struct
import subprocess
import sys
import threading
import time

def _free_port():
    """未显式指定端口时取空闲端口，避免本机其他服务占用固定端口导致误报。"""
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    try:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]
    finally:
        s.close()


HTTP_PORT = int(os.environ.get("ZMS_SOAK_HTTP_PORT") or 0) or _free_port()
RTMP_PORT = int(os.environ.get("ZMS_SOAK_RTMP_PORT") or 0) or _free_port()
SLOW_SEC = float(os.environ.get("ZMS_EX_SLOW_SEC", "3"))
ROUNDS = int(os.environ.get("ZMS_EX_ROUNDS", "8"))
APP = "live"
STREAM = "exception"

failures = []


def note_fail(msg):
    failures.append(msg)
    print(f"EX SOAK FAIL: {msg}")


def find_server_binary():
    env = os.environ.get("ZMS_SOAK_SERVER")
    if env and os.path.isfile(env):
        return env
    here = os.path.dirname(os.path.abspath(__file__))
    root = os.path.dirname(here)
    for rel in ("build-tests/examples/Release/demo_media_server.exe",
                "build/examples/Release/demo_media_server.exe",
                "build/examples/demo_media_server"):
        p = os.path.join(root, rel)
        if os.path.isfile(p):
            return p
    return None


def find_ffmpeg():
    for cand in (os.environ.get("ZMS_FFMPEG"), r"E:\13_zero\tools\ffmpeg\bin\ffmpeg.exe", "ffmpeg"):
        if not cand:
            continue
        if os.path.sep in cand or "/" in cand:
            if os.path.isfile(cand):
                return cand
            continue
        for path in os.environ.get("PATH", "").split(os.pathsep):
            p = os.path.join(path, cand)
            if os.path.isfile(p) or os.path.isfile(p + ".exe"):
                return p
    return None


def write_config(path):
    with open(path, "w", encoding="utf-8") as f:
        f.write(f"""[general]
log_file={os.path.join(os.path.dirname(path), 'ex_soak.log')}
log_level=warn
poller_threads=2
listen_host=127.0.0.1
externIP=127.0.0.1
[hook]
enable=0
[auth]
enable=0
[rtmp]
port={RTMP_PORT}
[rtsp]
port=18556
[http]
port={HTTP_PORT}
[protocol]
enable_rtmp=1
enable_rtsp=0
enable_srt=0
enable_hls=0
enable_audio=1
add_mute_audio=0
""")


def wait_port(host, port, proc, timeout=10.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if proc.poll() is not None:
            return False
        try:
            with socket.create_connection((host, port), timeout=0.5):
                return True
        except OSError:
            time.sleep(0.1)
    return False


def get_flv(prefix=b"", timeout=2.0, limit=64 * 1024):
    s = socket.create_connection(("127.0.0.1", HTTP_PORT), timeout=timeout)
    try:
        s.sendall((f"GET /{APP}/{STREAM}.live.flv HTTP/1.1\r\n"
                   f"Host: 127.0.0.1\r\n\r\n").encode())
        if prefix:
            s.sendall(prefix)
        data = b""
        end = time.time() + timeout
        while len(data) < limit and time.time() < end:
            s.settimeout(max(0.05, end - time.time()))
            try:
                b = s.recv(4096)
            except OSError:
                break
            if not b:
                break
            data += b
        return data
    finally:
        s.close()


def normal_reader(stop, got):
    """独立正常消费者：慢消费者停读期间也持续拉流，验证不被饿死。"""
    ok = False
    while not stop.is_set():
        try:
            if b"FLV" in get_flv(timeout=0.5, limit=8192):
                ok = True
                got.set()  # 首帧即标记，不能等线程退出（该线程持续到 stop）
        except OSError:
            pass
        time.sleep(0.1)
    if ok:
        got.set()


def start_pusher(ffmpeg):
    url = f"rtmp://127.0.0.1:{RTMP_PORT}/{APP}/{STREAM}"
    return subprocess.Popen(
        [ffmpeg, "-hide_banner", "-loglevel", "error", "-re",
         "-f", "lavfi", "-i", "testsrc=size=320x180:rate=25",
         "-f", "lavfi", "-i", "sine=frequency=1000:sample_rate=44100",
         "-c:v", "libx264", "-preset", "ultrafast", "-tune", "zerolatency", "-g", "25",
         "-pix_fmt", "yuv420p", "-c:a", "aac", "-b:a", "64k", "-ar", "44100", "-ac", "2",
         "-f", "flv", url], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def stop_pusher(proc):
    if proc is None:
        return
    try:
        proc.terminate()
        proc.wait(timeout=5)
    except (subprocess.TimeoutExpired, OSError):
        try:
            proc.kill()
        except OSError:
            pass


def main():
    server, ffmpeg = find_server_binary(), find_ffmpeg()
    if not server or not ffmpeg:
        print("EX SOAK SKIP: 未找到 demo_media_server 或 ffmpeg")
        return 0
    here = os.path.dirname(os.path.abspath(__file__))
    workdir = os.path.join(here, "_soak_tmp")
    os.makedirs(workdir, exist_ok=True)
    cfg = os.path.join(workdir, "ex_soak.ini")
    write_config(cfg)
    print(f"EX SOAK: server={server} ffmpeg={ffmpeg} rounds={ROUNDS} slow={SLOW_SEC}s")
    srv = subprocess.Popen([server, "--config", cfg], cwd=workdir,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    pusher = None
    stop = threading.Event()
    got = threading.Event()
    reader = None
    try:
        if not wait_port("127.0.0.1", HTTP_PORT, srv):
            note_fail("HTTP 端口未就绪")
            return 1
        pusher = start_pusher(ffmpeg)
        time.sleep(2.0)
        reader = threading.Thread(target=normal_reader, args=(stop, got), daemon=True)
        reader.start()

        # 阶段 1：慢消费者——连上后停读 SLOW_SEC 秒，再恢复读。
        s = socket.create_connection(("127.0.0.1", HTTP_PORT), timeout=2.0)
        s.sendall((f"GET /{APP}/{STREAM}.live.flv HTTP/1.1\r\n"
                   f"Host: 127.0.0.1\r\n\r\n").encode())
        time.sleep(SLOW_SEC)
        s.settimeout(2.0)
        resumed = b""
        try:
            while len(resumed) < 32 * 1024:
                b = s.recv(4096)
                if not b:
                    break
                resumed += b
        except OSError:
            pass
        if len(resumed) == 0:
            note_fail("慢消费者恢复读取后拿不到任何数据")
        s.close()
        if not got.wait(timeout=3):
            note_fail("慢消费者停读期间正常消费者被饿死")
        print(f"EX SOAK phase1 slow-consumer: resumed={len(resumed)}B")

        # 阶段 2：弱网——读到一半 SO_LINGER=0 强断（RST），反复。
        for i in range(ROUNDS):
            try:
                s = socket.create_connection(("127.0.0.1", HTTP_PORT), timeout=2.0)
                s.sendall((f"GET /{APP}/{STREAM}.live.flv HTTP/1.1\r\n"
                           f"Host: 127.0.0.1\r\n\r\n").encode())
                s.settimeout(1.0)
                s.recv(4096)
                s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
                s.close()  # RST，模拟链路中断
            except OSError:
                pass
        print(f"EX SOAK phase2 weak-network: {ROUNDS} RST")

        # 阶段 3：超大抖动——反复 kill/重启推流，制造时间戳大跳与 GOP 断裂。
        for i in range(3):
            stop_pusher(pusher)
            time.sleep(0.8)
            pusher = start_pusher(ffmpeg)
            time.sleep(1.5)
            data = get_flv(timeout=2.0, limit=16 * 1024)
            if b"FLV" not in data[:128]:
                note_fail(f"推流重启第 {i + 1} 轮后拿不到 FLV 头")
        print("EX SOAK phase3 jitter: 3 publisher restarts")

        if srv.poll() is not None:
            note_fail(f"服务进程在异常场景中退出，returncode={srv.returncode}")
        if failures:
            print(f"EX SOAK: 失败 {len(failures)} 项")
            return 1
        print("EX SOAK: OK（慢消费者 / RST 弱网 / 源重启大抖动，服务存活）")
        return 0
    finally:
        stop.set()
        if reader is not None:
            reader.join(timeout=2)
        stop_pusher(pusher)
        srv.terminate()
        try:
            srv.wait(timeout=5)
        except subprocess.TimeoutExpired:
            srv.kill()


if __name__ == "__main__":
    try:
        sys.stdout.reconfigure(encoding="utf-8")
    except Exception:
        pass
    sys.exit(main())
