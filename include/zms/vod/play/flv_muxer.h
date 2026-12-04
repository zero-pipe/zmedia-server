/**
 * @file flv_muxer.h
 * @brief VOD HTTP-FLV 复用器。
 */
#ifndef ZMS_VOD_PLAY_FLV_MUXER_H
#define ZMS_VOD_PLAY_FLV_MUXER_H

struct zms_media_source;
struct zms_vod_buffer_reader;
struct zms_vod_flv_index;
struct zms_egress_clock;
#include "zms/media/container/flv/flv_index.h"
#include "zms/zms_export.h"
#include "zn/zn_errno.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct zms_vod_flv_muxer zms_vod_flv_muxer;

/** 点播（共享 vod_buffer reader） */
ZMS_API zms_vod_flv_muxer *zms_vod_flv_muxer_create(struct zms_media_source *src);
/** 外部传入 vod_buffer_reader（如 vod_play_lane） */
ZMS_API zms_vod_flv_muxer *zms_vod_flv_muxer_create_reader(struct zms_media_source *src,
                                                           struct zms_vod_buffer_reader *rd);
/** 重新绑定媒体源（借用，不转移所有权）；用于源信息晚到的场景。 */
ZMS_API void zms_vod_flv_muxer_bind_source(zms_vod_flv_muxer *m, struct zms_media_source *src);
struct zn_poller;
/** 绑定 I/O poller：使 tag/es 工作区走 poller 本地池，并传给内部 egress pipeline。 */
ZMS_API void zms_vod_flv_muxer_bind_poller(zms_vod_flv_muxer *m, struct zn_poller *pol);
/** 销毁复用器：释放 index view、按需 detach reader、归还缓冲、销毁 egress pipeline。对 NULL 安全。 */
ZMS_API void zms_vod_flv_muxer_destroy(zms_vod_flv_muxer *m);
/**
 * 启动输出 FLV header + onMetaData 前的准备工作：确定音视频轨道、arm 播放时钟。
 * @param out      输出缓冲
 * @param has_audio/has_video 声明的轨道（与源实际轨道取并）
 * @param out_len  实际写入长度
 * @return ZN_OK；参数非法 ZN_ERR_INVALID
 */
ZMS_API zn_err_t zms_vod_flv_muxer_start(zms_vod_flv_muxer *m, int has_audio, int has_video,
                                          uint8_t *out, size_t cap, size_t *out_len);

/**
 * 配置视频/音频参数集与总时长（构建 onMetaData 与首个 sequence 头用）。
 * @param video_cfg/audio_cfg 借用指针，调用方保证生命周期覆盖复用器
 * @param duration_ms 覆盖 onMetaData 的时长；0 表示由源推导
 */
ZMS_API void zms_vod_flv_muxer_configure(zms_vod_flv_muxer *m, const uint8_t *video_cfg,
                                         size_t video_len, const uint8_t *audio_cfg,
                                         size_t audio_len, uint64_t duration_ms);
/** 设置关键帧索引视图（接管所有权，旧 view 会被释放）；用于 onMetaData 的关键帧表。 */
ZMS_API void zms_vod_flv_muxer_set_index_view(zms_vod_flv_muxer *m, zms_vod_flv_index_view *view);
/** 设置完整关键帧索引（借用，不接管所有权）；与 set_index_view 二选一。 */
ZMS_API void zms_vod_flv_muxer_set_index_full(zms_vod_flv_muxer *m,
                                              const struct zms_vod_flv_index *idx);
/** 开启/关闭按真实时间节奏输出（HTTP-FLV 点播实时播放）；关闭时尽快洪泛。 */
ZMS_API void zms_vod_flv_muxer_set_http_realtime_pace(zms_vod_flv_muxer *m, int on);
/**
 * 跳转到指定位置：重锁播放时钟 epoch、清待发与时间戳、设 catchup 突发。
 * 无 reader 时为空操作；之后应等待关键帧再恢复常规节奏。
 */
ZMS_API void zms_vod_flv_muxer_seek(zms_vod_flv_muxer *m, uint32_t ms);
/** 标记 metadata 与音视频配置为首个 sequence 头均已发送，跳过 bootstrap 阶段。 */
ZMS_API void zms_vod_flv_muxer_skip_bootstrap(zms_vod_flv_muxer *m);
/** 使用外部提供的播放时钟（借用）；为空时内部自建。 */
ZMS_API void zms_vod_flv_muxer_bind_play_clock(zms_vod_flv_muxer *m, struct zms_egress_clock *clk);
/** 设置追赶突发帧数（<=0 视为 0，即不追赶）。 */
ZMS_API void zms_vod_flv_muxer_set_catchup(zms_vod_flv_muxer *m, int catchup);
/** 设置回放截止点（源媒体毫秒；0=不限）。到达后 next 返回 0 且 end_reached 置位。 */
ZMS_API void zms_vod_flv_muxer_set_end_ms(zms_vod_flv_muxer *m, uint64_t end_ms);
/** 是否已到达截止点（end_ms>0 且已越过）。 */
ZMS_API int zms_vod_flv_muxer_end_reached(const zms_vod_flv_muxer *m);
/** 查询视频是否已 armed（已发出可解码的视频起始点）。 */
ZMS_API int zms_vod_flv_muxer_video_armed(const zms_vod_flv_muxer *m);
/** 查询当前 catchup 突发剩余帧数（0 表示已处于常规节奏）。 */
ZMS_API int zms_vod_flv_muxer_catchup(const zms_vod_flv_muxer *m);

/**
 * 产出一个 FLV tag（onMetaData / config / 媒体帧按顺序）。
 * @param out     输出缓冲；容量不足返回 ZMS_SINK_NEED_BIGGER 并通过 out_len 给出所需字节，
 *                调用方换更大缓冲重试即可（暂存帧不会丢）
 * @return 1 产出成功；0 暂无数据；-1 错误；ZMS_SINK_NEED_BIGGER 缓冲不足
 */
ZMS_API int zms_vod_flv_muxer_next(zms_vod_flv_muxer *m, uint8_t *out, size_t cap, size_t *out_len);

#ifdef __cplusplus
}
#endif

#endif /* ZMS_VOD_PLAY_FLV_MUXER_H */
