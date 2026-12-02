/**
 * @file gb_playback.c
 * @brief GB28181 本地录像查询/回放已移出 zmedia-server（由 zstorage 平台提供）。
 *
 * 保留信令路径所需的最小桩：RecordInfo 查询为空，回放打开失败；信令/取流不受影响。
 */
#include "device/gb28181/gb28181_internal.h"

#include <stddef.h>

gb_record_list *gb_record_query(const char *channel_id, const char *start_time,
                                const char *end_time)
{
    (void)channel_id;
    (void)start_time;
    (void)end_time;
    return NULL;
}

gb_playback *gb_playback_open(const char *channel_id, const char *start_time,
                              const char *end_time, zn_poller *poller)
{
    (void)channel_id;
    (void)start_time;
    (void)end_time;
    (void)poller;
    return NULL;
}

zms_media_source *gb_playback_source(gb_playback *p)
{
    (void)p;
    return NULL;
}

const uint8_t *gb_playback_video_config(gb_playback *p, size_t *len)
{
    (void)p;
    if (len) {
        *len = 0;
    }
    return NULL;
}

const uint8_t *gb_playback_audio_config(gb_playback *p, size_t *len)
{
    (void)p;
    if (len) {
        *len = 0;
    }
    return NULL;
}

int gb_playback_next(gb_playback *p, zms_gop_slot *slot, int timeout_ms)
{
    (void)p;
    (void)slot;
    (void)timeout_ms;
    return -1;
}

void gb_playback_close(gb_playback *p)
{
    (void)p;
}
