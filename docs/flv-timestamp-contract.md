# HTTP-FLV / WS-FLV 时间戳契约（对齐 ZLMediaKit）

> 见 `docs/stream-pipeline.md` §4 数据通路。本契约是**出站 FLV 封装**的强制约定，
> 由 `tests/test_flv_live_timestamps.c`（单元门禁）与 `tests/smoke_e2e.py`（集成门禁）共同校验。
> 依据是 ZLMediaKit 源码（`src/Rtmp/FlvMuxer.cpp`、`src/Common/Stamp.cpp`、
> `src/Common/MultiMediaSourceMuxer.cpp`、`ext-codec/H264Rtmp.cpp`）。
>
> 条目编号 T-xxx，测试失败信息会引用编号。改代码前先读本文件。

## 适用范围

- 直播 HTTP-FLV 与 WS-FLV 共用 `zms_flv_live_muxer`（`src/play/http_flv/muxer.c`），行为一致。
- 时间轴来源：入站 `zms_media_timeline`（`src/publish/ingest/`，已做 DeltaStamp 修订）
  → GOP 环毫秒 DTS → 出站 egress 共享时间轴 `zms_mux_av_timeline`（`src/media/clock.c`）
  → FLV tag `Timestamp`。

## T-1 同轨 DTS 单调非减

- 同一 track 内，输出的 FLV `Timestamp`（=DTS）**不得回退**。
- 若上游给出回退值，钳制为**上一帧的 Timestamp（相等）**，不是 `+1`。
  依据 ZLM `Stamp::revise`：`if (dts_out < _last_dts_out) dts_out = _last_dts_out;`（`Stamp.cpp:121-129`）。
- **已实现**：`zms_mux_av_timeline_pts_nondecr`（`src/media/clock.c`），由 FLV/RTMP 唯一出口
  `egress_flv_out_ts_ex` 调用；单测直接断言"回退→相等、相等→相等、+1 变体仍在"。
- **仅 FLV/RTMP wire** 采用"相等钳制"；HLS/DASH/MP4/TS 分片仍用 `zms_mux_av_timeline_pts` 的 `last+1`
  （避免零时长样本），二者分路径，互不影响。

## T-2 每轨首帧归零 + A/V 对齐

- 每轨的**第一帧**输出 Timestamp 为 0（减去该轨首帧 DTS）。
- 音视频两轨共享原点（出站以首个视频关键帧为锚，`egress_pipeline.c` 的
  `zms_mux_av_timeline_lock_origin`），对齐后 |音频首帧 − 视频首帧| ≤ 300 ms。
  依据 ZLM `Stamp::syncTo` / `MultiMediaSourceMuxer::onAllTrackReady`（`Stamp.cpp:132-186`）。

## T-3 首视频 tag 为关键帧

- 播放端必须先拿到 IDR 才能解码，故首个视频 tag 的 `FrameType` 必须为 1（关键帧）。
- 首个关键帧之前的音频帧**不输出**（GOP 缓存按关键帧裁剪；纯音频流不受此限）。
  依据 ZLM `RtmpMediaSource.h` 的 GOP 逐关键帧刷写约定。

## T-4 头与初始化序列顺序

对每个新播放连接，字节顺序固定为：

```
FLV header (9B) → PreviousTagSize0(0) → onMetaData(ts=0) → AVC sequence header(ts=0)
→ AAC sequence header(ts=0) → 媒体 tag
```

- `onMetaData` 是 AMF script tag（type=18），`Timestamp=0`。
- 每个 sequence header 必须先于该轨的首个媒体 tag。
- 依据 ZLM `FlvMuxer::onWriteFlvHeader`（`FlvMuxer.cpp:93-127`）。

## T-5 wire 编码

- `Timestamp` 为 32 位 DTS 毫秒：低 24 位大端写入 tag header 的 byte4-6，
  高 8 位写入 byte7（`timestamp_ex`）。读回 = `(ex<<24) | be24(ts)`。
- 每个 tag = `TagHeader(11B) + Body + PreviousTagSize(4B)`，`PreviousTagSize == 11 + body_size`。
- `DataSize` = body 长度（24 位大端）。tag type：8 音频 / 9 视频 / 18 script。
- 依据 ZLM `FlvMuxer::onWriteFlvTag`（`FlvMuxer.cpp:133-149`）、`set_be24`。

## T-6 视频 CTS（CompositionTime）

- FLV tag 的 `Timestamp` 装 **DTS**；视频 AVC 包体内带**有符号 24 位** `CompositionTime = PTS − DTS`。
- `|CTS| > 500 ms` 视为异常，归零（防解码器 PTS 跳变）。依据 ZLM `H264Rtmp.cpp:74-77`、`Stamp.cpp:227-233`。
- 无 B 帧的 zerolatency 直播下 CTS≡0；契约不强制产生 B 帧，但若入站带来 PTS≠DTS，必须如实编码 CTS。

## T-7 pacing：出流端不按墙钟节流（已实现）

- **默认**：出流端收到 GOP 环的数据即发送（"收到即发"），不做 DTS×墙钟节流。
  这是 ZLM 默认（`paced_sender_ms=0`，`FlvMuxer.cpp:62-80`）。平滑依赖"写端唤醒 → 逐批读 → 末包 flush"的
  唤醒驱动读取模型（HTTP 的 20ms manager 巡检 + 源实时产出速率的自然节拍），而不是墙钟 pacing。
- **实现**：`zms_egress_pacing.flv_live_pace`（`[play] flv_live_pace=0` 默认 0）：0=收回即发（ZLM 默认）；
  1=恢复 catchup 后的墙钟 pacing（低抖，略增延时）。落点在 `egress_flv_live_step` 的 `pace=` 计算。
- **滞后约束**：即使不 pacing，`zms_egress_live_flv_prep` 仍按 `ring_max_lag` 做 snap/seek_live，防积压无限增长。
- 注：`f884346` 曾在**拉取端**加墙钟 pacing 修抖动；现按 ZLM 默认关闭（`flv_live_pace=0`）。端到端实测
  （un-paced）：视频 0 DTS 回退、max_gap≈帧间隔 40ms、A/V 首差 19ms，未复现抖动；若个别场景仍抖，可设 `flv_live_pace=1`。

## 门禁映射

| 契约 | 单元门禁 `test_flv_live_timestamps.c` | 集成门禁 `smoke_e2e.py` / `flv_ws_soak.py` |
|---|---|---|
| T-1 | 逐 tag 断言同轨 ts 非减（含回退注入） | ffprobe dts 单调 |
| T-2 | 断言首帧 ts=0、A/V 首帧差 | ffprobe 起播对齐 |
| T-3 | 断言首个视频 tag FrameType=1 | ffprobe 首帧 keyframe |
| T-4 | 断言 onMetaData 存在且 ts=0、config 先于媒体 | 解析头序 |
| T-5 | 断言 prevTagSize 自洽、ts 24+8 拼接 | ffprobe 可解析 |
| T-6 | 断言 CTS 字节（含 >500ms 归零） | — |
| T-7 | `flv_live_pace` 开关 | 端到端 dts 单调 + churn 存活（flv_ws_soak） |
