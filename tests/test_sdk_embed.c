/**
 * @file test_sdk_embed.c
 * @brief Goal 3 SDK 门禁：进程内宿主只依赖安装后的公共头 + libzms 即可编译链接。
 *
 * 覆盖 zstorage 收口需要的稳定面：sdk.h（server）+ sdk/streaming.h（拉流/GOP/VOD/PS）
 * 及本轮为 zstorage 适配新增的 webhook/VOD/PS-server/WebAPI 钩子符号。
 */
#include "zms/sdk.h"
#include "zms/sdk/streaming.h"

#include <stdio.h>
#include <string.h>

int main(void)
{
    zms_config cfg;
    zms_vod_config vod;
    zms_rtp_ps_source_started_fn ps_cb = NULL;
    zms_web_api_host_dispatch_fn api_cb = NULL;

    memset(&cfg, 0, sizeof(cfg));
    zms_config_default(&cfg);
    zms_vod_config_apply(&cfg); /* 初始化进程级 VOD 配置快照（含 playback_app） */

    /* 新 SDK 字段存在且默认值安全（空 URL = 不通知）。 */
    if (strcmp(cfg.record.playback_app, "playback") != 0) {
        fprintf(stderr, "default playback_app must be 'playback'\n");
        return 1;
    }
    zms_vod_config_default(&vod);
    if (strcmp(vod.playback_app, "playback") != 0) {
        fprintf(stderr, "vod playback_app default mismatch\n");
        return 1;
    }

    /* 取函数地址即验证这些符号在 libzms 中可解析（静态/共享构建均适用）。 */
    if (zms_webhook_post_json("http://127.0.0.1/hook", "{}") != -1) {
        fprintf(stderr, "post_json before init must fail\n");
        return 1;
    }
    zms_rtp_ps_server_set_source_started_cb(ps_cb, NULL);
    zms_web_api_set_host_dispatch(api_cb, NULL);
    zms_vod_set_slot_resolver(NULL);
    zms_vod_flv_muxer_set_end_ms(NULL, 0);
    if (zms_vod_flv_muxer_end_reached(NULL) != 0) {
        fprintf(stderr, "end_reached(NULL) must be 0\n");
        return 1;
    }
    zms_vod_source_set_initial_seek_ms(NULL, 0);
    if (zms_vod_is_playback_app("playback") != 1) {
        fprintf(stderr, "is_playback_app('playback') must be 1\n");
        return 1;
    }
    if (zms_container_demuxer_find(ZMS_CONTAINER_ZSLOT) != NULL) {
        fprintf(stderr, "zslot must not be registered by default\n");
        return 1;
    }

    printf("test_sdk_embed: OK\n");
    return 0;
}
