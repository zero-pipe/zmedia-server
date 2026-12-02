/**
 * @file record_index.c
 * @brief GB28181 本地 MP4 目录索引已移出 zmedia-server（由 zstorage 提供）。
 *
 * 保留查询句柄的最小实现，避免调用方分支；实际查询恒为空、选段恒失败。
 */
#include "zms/device/core/device_core.h"

#include <stdlib.h>
#include <string.h>

struct zms_device_record_list {
    size_t count;
};

zms_device_record_list *zms_device_record_query(const char *channel_id, const char *start_time,
                                                const char *end_time)
{
    (void)channel_id;
    (void)start_time;
    (void)end_time;
    return (zms_device_record_list *)calloc(1, sizeof(zms_device_record_list));
}

void zms_device_record_list_free(zms_device_record_list *list)
{
    free(list);
}

size_t zms_device_record_list_count(const zms_device_record_list *list)
{
    return list ? list->count : 0;
}

const zms_device_record_entry *zms_device_record_list_at(const zms_device_record_list *list,
                                                         size_t index)
{
    (void)list;
    (void)index;
    return NULL;
}

int zms_device_record_pick(const char *channel_id, const char *start_time, const char *end_time,
                           zms_device_record_entry *out, int64_t *offset_ms)
{
    (void)channel_id;
    (void)start_time;
    (void)end_time;
    if (out) {
        memset(out, 0, sizeof(*out));
    }
    if (offset_ms) {
        *offset_ms = 0;
    }
    return -1;
}
