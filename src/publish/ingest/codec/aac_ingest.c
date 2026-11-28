/**
 * @file aac_ingest.c
 * @brief AAC 入站：ASC 配置与 ES 输入。
 */
#include "zms/publish/ingest/common/stream_ingest.h"
#include "zms/media/codec/aac/aac_over_rtmp.h"
#include "zms/media/codec/aac/aac_over_rtp.h"
#include "zms/media/clock.h"
#include "publish/ingest/common/ingest_internal.h"
#include "zn/util/log.h"
#include <string.h>
#include "zms/util/hex_decode.h"

/* 13 字节静音 AAC-LC ADTS 帧（44.1kHz/2ch），由 FFmpeg anullsrc 生成。 */
static const uint8_t s_mute_aac_adts[] = {
    0xff, 0xf1, 0x50, 0x80, 0x01, 0xbf, 0xfc, 0x21, 0x10, 0x04, 0x60, 0x8c, 0x1c};

typedef struct {
    zms_live_ingest *ch;
    uint32_t pes_raw_dts;
    unsigned idx;
    uint32_t frame_dur_ms;
    zn_err_t err;
} aac_split_ctx;

static zn_err_t aac_write_one_au(zms_live_ingest *ch, const uint8_t *au, size_t len,
                                  uint32_t raw_dts_ms)
{
    zms_frame frame;

    if (!ch || !au || len == 0) {
        return ZN_ERR_INVALID;
    }
    if (!ch->source->gop_queue) {
        return ZN_ERR_INVALID;
    }

    zms_frame_init(&frame);
    frame.data = (uint8_t *)au;
    frame.size = len;
    frame.dts_ms = frame.pts_ms = live_ingest_audio_pts(ch, raw_dts_ms);
    frame.codec = ZMS_CODEC_AAC;
    frame.track = ZMS_TRACK_AUDIO;
    live_ingest_write_frame(ch, &frame);
    /* 帧能写进去却可能没有元数据：source_clear 会清掉 source->audio 与
     * gop_queue 里的 ASC，而 have_audio_cfg 仍为 1。这里兜一层，保证
     * has_audio 只在音轨元数据成立时才置位，media/info 不会报 invalid。 */
    if (!ch->source->audio.ready || ch->source->audio.codec != ZMS_CODEC_AAC) {
        (void)zms_live_ingest_ensure_aac_config(ch, 0, 0);
    }
    ch->source->has_audio = 1;
    return ZN_OK;
}

static int aac_split_handler(const uint8_t *au, size_t len, void *user)
{
    aac_split_ctx *ctx = (aac_split_ctx *)user;
    uint32_t raw_dts;
    zn_err_t err;

    if (!ctx || !ctx->ch || ctx->err != ZN_OK) {
        return -1;
    }
    raw_dts = ctx->pes_raw_dts + ctx->idx * ctx->frame_dur_ms;
    err = aac_write_one_au(ctx->ch, au, len, raw_dts);
    if (err != ZN_OK) {
        ctx->err = err;
        return -1;
    }
    ctx->idx++;
    return 0;
}

zn_err_t zms_live_ingest_set_aac_config_hex(zms_live_ingest *ch, const char *config_hex)
{
    if (!ch || !ch->source || !config_hex) {
        return ZN_ERR_INVALID;
    }
    uint8_t asc[16];
    size_t asc_len = 0;
    if (zms_hex_decode(config_hex, asc, sizeof(asc), &asc_len) != ZN_OK || asc_len == 0) {
        return ZN_ERR_INVALID;
    }

    uint8_t *buf = live_ingest_work_buf(ch);
    size_t tag_len = 0;
    zn_err_t err = zms_rtmp_aac_seq_header(asc, asc_len, buf, ZMS_LIVE_INGEST_WORK_BUF, &tag_len);
    if (err == ZN_OK) {
        live_ingest_set_audio_config(ch, buf, tag_len);
        ch->have_audio_cfg = 1;
        ch->source->has_audio = 1;
        (void)zms_audio_track_from_asc(&ch->source->audio, asc, asc_len);
        if (ch->source->audio.sample_rate > 0) {
            ch->aac_rate = ch->source->audio.sample_rate;
        }
        if (ch->source->audio.channels > 0) {
            ch->aac_channels = ch->source->audio.channels;
        }
    }
    return err;
}

zn_err_t zms_live_ingest_ensure_aac_config(zms_live_ingest *ch, int sample_rate, int channels)
{
    const zms_audio_track *cur;
    int track_ok;

    if (!ch || !ch->source) {
        return ZN_OK;
    }
    /* have_audio_cfg 表示“上游发过配置”，但 source_clear 只清 source->audio
     * 和 gop_queue 的 ASC，不会回写它。因此必须同时确认音轨元数据仍在，
     * 否则清流一次之后 audioCodec 会永久停在 invalid。 */
    cur = &ch->source->audio;
    track_ok = cur->ready && cur->codec != ZMS_CODEC_INVALID;
    if (ch->have_audio_cfg && track_ok) {
        return ZN_OK;
    }
    /* 参数缺省时沿用已知配置，避免重建出 44.1k/2 与真实码流不符。 */
    if (sample_rate <= 0) {
        sample_rate = ch->aac_rate > 0 ? ch->aac_rate : 16000;
    }
    if (channels <= 0) {
        channels = ch->aac_channels > 0 ? ch->aac_channels : 1;
    }
    char hex[16];
    if (!zms_aac_build_config_hex(sample_rate, channels, hex, sizeof(hex))) {
        return ZN_ERR_INVALID;
    }
    zn_info("ingress: ensure AAC config=%s rate=%d ch=%d", hex, sample_rate, channels);
    if (ch->tl.audio_codec != ZMS_CODEC_AAC) {
        zms_media_timeline_set_audio(&ch->tl, ZMS_CODEC_AAC, (uint32_t)sample_rate);
    }
    return zms_live_ingest_set_aac_config_hex(ch, hex);
}

void zms_live_ingest_inject_mute_aac(zms_live_ingest *ch, uint32_t dts_ms)
{
    zms_frame frame;

    if (!ch || !ch->source || !ch->source->gop_queue) {
        return;
    }
    /* 补静音帧同样要先立住 44.1k/2 的 AAC 轨，否则 media/info 无编码信息。 */
    if (!ch->source->audio.ready || ch->source->audio.codec != ZMS_CODEC_AAC) {
        (void)zms_live_ingest_ensure_aac_config(ch, 44100, 2);
    }
    zms_frame_init(&frame);
    frame.data = (uint8_t *)(s_mute_aac_adts + 7); /* 跳过 7 字节 ADTS 头 */
    frame.size = sizeof(s_mute_aac_adts) - 7;
    frame.dts_ms = frame.pts_ms = dts_ms;
    frame.codec = ZMS_CODEC_AAC;
    frame.track = ZMS_TRACK_AUDIO;
    live_ingest_write_frame(ch, &frame);
    ch->source->has_audio = ch->source->audio.ready ? 1 : ch->source->has_audio;
}

zn_err_t zms_live_ingest_input_aac_es(zms_live_ingest *ch, const uint8_t *aac, size_t len,
                                       uint32_t dts_ms)
{
    int sample_rate;
    uint32_t frame_dur;
    aac_split_ctx split;

    if (!ch || !aac || len == 0) {
        return ZN_ERR_INVALID;
    }
    ch->real_audio = 1;
    ch->mute_audio_active = 0;

    /* defer_gop_vcfg 下队列从 IDR 起；AV 原点未设前跳过 AAC。 */
    if (ch->defer_gop_vcfg && ch->tl.linear_ms && !ch->av_origin_set) {
        return ZN_OK;
    }
    if (ch->defer_gop_vcfg && !ch->tl.linear_ms && !ch->gop_vcfg_applied) {
        return ZN_OK;
    }

    /* 除“上游首次发配置”外，source 被清空（音频轨 ready=0）也要重新建立。 */
    if (!ch->have_audio_cfg || !ch->source->audio.ready ||
        ch->source->audio.codec != ZMS_CODEC_AAC) {
        int rate = 0;
        int chans = 0;
        int from_adts = 0;

        if (len >= 7 && aac[0] == 0xff && (aac[1] & 0xf0) == 0xf0 &&
            zms_aac_adts_parse(aac, len, &rate, &chans)) {
            from_adts = 1;
        } else if (ch->source->audio.ready && ch->source->audio.codec == ZMS_CODEC_AAC) {
            rate = (int)ch->source->audio.sample_rate;
            chans = (int)ch->source->audio.channels;
        }
        /* GB28181 摄像机常把 AAC 以 PS 裸 ES（无 ADTS 头）推送。此前该分支不写
         * source->audio.codec，media/info 会报 audioCodec=invalid、sampleRate=0。
         * 统一走 ensure_aac_config：ADTS 解析到就用真实采样率，否则按摄像机常见
         * 配置 16kHz/单声道兜底，至少让轨道元数据成立、FLV 出口能带 ASC。 */
        if (!from_adts && rate <= 0 && ch->aac_rate > 0) {
            rate = ch->aac_rate;
        }
        if (!from_adts && chans <= 0 && ch->aac_channels > 0) {
            chans = ch->aac_channels;
        }
        (void)zms_live_ingest_ensure_aac_config(ch, rate, chans);
    }

    sample_rate =
        ch->source && ch->source->audio.ready ? (int)ch->source->audio.sample_rate : 44100;
    frame_dur = zms_codec_frame_duration_ms(ZMS_CODEC_AAC, (uint32_t)sample_rate);

    memset(&split, 0, sizeof(split));
    split.ch = ch;
    split.pes_raw_dts = dts_ms;
    split.frame_dur_ms = frame_dur > 0 ? frame_dur : 23u;
    split.err = ZN_OK;

    if (len >= 7 && aac[0] == 0xff && (aac[1] & 0xf0) == 0xf0) {
        if (zms_aac_es_foreach_frame(aac, len, aac_split_handler, &split) != ZN_OK &&
            split.err != ZN_OK) {
            return split.err;
        }
        if (split.idx == 0) {
            return ZN_ERR_INVALID;
        }
    } else {
        if (aac_write_one_au(ch, aac, len, dts_ms) != ZN_OK) {
            return ZN_ERR_INVALID;
        }
        split.idx = 1;
    }

    return ZN_OK;
}
