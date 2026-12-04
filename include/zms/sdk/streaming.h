#ifndef ZMS_SDK_STREAMING_H
#define ZMS_SDK_STREAMING_H

/**
 * @file streaming.h
 * @brief ZMS SDK：流媒体接入/出流稳定面（供 zstorage 等进程内宿主使用）。
 *
 * 覆盖 zstorage 收口后需要的五类能力（对齐收口方案）：
 *   - 拉流代理（远端 RTSP/RTMP/HTTP-FLV/HLS → 本地 media_source）
 *   - 直播 ingest（H264/AAC Annex-B/ES → GOP）
 *   - GOP reader（直播环形队列 + 点播 play-buffer 统一读路径）
 *   - VOD source（文件点播源配置与打开）
 *   - egress feed（向出流管线喂 PS/ES 帧）
 *
 * 注意：本头是「能力聚合头」，不是版本承诺头；嵌入宿主只需要
 * version/server 时继续包含 `zms/sdk.h` 即可。
 */
#include "zms/version.h"
#include "zms/zms_export.h"

/* 拉流代理 + 直播 ingest */
#include "zms/pull/proxy.h"
#include "zms/publish/ingest/common/stream_ingest.h"

/* GOP 环形队列 + egress 统一读者 */
#include "zms/core/gop/queue.h"
#include "zms/egress/source/egress_source.h"

/* VOD 源 + FLV 出流 */
#include "zms/vod/io/source.h"
#include "zms/play/http_flv/live_muxer.h"
#include "zms/vod/play/flv_muxer.h"

/* 云存储宿主扩展：PS 打包、PS 收流挂录制、WebAPI 自定义路由、存储心跳 */
#include "zms/sdk/ps.h"
#include "zms/protocol/rtp/ps_server.h"
#include "zms/ops/api/webapi/webapi.h"
#include "zms/ops/api/webhook/webhook_client.h"

/* 注：ZM 共用模型桥接（bridge/zm_zms_bridge.h）是内部适配层，不承诺为 SDK 面；
 * 进程内宿主可用 -Isrc 显式包含（zstorage 收口时按此方式接入）。 */
#endif /* ZMS_SDK_STREAMING_H */
