# 示例程序

| 可执行文件 | 源码 | 说明 |
|------------|------|------|
| `demo_media_server` | [demo_media_server.c](demo_media_server.c) | 综合媒体服务：RTMP/RTSP 接入，HTTP-FLV/HLS/DASH/RTSP 播放，点播与 HTTP API |

[demo_server_runtime.c](demo_server_runtime.c) 负责配置加载与运行时初始化。

## demo_media_server

```bash
cp conf/config.ini config.ini
./build/examples/demo_media_server --config config.ini
# Windows: build\examples\Release\demo_media_server.exe --config config.ini
```

推流 `rtmp://host:1935/live/{stream}` 或 RTSP RECORD 后，按启动日志打印的
RTSP / HTTP-FLV / HLS / DASH 地址播放。`--log file` 可同时写日志文件。
