/**
 * @file test_flv_live_timestamps.c
 * @brief HTTP-FLV/WS-FLV 出流时间戳契约门禁（docs/flv-timestamp-contract.md T-1..T-5）。
 *
 * 复用 test_g711_mute_audio.c 的建源范式：live_ingest 喂真实 Annex-B/AAC →
 * zms_flv_live_muxer 产出真实 FLV tag → 用 libflv 的 flv_tag_header_read 解字节。
 *
 * 断言（失败信息引用契约编号）：
 *   T-1 同轨 DTS 单调非减
 *   T-2 首视频媒体 tag ts=0；A/V 首媒体 tag 差 ≤ 300ms
 *   T-3 首视频媒体 tag 为关键帧
 *   T-4 首个 tag 是 onMetaData(type18,ts0)；config(seq header) 先于媒体
 *   T-5 prevTagSize==11+size；timestamp 24+8 拼接自洽
 */
#include "zms/core/stream/hub.h"
#include "zms/media/codec/codec_id.h"
#include "zms/publish/ingest/common/stream_ingest.h"
#include "zms/play/http_flv/live_muxer.h"
#include "zms/play/sink.h"
#include "zms/egress/pacing/egress_pacing.h"
#include "zms/media/clock.h"

#include "flv-header.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail;

#define FAIL(contract, fmt, ...)                                                                    \
    do {                                                                                            \
        fprintf(stderr, "FAIL [%s] %s:%d: " fmt "\n", (contract), __FILE__, __LINE__,               \
                ##__VA_ARGS__);                                                                     \
        g_fail++;                                                                                   \
    } while (0)

/* 最小 H.264 Annex-B：SPS + PPS + 一个 IDR 分片（内容不必可解码，只需形状正确）。 */
static const uint8_t k_h264_idr[] = {
    0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xc0, 0x0d, 0xd9, 0x00, 0x50, 0x00,
    0x1e, 0xd0, 0x0f, 0x12, 0x26, 0xa0, 0x00, 0x00, 0x00, 0x01, 0x68, 0xce,
    0x3c, 0x80, 0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x00, 0x10, 0xff,
    0xfe, 0xf6, 0xf0, 0x6a, 0x13, 0x2c, 0x38, 0x80,
};

/* 最小非关键帧 Annex-B：仅一个非 IDR NAL（type=1），用于制造 P 帧。 */
static const uint8_t k_h264_p[] = {
    0x00, 0x00, 0x00, 0x01, 0x41, 0x9a, 0x00, 0x10, 0x00, 0x00, 0x00, 0x01, 0x41, 0x9a, 0x00, 0x20,
};

/* 16 kHz 单声道 AAC 裸 ES 一帧。 */
static const uint8_t k_aac_es[] = {0x21, 0x10, 0x04, 0x60, 0x8c};

static uint32_t rd_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/* T-1 原语级断言：FLV/RTMP 非减钳制（回退→相等），HLS/DASH +1（回退→prev+1）。 */
static void check_timeline_clamp(void)
{
    zms_mux_av_timeline m;

    zms_mux_av_timeline_reset(&m);
    zms_mux_av_timeline_lock_origin(&m, 1000u);
    if (zms_mux_av_timeline_pts_nondecr(&m, ZMS_TRACK_VIDEO, 1000u) != 0u) {
        FAIL("T-1", "非减时间轴首帧应为 0");
    }
    if (zms_mux_av_timeline_pts_nondecr(&m, ZMS_TRACK_VIDEO, 1020u) != 20u) {
        FAIL("T-1", "非减时间轴正常帧应为 20");
    }
    /* 回退到原点之前：钳到 last(20)，不是 0/+1 */
    if (zms_mux_av_timeline_pts_nondecr(&m, ZMS_TRACK_VIDEO, 990u) != 20u) {
        FAIL("T-1", "非减时间轴回退应钳到相等(last=20)");
    }
    /* 相等输入：保持相等 */
    if (zms_mux_av_timeline_pts_nondecr(&m, ZMS_TRACK_VIDEO, 1020u) != 20u) {
        FAIL("T-1", "非减时间轴相等帧应保持相等(20)");
    }
    /* 对照：旧语义 +1 仍供 HLS/DASH/MP4 */
    zms_mux_av_timeline_reset(&m);
    zms_mux_av_timeline_lock_origin(&m, 1000u);
    (void)zms_mux_av_timeline_pts(&m, ZMS_TRACK_VIDEO, 1000u);
    (void)zms_mux_av_timeline_pts(&m, ZMS_TRACK_VIDEO, 1020u);
    if (zms_mux_av_timeline_pts(&m, ZMS_TRACK_VIDEO, 1010u) != 21u) {
        FAIL("T-1", "+1 时间轴（HLS/DASH/MP4）回退应为 last+1=21");
    }
}

int main(void)
{
    zms_protocol_opts opts;
    zms_live_ingest *ch;
    zms_media_source *src;
    zms_flv_live_muxer *m;
    uint8_t *hdr = NULL;
    size_t hdr_len = 0;
    uint8_t *buf;
    size_t cap = 1 << 16;
    /* 观测状态 */
    int last_ts[2] = {-1, -1}; /* [0]=video [1]=audio */
    int first_type = -1;
    int meta_count = 0;
    int first_video_cfg_idx = -1, first_video_media_idx = -1;
    int first_audio_cfg_idx = -1, first_audio_media_idx = -1;
    int first_video_key = -1;
    int max_abs_cts = 0, saw_cts100 = 0, first_media_cts = 0;
    uint32_t first_v_media_ts = 0, first_a_media_ts = 0;
    int saw_v_media = 0, saw_a_media = 0;
    int idx = 0;
    int iter;

    zms_egress_pacing_init(NULL);
    check_timeline_clamp();

    memset(&opts, 0, sizeof(opts));
    ch = zms_live_ingest_create("flvts", "s1", &opts);
    if (!ch) {
        FAIL("setup", "live_ingest_create 失败");
        return 1;
    }
    src = zms_live_ingest_source(ch);
    (void)zms_live_ingest_ensure_aac_config(ch, 16000, 1);

    /* 视频：IDR@0 + P 帧；在 iter==4 注入一次 DTS 回退（120 -> 100），验证整链把
     * 坏时间戳修订为单调（T-1 的修复能力，也是用户报"抖动"的根因类别）；其余跨度
     * ≤320ms 落在 pacing lead 窗内，保证确定性读取。音频：@0..300ms（20ms 步进）。 */
    for (iter = 0; iter < 9; ++iter) {
        uint32_t dts = (iter == 4) ? 100u : 40u * (uint32_t)iter; /* iter4 回退 */
        uint32_t pts = dts;
        const uint8_t *f = (iter == 0) ? k_h264_idr : k_h264_p;
        size_t flen = (iter == 0) ? sizeof(k_h264_idr) : sizeof(k_h264_p);

        /* T-6：给 P 帧注入 CTS。iter5 注入 800ms（应被归零），其余 P 帧 +100ms（应保留）。 */
        if (iter == 5) {
            pts = dts + 800u;
        } else if (iter != 0 && iter != 4) {
            pts = dts + 100u;
        }
        if (zms_live_ingest_input_h264_annexb(ch, f, flen, dts, pts, iter == 0) != ZN_OK) {
            FAIL("setup", "input_h264_annexb dts=%u 失败", dts);
        }
    }
    for (iter = 0; iter < 16; ++iter) {
        uint32_t dts = 20u * (uint32_t)iter;
        if (zms_live_ingest_input_aac_es(ch, k_aac_es, sizeof(k_aac_es), dts) != ZN_OK) {
            FAIL("setup", "input_aac_es dts=%u 失败", dts);
        }
    }
    if (!zms_media_source_use_gop_queue_play(src)) {
        FAIL("setup", "source 不可播（需 has_video + H264 + gop_queue）");
        zms_live_ingest_destroy(ch);
        return 1;
    }

    m = zms_flv_live_muxer_create(src);
    if (!m) {
        FAIL("setup", "flv_live_muxer_create 失败");
        zms_live_ingest_destroy(ch);
        return 1;
    }
    hdr = (uint8_t *)malloc(cap);
    buf = (uint8_t *)malloc(cap);
    if (!hdr || !buf) {
        FAIL("setup", "内存不足");
        goto done;
    }
    if (zms_flv_live_muxer_start(m, 1, 1, hdr, cap, &hdr_len) != ZN_OK || hdr_len < 13 ||
        memcmp(hdr, "FLV", 3) != 0) {
        FAIL("T-5", "FLV 头非法");
    }

    for (iter = 0; iter < 2000; ++iter) {
        size_t n = 0;
        int r = zms_flv_live_muxer_next(m, buf, cap, &n);

        if (r == ZMS_SINK_NEED_BIGGER) {
            uint8_t *nb;
            size_t ncap = (n > cap) ? n + 64 : cap * 2;
            nb = (uint8_t *)realloc(buf, ncap);
            if (!nb) {
                FAIL("setup", "扩容失败 need=%zu", n);
                break;
            }
            buf = nb;
            cap = ncap;
            continue;
        }
        if (r <= 0) {
            break;
        }
        if (n < 11) {
            FAIL("T-5", "tag 长度 %zu < 11", n);
            break;
        }
        {
            struct flv_tag_header_t th;
            const uint8_t *body = buf + 11;
            uint32_t prev;

            if (flv_tag_header_read(&th, buf, n) < 0) {
                FAIL("T-5", "flv_tag_header_read 失败 n=%zu", n);
                break;
            }
            /* T-5: prevTagSize == 11 + size */
            if ((size_t)(11 + th.size + 4) != n) {
                FAIL("T-5", "tag 总长不符 size=%u n=%zu", th.size, n);
            }
            prev = rd_be32(buf + 11 + th.size);
            if (prev != 11u + th.size) {
                FAIL("T-5", "prevTagSize=%u 应为 11+%u", prev, th.size);
            }
            /* T-5: timestamp 24+8 拼接自洽 */
            {
                uint32_t low24 = ((uint32_t)buf[4] << 16) | ((uint32_t)buf[5] << 8) | buf[6];
                uint32_t ex = buf[7];
                uint32_t packed = (ex << 24) | low24;
                if (packed != th.timestamp) {
                    FAIL("T-5", "timestamp 拼接 %u != %u", packed, th.timestamp);
                }
            }

            if (first_type < 0) {
                first_type = th.type;
            }
            if (th.type == 18) {
                meta_count++;
                if (th.timestamp != 0) {
                    FAIL("T-4", "onMetaData ts=%u 应为 0", th.timestamp);
                }
            } else if (th.type == 9 && th.size >= 2) {
                int is_cfg = (body[1] == 0);
                if (is_cfg) {
                    if (first_video_cfg_idx < 0) {
                        first_video_cfg_idx = idx;
                    }
                } else {
                    int t = 0; /* video */
                    struct flv_video_tag_header_t vh;

                    if (flv_video_tag_header_read(&vh, body, th.size) >= 0) {
                        int ac = vh.cts < 0 ? -vh.cts : vh.cts;

                        if (ac > max_abs_cts) {
                            max_abs_cts = ac;
                        }
                        if (vh.cts == 100) {
                            saw_cts100 = 1;
                        }
                        if (!saw_v_media) {
                            first_media_cts = vh.cts;
                            first_video_key = vh.keyframe;
                        }
                    }
                    if (!saw_v_media) {
                        first_v_media_ts = th.timestamp;
                        saw_v_media = 1;
                        first_video_media_idx = idx;
                    }
                    if (last_ts[t] >= 0 && (int)th.timestamp < last_ts[t]) {
                        FAIL("T-1", "视频 dts 回退 %d -> %u", last_ts[t], th.timestamp);
                    }
                    last_ts[t] = (int)th.timestamp;
                }
            } else if (th.type == 8 && th.size >= 2) {
                int is_cfg = (body[1] == 0);
                if (is_cfg) {
                    if (first_audio_cfg_idx < 0) {
                        first_audio_cfg_idx = idx;
                    }
                } else {
                    int t = 1; /* audio */
                    if (!saw_a_media) {
                        first_a_media_ts = th.timestamp;
                        saw_a_media = 1;
                        first_audio_media_idx = idx;
                    }
                    if (last_ts[t] >= 0 && (int)th.timestamp < last_ts[t]) {
                        FAIL("T-1", "音频 dts 回退 %d -> %u", last_ts[t], th.timestamp);
                    }
                    last_ts[t] = (int)th.timestamp;
                }
            }
            idx++;
        }
    }

    /* T-4: 首个 tag 必须是 onMetaData(type18, ts0)，且只出现一次 */
    if (first_type != 18) {
        FAIL("T-4", "首个 tag type=%d 应为 18(onMetaData)", first_type);
    }
    if (meta_count != 1) {
        FAIL("T-4", "onMetaData 出现 %d 次，应为 1", meta_count);
    }
    if (first_video_cfg_idx < 0 || (first_video_media_idx >= 0 && first_video_cfg_idx > first_video_media_idx)) {
        FAIL("T-4", "视频 config 未先于媒体（cfg=%d media=%d）", first_video_cfg_idx, first_video_media_idx);
    }
    if (first_audio_cfg_idx < 0 || (first_audio_media_idx >= 0 && first_audio_cfg_idx > first_audio_media_idx)) {
        FAIL("T-4", "音频 config 未先于媒体（cfg=%d media=%d）", first_audio_cfg_idx, first_audio_media_idx);
    }

    if (!saw_v_media) {
        FAIL("T-3", "未产出视频媒体 tag");
    } else {
        if (first_video_key != 1) {
            FAIL("T-3", "首视频媒体 tag keyframe=%d 应为 1", first_video_key);
        }
        if (first_v_media_ts != 0) {
            FAIL("T-2", "首视频媒体 ts=%u 应为 0", first_v_media_ts);
        }
    }
    if (!saw_a_media) {
        FAIL("T-2", "未产出音频媒体 tag");
    } else {
        int diff = (int)first_a_media_ts - (int)first_v_media_ts;
        if (diff < 0) {
            diff = -diff;
        }
        if (diff > 300) {
            FAIL("T-2", "A/V 首媒体 ts 差 %dms > 300", diff);
        }
    }

    /* T-6：CTS 透传与 500ms 归零 */
    if (saw_v_media) {
        if (first_media_cts != 0) {
            FAIL("T-6", "首(IDR)视频 CTS=%d 应为 0", first_media_cts);
        }
        if (!saw_cts100) {
            FAIL("T-6", "未观察到 CTS=100（B 帧 pts-dts 未透传）");
        }
        if (max_abs_cts > 500) {
            FAIL("T-6", "存在 |CTS|=%d > 500，未按契约归零", max_abs_cts);
        }
    }

done:
    free(hdr);
    free(buf);
    zms_flv_live_muxer_destroy(m);
    zms_live_ingest_destroy(ch);

    if (g_fail) {
        fprintf(stderr, "test_flv_live_timestamps: %d 处契约失败\n", g_fail);
        return 1;
    }
    printf("test_flv_live_timestamps: OK (tags=%d vcfg=%d acfg=%d)\n", idx, first_video_cfg_idx,
           first_audio_cfg_idx);
    return 0;
}
