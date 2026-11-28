/**
 * @file test_audio_track_meta.c
 * @brief 清流后音轨编码信息必须能重新识别。
 *
 * 回归点：source_clear（无读者时的自动清流、推流重连）会把 source->audio
 * 归零，但 ingress 的 have_audio_cfg 仍为 1。早期实现以该标志早退，
 * 于是 media/info 在清流一次之后长期返回 audioCodec=invalid、sampleRate=0，
 * 前端“编码信息”面板也就显示 invalid。国标 PS 的 AAC（stream_type=0x0F）
 * 与 G.711（0x90/0x91）都会命中这条路径。
 *
 * 验证方式：输入音轨确认元数据建立 → 清空 source → 再输入同样帧，
 * 断言 codec / 采样率 / 声道被重新填好。
 */
#include "zms/core/stream/hub.h"
#include "zms/media/codec/codec_id.h"
#include "zms/publish/ingest/common/stream_ingest.h"

#include <stdio.h>
#include <string.h>

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "check failed: %s (%s:%d)\n", #cond, __FILE__, __LINE__);             \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

/* 最小 H.264 Annex-B：SPS + PPS + IDR 分片，只为让视频轨 ready。 */
static const uint8_t k_h264_idr[] = {
    0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xc0, 0x0d, 0xd9, 0x00, 0x50, 0x00,
    0x1e, 0xd0, 0x0f, 0x12, 0x26, 0xa0, 0x00, 0x00, 0x00, 0x01, 0x68, 0xce,
    0x3c, 0x80, 0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x00, 0x10, 0xff,
    0xfe, 0xf6, 0xf0, 0x6a, 0x13, 0x2c, 0x38, 0x80,
};

/* GB28181 摄像机常见的 AAC 裸 ES：16000 Hz 单声道的一个帧。 */
static const uint8_t k_aac_es[] = {0x21, 0x10, 0x04, 0x60, 0x8c};

int main(void)
{
    zms_protocol_opts opts;
    zms_live_ingest *ch;
    zms_media_source *src;
    uint8_t g711[160];
    int i;

    memset(&opts, 0, sizeof(opts));
    ch = zms_live_ingest_create("audiometa", "s1", &opts);
    CHECK(ch != NULL);
    src = zms_live_ingest_source(ch);
    CHECK(src != NULL);

    CHECK(zms_live_ingest_input_h264_annexb(ch, k_h264_idr, sizeof(k_h264_idr), 0, 0, 1) == ZN_OK);

    /* 1) AAC 裸 ES（无 ADTS 头，国标 PS 的常见形态）也要能识别编码 */
    for (i = 0; i < 3; ++i) {
        CHECK(zms_live_ingest_input_aac_es(ch, k_aac_es, sizeof(k_aac_es),
                                           20u + 20u * (uint32_t)i) == ZN_OK);
    }
    CHECK(src->has_audio == 1);
    CHECK(src->audio.ready == 1);
    CHECK(src->audio.codec == ZMS_CODEC_AAC);
    CHECK(src->audio.sample_rate == 16000);
    CHECK(src->audio.channels == 1);

    /* 2) 模拟无读者自动清流：音轨元数据被归零，ingress 标志仍保留 */
    zms_media_source_clear(src);
    CHECK(src->has_audio == 0);
    CHECK(src->audio.ready == 0);

    /* 3) 清流后再来音频，编码信息必须自愈 */
    for (i = 0; i < 3; ++i) {
        CHECK(zms_live_ingest_input_aac_es(ch, k_aac_es, sizeof(k_aac_es),
                                           200u + 20u * (uint32_t)i) == ZN_OK);
    }
    CHECK(src->has_audio == 1);
    CHECK(src->audio.ready == 1);
    CHECK(src->audio.codec == ZMS_CODEC_AAC);
    CHECK(src->audio.sample_rate == 16000);
    CHECK(src->audio.channels == 1);

    /* 4) G.711 走同一条清流路径，也要能恢复 */
    for (i = 0; i < 3; ++i) {
        memset(g711, (uint8_t)(i & 0xff), sizeof(g711));
        CHECK(zms_live_ingest_input_g711_es(ch, ZMS_CODEC_G711A, g711, sizeof(g711),
                                            400u + 20u * (uint32_t)i) == ZN_OK);
    }
    CHECK(src->audio.codec == ZMS_CODEC_G711A);
    CHECK(src->audio.sample_rate == 8000);

    zms_media_source_clear(src);
    CHECK(src->audio.ready == 0);
    for (i = 0; i < 3; ++i) {
        memset(g711, (uint8_t)(i & 0xff), sizeof(g711));
        CHECK(zms_live_ingest_input_g711_es(ch, ZMS_CODEC_G711A, g711, sizeof(g711),
                                            600u + 20u * (uint32_t)i) == ZN_OK);
    }
    CHECK(src->has_audio == 1);
    CHECK(src->audio.ready == 1);
    CHECK(src->audio.codec == ZMS_CODEC_G711A);

    zms_live_ingest_destroy(ch);
    printf("audio track metadata survives source_clear\n");
    return 0;
}
