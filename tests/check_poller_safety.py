#!/usr/bin/env python3
"""检查 poller 线程热路径上新增的阻塞调用（C-5）。

规则见 docs/concurrency-contract.md（C-5）：poller 线程回调内禁止 DNS / 阻塞网络 /
sleep / 慢磁盘 / join 等会拖住整个事件循环的调用。

设计哲学与本仓库 tidiness 门禁一致：**只检查本次变更新增的行，不回溯历史**。
历史代码里已有的此类调用通过 --diff 模式自然被忽略；新代码必须干净。

用法：
  # 手动：全量扫描给定文件/目录
  python3 tests/check_poller_safety.py src/
  # CI：只检查 base..HEAD 新增的行（推荐）
  python3 tests/check_poller_safety.py --diff <base-ref> [路径...]

豁免：
  1) 文件级 allow-list（合法运行在后台 IO 池 / 专用线程 / 主线程的模块）；
  2) 行内豁免：该行含 `poller-safe:` 注释（说明为何在 poller 上安全）。
退出码：0 = 通过；1 = 有违规。
"""
import os
import re
import subprocess
import sys

FORBIDDEN = [
    (re.compile(r"\bgetaddrinfo\s*\("), "DNS: getaddrinfo"),
    (re.compile(r"\bgethostbyname\s*\("), "DNS: gethostbyname"),
    (re.compile(r"\bzb_sleep_ms\s*\("), "sleep: zb_sleep_ms"),
    (re.compile(r"\bzn_sleep_ms\s*\("), "sleep: zn_sleep_ms"),
    (re.compile(r"(?<![\w])usleep\s*\("), "sleep: usleep"),
    (re.compile(r"(?<![\w_])sleep\s*\("), "sleep: sleep"),
    (re.compile(r"\bfopen\s*\("), "disk: fopen"),
    (re.compile(r"\bfopen_s\s*\("), "disk: fopen_s"),
    (re.compile(r"\bfclose\s*\("), "disk: fclose"),
    (re.compile(r"\bfflush\s*\("), "disk: fflush"),
    (re.compile(r"(?<![\w])rename\s*\("), "disk: rename"),
    (re.compile(r"(?<![\w_])stat\s*\("), "disk: stat"),
    (re.compile(r"\bopendir\s*\("), "disk: opendir"),
    (re.compile(r"\breaddir\s*\("), "disk: readdir"),
    (re.compile(r"\bpthread_join\s*\("), "join: pthread_join"),
    (re.compile(r"\bzb_thread_join\s*\("), "join: zb_thread_join"),
]

ALLOW_FILES = {
    "webhook_client.c", "dns_cache.c", "http_client.c", "thread_pool.c",
    "egress_mp4_recorder.c", "egress_segment_recorder.c",
    "zms_server.c", "gb_playback.c", "poller_drain.c",
    "config.c",  # 启动时加载配置（主线程），非 poller
}

EXEMPT_MARK = "poller-safe:"


def _reconfigure_stdout():
    try:
        sys.stdout.reconfigure(encoding="utf-8")
    except Exception:
        pass


def added_lines_by_file(base):
    """返回 {相对路径(正斜杠): set(新增的行号)}，来自 git diff -U0 base...HEAD。"""
    out = {}
    try:
        diff = subprocess.check_output(
            ["git", "diff", "-U0", "--diff-filter=AMR", base, "HEAD", "--",
             "src", "include"],
            text=True, encoding="utf-8", errors="replace")
    except (subprocess.CalledProcessError, FileNotFoundError) as exc:
        print(f"warning: git diff 失败，退回全量扫描: {exc}", file=sys.stderr)
        return None
    cur = None
    newln = 0
    for line in diff.splitlines():
        if line.startswith("+++ "):
            path = line[4:].strip()
            path = path[2:] if path.startswith("b/") else path
            cur = path.replace("\\", "/")
            if cur != "/dev/null":
                out.setdefault(cur, set())
        elif line.startswith("@@"):
            m = re.search(r"\+(\d+)(?:,(\d+))?", line)
            newln = int(m.group(1)) if m else 0
        elif line.startswith("+") and not line.startswith("+++"):
            if cur and cur != "/dev/null":
                out[cur].add(newln)
            newln += 1
        elif line.startswith(" "):
            newln += 1
    return out


def check_text(path, lines, only_lines=None):
    bad = []
    for lineno, line in enumerate(lines, 1):
        if only_lines is not None and lineno not in only_lines:
            continue
        if EXEMPT_MARK in line:
            continue
        stripped = line.lstrip()
        if stripped.startswith("//") or stripped.startswith("*"):
            continue
        for pat, why in FORBIDDEN:
            if pat.search(line):
                bad.append((path, lineno, why, line.strip()))
                break
    return bad


def read_lines(path):
    try:
        return open(path, encoding="utf-8", errors="replace").read().splitlines()
    except OSError as exc:
        print(f"warning: 无法读取 {path}: {exc}", file=sys.stderr)
        return []


def main(argv):
    args = argv[1:]
    diff_base = None
    if args[:1] == ["--diff"]:
        if len(args) < 2:
            print("用法: check_poller_safety.py --diff <base-ref> [路径...]", file=sys.stderr)
            return 2
        diff_base = args[1]
        args = args[2:]

    bad = []
    scanned = 0
    if diff_base:
        added = added_lines_by_file(diff_base)
        if added is None:
            # 退回全量
            targets = args or ["src"]
        else:
            for path, lines_set in added.items():
                base = os.path.basename(path)
                if base in ALLOW_FILES or not path.endswith(".c"):
                    continue
                if not os.path.isfile(path):
                    continue
                scanned += 1
                bad.extend(check_text(path, read_lines(path), only_lines=lines_set))
            targets = None
    else:
        targets = args or ["src"]

    if targets is not None:
        files = []
        for t in targets:
            if os.path.isdir(t):
                for root, _, names in os.walk(t):
                    files.extend(os.path.join(root, n) for n in names if n.endswith(".c"))
            elif t.endswith(".c"):
                files.append(t)
        for f in files:
            if os.path.basename(f) in ALLOW_FILES:
                continue
            scanned += 1
            bad.extend(check_text(f, read_lines(f)))

    if bad:
        for path, line, why, text in bad:
            print(f"{path}:{line}: poller 热路径疑似阻塞调用（{why}）\n"
                  f"    {text}\n"
                  f"    -> 移到后台 IO 池，或在本行加注释 `/* poller-safe: 原因 */`")
        print(f"\ncheck_poller_safety: {len(bad)} 处违规（已扫描 {scanned} 个文件）")
        return 1
    print(f"check_poller_safety: OK ({scanned} files)")
    return 0


if __name__ == "__main__":
    _reconfigure_stdout()
    sys.exit(main(sys.argv))
