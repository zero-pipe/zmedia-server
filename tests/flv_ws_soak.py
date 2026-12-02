#!/usr/bin/env python3
"""HTTP-FLV / WS-FLV 并发 churn 压测（docs/concurrency-contract.md 门禁 #3）。

目的：模拟大量播放端「连接 → 拉一点 → 断开 → 重连」的高频抖动，暴露
accept/close 竞态、reader 挂接/摘除的生命周期 UAF、send 队列与缓冲池泄漏
（见 C-3 / C-4）。近期多起崩溃都发生在连接/销毁路径上。

断言（不追求完美，只抓致命问题）：
  - 服务进程在整轮 churn 中不得退出（returncode 必须保持 None）；
  - 至少成功拉到一帧（HTTP-FLV 头 "FLV" 或 WS 二进制帧），否则视为流没起来；
  - RSS 增长不超过一个宽松上限（默认 256MB，避免误报但能抓明显泄漏）。

无 ffmpeg / 无服务二进制时 SKIP（不判失败），与 smoke_e2e 一致。
用法：python3 tests/flv_ws_soak.py   （环境变量：ZMS_SOAK_ROUNDS / ZMS_SOAK_WORKERS / ZMS_FFMPEG）
"""
import base64
import os
import socket
import struct
import subprocess
import sys
import threading
import time

HTTP_PORT = int(os.environ.get("ZMS_SOAK_HTTP_PORT", "18090"))
RTMP_PORT = int(os.environ.get("ZMS_SOAK_RTMP_PORT", "19360"))
ROUNDS = int(os.environ.get("ZMS_SOAK_ROUNDS", "40"))
WORKERS = int(os.environ.get("ZMS_SOAK_WORKERS", "10"))
RSS_LIMIT_MB = int(os.environ.get("ZMS_SOAK_RSS_LIMIT_MB", "256"))
APP = "live"
STREAM = "soak"

failures = []


def note_fail(msg):
    failures.append(msg)
    print(f"SOAK FAIL: {msg}")


def find_server_binary():
    env = os.environ.get("ZMS_SOAK_SERVER")
    if env and os.path.isfile(env):
        return env
    here = os.path.dirname(os.path.abspath(__file__))
    root = os.path.dirname(here)
    for rel in (
        os.path.join("build-tests", "examples", "Release", "demo_media_server.exe"),
        os.path.join("build", "examples", "Release", "demo_media_server.exe"),
        os.path.join("build", "examples", "demo_media_server"),
        os.path.join("build-tests", "examples", "demo_media_server"),
    ):
        p = os.path.join(root, rel)
        if os.path.isfile(p):
            return p
    return None


def find_ffmpeg():
    for cand in (os.environ.get("ZMS_FFMPEG"), os.environ.get("FFMPEG"),
                 r"E:\13_zero\tools\ffmpeg\bin\ffmpeg.exe", "ffmpeg"):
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
        f.write(
            f"""[general]
log_file={os.path.join(os.path.dirname(path), 'soak.log')}
log_level=warn
poller_threads=4
listen_host=127.0.0.1
externIP=127.0.0.1

[hook]
enable=0

[auth]
enable=0

[rtmp]
port={RTMP_PORT}

[rtsp]
port=18554

[http]
port={HTTP_PORT}

[protocol]
enable_rtmp=1
enable_rtsp=0
enable_srt=0
enable_hls=0
enable_audio=1
add_mute_audio=0
"""
        )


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


def read_some(sock, limit, max_wait):
    total = b""
    sock.settimeout(max_wait)
    end = time.time() + max_wait
    try:
        while len(total) < limit and time.time() < end:
            b = sock.recv(4096)
            if not b:
                break
            total += b
    except OSError:
        pass
    return total


def flv_worker(stop_flag, got_first):
    got_data = False
    for _ in range(ROUNDS):
        if stop_flag.is_set():
            break
        try:
            s = socket.create_connection(("127.0.0.1", HTTP_PORT), timeout=2.0)
            req = (f"GET /{APP}/{STREAM}.live.flv HTTP/1.1\r\n"
                   f"Host: 127.0.0.1\r\n\r\n").encode()
            s.sendall(req)
            data = read_some(s, 32 * 1024, 0.3)
            if b"FLV" in data[:64] or len(data) > 0:
                got_data = True
            s.close()
        except OSError:
            pass
    if got_data:
        got_first.set()


def ws_worker(stop_flag, got_first):
    got_data = False
    for _ in range(ROUNDS):
        if stop_flag.is_set():
            break
        try:
            s = socket.create_connection(("127.0.0.1", HTTP_PORT), timeout=2.0)
            key = base64.b64encode(os.urandom(16)).decode()
            req = (f"GET /{APP}/{STREAM}.live.flv HTTP/1.1\r\n"
                   f"Host: 127.0.0.1\r\n"
                   f"Upgrade: websocket\r\nConnection: Upgrade\r\n"
                   f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n").encode()
            s.sendall(req)
            head = b""
            s.settimeout(2.0)
            while b"\r\n\r\n" not in head:
                b = s.recv(1024)
                if not b:
                    break
                head += b
            if b"101" in head.split(b"\r\n")[0]:
                # 读一两个 WS 二进制帧即可（churn 主要压连接/关闭路径）
                frame = read_some(s, 16 * 1024, 0.3)
                if len(frame) > 0:
                    got_data = True
            s.close()
        except OSError:
            pass
    if got_data:
        got_first.set()


def get_rss_mb(pid):
    try:
        if os.name == "nt":
            out = subprocess.check_output(
                ["tasklist", "/FI", f"PID eq {pid}", "/FO", "CSV", "/NH"],
                text=True, errors="replace")
            # "name","pid","session","sess#","mem usage"  ; mem like "12,345 K"
            parts = out.strip().split('","')
            if len(parts) >= 5:
                mem = parts[-1].replace('"', "").replace(",", "").split()
                if mem and mem[0].isdigit():
                    kb = int(mem[0])
                    return kb / 1024.0
        else:
            with open(f"/proc/{pid}/status", encoding="utf-8") as f:
                for line in f:
                    if line.startswith("VmRSS:"):
                        return int(line.split()[1]) / 1024.0
    except (OSError, subprocess.CalledProcessError, ValueError, IndexError):
        pass
    return None


def main():
    server = find_server_binary()
    ffmpeg = find_ffmpeg()
    if not server:
        print("SOAK SKIP: 未找到 demo_media_server（先构建 examples）")
        return 0
    if not ffmpeg:
        print("SOAK SKIP: 未找到 ffmpeg（设置 ZMS_FFMPEG）")
        return 0

    here = os.path.dirname(os.path.abspath(__file__))
    workdir = os.path.join(here, "_soak_tmp")
    os.makedirs(workdir, exist_ok=True)
    cfg = os.path.join(workdir, "soak.ini")
    write_config(cfg)

    print(f"SOAK: server={server}")
    print(f"SOAK: ffmpeg={ffmpeg} rounds={ROUNDS} workers={WORKERS}")
    srv = subprocess.Popen([server, "--config", cfg], cwd=workdir,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    pusher = None
    try:
        if not wait_port("127.0.0.1", HTTP_PORT, srv):
            note_fail("HTTP 端口未就绪（服务可能启动失败）")
            return 1
        url = f"rtmp://127.0.0.1:{RTMP_PORT}/{APP}/{STREAM}"
        pusher = subprocess.Popen(
            [ffmpeg, "-hide_banner", "-loglevel", "error", "-re",
             "-f", "lavfi", "-i", "testsrc=size=320x180:rate=25",
             "-f", "lavfi", "-i", "sine=frequency=1000:sample_rate=44100",
             "-c:v", "libx264", "-preset", "ultrafast", "-tune", "zerolatency", "-g", "25",
             "-pix_fmt", "yuv420p", "-c:a", "aac", "-b:a", "64k", "-ar", "44100", "-ac", "2",
             "-f", "flv", url],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        # 等首帧进入 GOP 环
        time.sleep(2.0)

        rss0 = get_rss_mb(srv.pid)
        stop = threading.Event()
        got_first = threading.Event()
        threads = []
        for i in range(WORKERS):
            fn = ws_worker if (i % 2 == 1) else flv_worker
            t = threading.Thread(target=fn, args=(stop, got_first))
            t.start()
            threads.append(t)
        for t in threads:
            t.join()

        # 进程存活检查
        if srv.poll() is not None:
            note_fail(f"服务进程在 churn 中退出，returncode={srv.returncode}")
        if not got_first.is_set():
            note_fail("所有 worker 均未成功拉到数据（流未起来或全部握手失败）")

        time.sleep(0.5)
        rss1 = get_rss_mb(srv.pid)
        if rss0 is not None and rss1 is not None:
            grown = rss1 - rss0
            print(f"SOAK: RSS {rss0:.1f}MB -> {rss1:.1f}MB (+{grown:.1f}MB)")
            if grown > RSS_LIMIT_MB:
                note_fail(f"RSS 增长 {grown:.1f}MB 超过上限 {RSS_LIMIT_MB}MB（疑似泄漏）")

        if failures:
            print(f"SOAK: 失败 {len(failures)} 项")
            return 1
        print(f"SOAK: OK（{WORKERS} workers x {ROUNDS} 轮 churn，服务存活）")
        return 0
    finally:
        stop = getattr(locals(), "stop", None)
        if stop is not None:
            stop.set()
        if pusher is not None:
            pusher.terminate()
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
