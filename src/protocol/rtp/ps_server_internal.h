/**
 * @file ps_server_internal.h
 * @brief RTP-PS 服务端私有结构。
 */
#ifndef ZMS_SRC_PROTOCOL_RTP_PS_SERVER_INTERNAL_H
#define ZMS_SRC_PROTOCOL_RTP_PS_SERVER_INTERNAL_H

#include "zms/core/auth.h"
#include "zms/protocol/rtp/ps_server.h"
#include "zms/publish/ingest/common/stream_ingest.h"
#include "zms/media/container/mpegps/mpegps_demuxer.h"
#include "zn/net/tcp_client.h"
#include "zn/net/tcp_server.h"
#include "zn/net/udp_server.h"
#include <stdint.h>

struct zn_poller_pool;
typedef struct zn_poller_pool zn_poller_pool;

struct zms_rtp_ps_server_slot {
    char key[256];
    char vhost[ZMS_VHOST_MAX];
    char app[ZMS_APP_MAX];
    char stream[ZMS_STREAM_MAX];
    uint16_t port;
    int payload_type;
    uint32_t ssrc_filter;
    int enable_ssrc_filter;
    int tcp_mode;
    zn_poller *poller;
    zn_poller_pool *poller_pool;
    zn_udp_server *udp;
    zn_tcp_server *tcp_srv;
    zn_tcp_session *tcp_sess;
    zn_tcp_client *tcp_cli;
    char tcp_peer_ip[64];
    uint16_t tcp_peer_port;
    uint8_t *tcp_asm;
    size_t tcp_asm_len;
    size_t tcp_asm_cap;
    zms_live_ingest *ingress;
    zms_media_source *source;
    void *rtp_ps_decoder;
    zms_mpegps_demuxer *ps_demuxer;
    uint8_t *rtp_ps_assembly;
    size_t rtp_ps_assembly_cap;

    /* ── RTCP 接收统计与回包 ─────────────────────────────────────────
     * GB28181 摄像机普遍按 RFC 3550 判断「对端是否还在接收」：收不到 RR
     * 就会主动 BYE，表现为播放 10s 左右断流再重邀。这里保存接收侧统计，
     * 由定时器周期回 RR；TCP 模式下 RR 走同一条连接（2 字节长度前缀）。 */
    zn_udp_server *rtcp_udp; /**< UDP 模式下 RTP 端口+1 的独立监听 */
    void *rtcp_timer;        /**< zn_poller_timer*，周期回 RR */
    uint32_t rtcp_local_ssrc;
    uint32_t rtcp_highest_seq_ext; /**< 扩展序号（含回绕） */
    uint32_t rtcp_base_seq_ext;
    uint32_t rtcp_expected;
    uint32_t rtcp_received;
    uint32_t rtcp_jitter_q4; /**< 抖动（RTP 时间戳单位 ×16） */
    int32_t rtcp_last_seq_ext;
    uint32_t rtcp_last_ts;
    uint64_t rtcp_last_arrival_us;
    uint32_t rtcp_last_sr_lsr;
    uint64_t rtcp_last_sr_us;
    int rtcp_last_sr_valid;
    char rtp_peer_ip[64]; /**< 最近一次发 RTP 的来源，RR 回给它 */
    uint16_t rtp_peer_port;
    uint32_t rtcp_src_ssrc; /**< 对端（摄像机）SSRC，报告块用它标识 */
    int rtcp_first;
    uint32_t rtcp_prev_expected; /**< 上次报告时的期望包数（算区间丢包率） */
    uint32_t rtcp_prev_received;
    char rtcp_peer_ip[64]; /**< 对端 RTCP 来源；收到过就优先回到这里 */
    uint16_t rtcp_peer_port;
    int publish_started;
    /** 信令层已授权（GB28181 协商）：开槽时跳过 token 验签，录制默认开启。 */
    int signaling_authorized;
    /** 外部直推开槽验签时得到的录制开关。 */
    int auth_enable_mp4;
    unsigned recv_pkts;
    unsigned raw_udp_pkts;
};

zms_rtp_ps_server_slot *zms_rtp_ps_server_slot_from_udp(zn_udp_server *udp);

#endif /* ZMS_SRC_PROTOCOL_RTP_PS_SERVER_INTERNAL_H */
