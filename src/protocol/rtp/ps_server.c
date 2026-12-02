/**
 * @file ps_server.c
 * @brief RTP-PS 服务端注册表（按 vhost/app/stream 查找）。
 */
#include "zms/protocol/rtp/ps_server.h"
#include "zms/util/dns_cache.h"
#include "protocol/rtp/ps_server_internal.h"
#include "zms/ops/api/webhook/webhook_client.h"
#include "zms/egress/recorder/egress_mp4_recorder.h"
#include "zms/core/event.h"
#include "zms/media/wire/rtcp.h"
#include "zms/media/wire/rtp_packet.h"
#include "zms/publish/ingest/common/stream_ingest.h"
#include "zms/util/buf_pool.h"
#include "rtp-payload.h"
#include "zn/net/tcp_client.h"
#include "zn/net/tcp_server.h"
#include "zn/net/udp_server.h"
#include "zn/net/socket.h"
#include "zn/platform.h"
#include "zn/util/timer.h"
#include "zn/util/log.h"
#include "zb/os/sync.h"
#include "zb/os/atomic.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ZMS_RTP_PS_RECV_BUF 65536
#define ZMS_RTP_PS_TCP_ASM_INIT 65536

/* 定义在文件后面的 RTCP 模块：收包路径先用到，这里前置声明。 */
static void rtp_ps_rtcp_note_sr(zms_rtp_ps_server_slot *slot, const uint8_t *data, size_t len);
static void rtp_ps_rtcp_learn_peer(zms_rtp_ps_server_slot *slot, const char *peer_ip,
                                   uint16_t peer_port);

typedef struct zms_rtp_ps_server_reg_entry {
    char key[256];
    zms_rtp_ps_server_slot *slot;
    struct zms_rtp_ps_server_reg_entry *next;
} zms_rtp_ps_server_reg_entry;

/*
 * 全局注册表用单链表。rtp/open、rtp/close 从 HTTP WebAPI 进入，而 HTTP 由多个
 * poller 线程并发处理（poller_pool），此外 SIP 信令线程也可能增删，因此**增删查
 * 必须互斥**，否则并发改写链表会撕裂指针、让 find 返回已释放的野 slot，进而在
 * close 拆 socket 时踩已释放内存（Windows 上表现为 0xc0000374 堆损坏 / close_fd
 * 写非法指针）。这里用一把可重入全局锁串行化所有注册表访问；数据面收包走
 * slot 的 user 指针、不查表，故不增加逐包开销。
 */
static zms_rtp_ps_server_reg_entry *g_rtp_ps_registry;
/* 宿主注入的 PS 源就绪回调（云存储录制器挂接点） */
static zms_rtp_ps_source_started_fn g_ps_source_started_cb;
static void *g_ps_source_started_user;

void zms_rtp_ps_server_set_source_started_cb(zms_rtp_ps_source_started_fn fn, void *user)
{
    g_ps_source_started_cb = fn;
    g_ps_source_started_user = user;
}
static unsigned g_rtp_ps_session_no;
static zb_mutex *g_rtp_ps_reg_mu;

/* 懒初始化可重入锁（CAS 保证多线程首次并发访问也只创建一次）。 */
static zb_mutex *rtp_ps_reg_mu(void)
{
    zb_mutex *m = g_rtp_ps_reg_mu;

    if (m) {
        return m;
    }
    m = zb_mutex_create(ZB_MUTEX_RECURSIVE);
    if (!m) {
        return NULL;
    }
    if (!zb_atomic_cas_ptr((void *volatile *)&g_rtp_ps_reg_mu, NULL, m)) {
        /* 另一线程抢先安装，丢弃自己创建的 */
        zb_mutex_destroy(m);
    }
    return g_rtp_ps_reg_mu;
}

static void rtp_ps_reg_add(zms_rtp_ps_server_slot *slot)
{
    zms_rtp_ps_server_reg_entry *e;

    if (!slot || !slot->key[0]) {
        return;
    }
    e = (zms_rtp_ps_server_reg_entry *)calloc(1, sizeof(*e));
    if (!e) {
        return;
    }
    strncpy(e->key, slot->key, sizeof(e->key) - 1);
    e->slot = slot;
    {
        zb_mutex *mu = rtp_ps_reg_mu();
        if (mu) zb_mutex_lock(mu);
        e->next = g_rtp_ps_registry;
        g_rtp_ps_registry = e;
        if (mu) zb_mutex_unlock(mu);
    }
}

static void rtp_ps_reg_remove(zms_rtp_ps_server_slot *slot)
{
    zms_rtp_ps_server_reg_entry **pp = &g_rtp_ps_registry;
    zb_mutex *mu;

    if (!slot) {
        return;
    }
    mu = rtp_ps_reg_mu();
    if (mu) zb_mutex_lock(mu);
    while (*pp) {
        if ((*pp)->slot == slot) {
            zms_rtp_ps_server_reg_entry *dead = *pp;
            *pp = dead->next;
            free(dead);
            break;
        }
        pp = &(*pp)->next;
    }
    if (mu) zb_mutex_unlock(mu);
}

/* 注册表键：vhost/app/stream 归一化拼串。空 vhost 用 ZLM 约定的 "__defaultVhost__"，
 * 空 app 默认 "live"，与其它协议模块的键保持一致，便于跨协议按同一 key 查找。 */
void zms_rtp_ps_server_make_key(const char *vhost, const char *app, const char *stream, char *key,
                                size_t key_cap)
{
    const char *vh = (vhost && vhost[0]) ? vhost : "__defaultVhost__";
    if (!key || key_cap == 0) {
        return;
    }
    snprintf(key, key_cap, "%s/%s/%s", vh, app && app[0] ? app : "live",
             stream && stream[0] ? stream : "");
}

zms_rtp_ps_server_slot *zms_rtp_ps_server_find_by_key(const char *key)
{
    zms_rtp_ps_server_slot *out = NULL;
    zb_mutex *mu;

    if (!key || !key[0]) {
        return NULL;
    }
    mu = rtp_ps_reg_mu();
    if (mu) zb_mutex_lock(mu);
    for (zms_rtp_ps_server_reg_entry *e = g_rtp_ps_registry; e; e = e->next) {
        if (strcmp(e->key, key) == 0) {
            out = e->slot;
            break;
        }
    }
    if (mu) zb_mutex_unlock(mu);
    return out;
}

zms_rtp_ps_server_slot *zms_rtp_ps_server_slot_from_udp(zn_udp_server *udp)
{
    zms_rtp_ps_server_slot *out = NULL;
    zb_mutex *mu = rtp_ps_reg_mu();

    if (mu) zb_mutex_lock(mu);
    for (zms_rtp_ps_server_reg_entry *e = g_rtp_ps_registry; e; e = e->next) {
        if (e->slot && e->slot->udp == udp) {
            out = e->slot;
            break;
        }
    }
    if (mu) zb_mutex_unlock(mu);
    return out;
}

zms_media_source *zms_rtp_ps_server_source(const zms_rtp_ps_server_slot *slot)
{
    return slot ? slot->source : NULL;
}

uint16_t zms_rtp_ps_server_port(const zms_rtp_ps_server_slot *slot)
{
    return slot ? slot->port : 0;
}

const char *zms_rtp_ps_server_app(const zms_rtp_ps_server_slot *slot)
{
    return slot ? slot->app : "";
}

const char *zms_rtp_ps_server_stream(const zms_rtp_ps_server_slot *slot)
{
    return slot ? slot->stream : "";
}

int zms_rtp_ps_server_payload_type(const zms_rtp_ps_server_slot *slot)
{
    return slot ? slot->payload_type : ZMS_RTP_PS_DEFAULT_PT;
}

int zms_rtp_ps_server_foreach(zms_rtp_ps_server_visit_fn fn, void *user)
{
    int n = 0;
    if (!fn) {
        return 0;
    }
    for (zms_rtp_ps_server_reg_entry *e = g_rtp_ps_registry; e; e = e->next) {
        if (e->slot && fn(e->key, e->slot, user) != 0) {
            break;
        }
        ++n;
    }
    return n;
}

int zms_rtp_ps_server_diag_get(const zms_rtp_ps_server_slot *slot, zms_rtp_ps_server_diag *out)
{
    uint64_t now_ms;
    unsigned long long accounted;

    if (!slot || !out) {
        return 0;
    }
    memset(out, 0, sizeof(*out));
    strncpy(out->app, slot->app, sizeof(out->app) - 1);
    strncpy(out->stream, slot->stream, sizeof(out->stream) - 1);
    out->port = slot->port;
    out->tcp_mode = slot->tcp_mode;
    out->wire_pkts = slot->diag_wire_pkts;
    out->wire_bytes = slot->diag_wire_bytes;
    out->pt_mismatch = slot->diag_pt_mismatch;
    out->ssrc_mismatch = slot->diag_ssrc_mismatch;
    out->seq_lost = slot->diag_seq_lost;
    out->seq_reorder = slot->diag_seq_reorder;
    out->seq_dup = slot->diag_seq_dup;
    out->ps_lost_mark = slot->diag_ps_lost_mark;
    out->frames_video = slot->diag_frames_video;
    out->frames_audio = slot->diag_frames_audio;
    out->frames_rejected = slot->diag_frames_rejected;
    out->gap_200ms = slot->diag_gap_200ms;
    out->gap_1s = slot->diag_gap_1s;
    out->max_gap_ms = (unsigned int)(slot->diag_max_gap_ms > 0xffffffffu ? 0xffffffffu
                                                                         : slot->diag_max_gap_ms);
    out->last_seq = slot->diag_last_seq;
    now_ms = zn_monotonic_ms();
    if (slot->diag_last_rx_ms && now_ms > slot->diag_last_rx_ms) {
        uint64_t gap = now_ms - slot->diag_last_rx_ms;

        out->ms_since_last_pkt = (unsigned int)(gap > 0xffffffffu ? 0xffffffffu : gap);
    }
    /* 丢包率分母用「已收 + 丢失」：只统计真正经过序号校验的 RTP 包 */
    accounted = (unsigned long long)slot->diag_wire_pkts + slot->diag_seq_lost;
    if (accounted > 0) {
        out->loss_pct = (double)slot->diag_seq_lost * 100.0 / (double)accounted;
    }
    return 1;
}

static void rtp_ps_slot_commit_publish(zms_rtp_ps_server_slot *slot)
{
    zms_media_event_publish(slot->source, ZMS_ORIGIN_RTP_PS_PUSH);
    zms_media_source_set_publisher(slot->source, slot, NULL);
    if (slot->source->enable_mp4) {
        (void)zms_mp4_recorder_start(slot->source, slot->poller);
    }
    if (g_ps_source_started_cb) {
        g_ps_source_started_cb(slot->source, g_ps_source_started_user);
    }
    slot->publish_started = 1;
    zn_info("[rtp-ps] publish ready app=%s stream=%s port=%u tcp_mode=%d enable_mp4=%d", slot->app,
             slot->stream, (unsigned)slot->port, slot->tcp_mode, slot->source->enable_mp4);
}

static void rtp_ps_slot_finish_publish(zms_rtp_ps_server_slot *slot)
{
    if (!slot || !slot->source) {
        return;
    }
    /* publish_started 只在「发布态仍然有效」时才算数：源可能被外部
     * close_stream / 读者清理 / 录像收尾清空过（source_clear 会把
     * publishing 置 0 并清 GOP 与轨道信息）。若不在这里复核，槽位会
     * 永久停在「收到 RTP 但不再发布」——平台侧看到流不在了就重发
     * INVITE 或直接 BYE，这正是 GB 播放十来秒后黑屏的主要表现之一。 */
    if (slot->publish_started && slot->source->publishing) {
        return;
    }
    if (slot->publish_started) {
        zn_info("[rtp-ps] republish after source reset app=%s stream=%s port=%u", slot->app,
                slot->stream, (unsigned)slot->port);
    }
    /* 信令协商槽位默认录制；外部直推按开槽时验签结论决定。 */
    slot->source->enable_mp4 = slot->signaling_authorized ? 1 : slot->auth_enable_mp4;
    rtp_ps_slot_commit_publish(slot);
}

/*
 * 首个视频关键帧到达后才真正“提交发布”。
 *
 * 为什么不在收到第一个 RTP 包时就发布：PS 流里关键帧之前的帧无法解码，播放端
 * 若在这些帧发布时接入会拿到不可解数据。等首个关键帧（此刻 SPS/PPS 也已通过
 * on_h264_ps 拿到）再 publish，订阅者一进来就是可解码的起点。
 * 顺带在这里决定是否录制：信令协商的槽位默认录，外部直推则按开槽时的鉴权结论。
 */
static void rtp_ps_on_ps_frame(const zms_frame *frame, void *user)
{
    zms_rtp_ps_server_slot *slot = (zms_rtp_ps_server_slot *)user;
    zn_err_t rc;

    if (!slot || !slot->ingress || !frame || frame->size == 0) {
        return;
    }
    rc = zms_live_ingest_input_frame(slot->ingress, frame);
    if (rc != ZN_OK) {
        slot->diag_frames_rejected++;
        /* 收到 PS 却迟迟不发布，最常见就是这里被 capability/编码检查挡掉了。
         * 日志只打前两帧，避免持续失败时刷屏。 */
        if (slot->recv_pkts <= 3) {
            zn_warn("[GB28181 zms] ps frame rejected codec=%s track=%d key=%d bytes=%zu rc=%d "
                    "app=%s stream=%s",
                    zms_codec_name(frame->codec), (int)frame->track, frame->keyframe, frame->size,
                    (int)rc, slot->app, slot->stream);
        }
        return;
    }
    if (frame->track == ZMS_TRACK_VIDEO) {
        slot->diag_frames_video++;
    } else if (frame->track == ZMS_TRACK_AUDIO) {
        slot->diag_frames_audio++;
    }
    if (frame->track == ZMS_TRACK_VIDEO && frame->keyframe) {
        rtp_ps_slot_finish_publish(slot);
    }
}

static void rtp_ps_on_h264_ps(const uint8_t *sps, size_t sps_len, const uint8_t *pps,
                              size_t pps_len, void *user)
{
    zms_rtp_ps_server_slot *slot = (zms_rtp_ps_server_slot *)user;

    if (!slot || !slot->ingress) {
        return;
    }
    (void)zms_live_ingest_set_h264_sps_pps(slot->ingress, sps, sps_len, pps, pps_len);
}

/*
 * 组装一个 PS 包用的缓冲区。每次按需 resize 后**复用同一块** slot->rtp_ps_assembly，
 * 而不是每次 malloc：收包路径每包一次分配会成为高频热点。free 回调是空操作，
 * 因为缓冲区归 slot 所有、下次 alloc 会覆盖，直到 slot 销毁统一清理。
 * 代价是 decoders 不能跨 alloc 保留多个包同时引用——但 rtp_payload_decode 是
 * 逐包同步解码，拿到 packet 后立即消费，不存在并发持有多包的情况。
 */
static void *rtp_ps_payload_alloc(void *param, int bytes)
{
    zms_rtp_ps_server_slot *slot = (zms_rtp_ps_server_slot *)param;

    if (!slot || bytes <= 0) {
        return NULL;
    }
    if (!zms_buf_pool_slot_resize(&slot->rtp_ps_assembly, &slot->rtp_ps_assembly_cap,
                                  (size_t)bytes)) {
        return NULL;
    }
    return slot->rtp_ps_assembly;
}

static void rtp_ps_payload_free(void *param, void *packet)
{
    (void)param;
    (void)packet;
}

/* 组装完成的 PS 包送进 demuxer。PACKET_LOST 标记的包（RTP 层判定丢帧）直接
 * 丢弃——把伪造的半包喂给 PS 解析会造成时间戳/帧边界错乱，不如等下一个完整包。 */
static int rtp_ps_payload_packet(void *param, const void *packet, int bytes, uint32_t timestamp,
                                 int flags)
{
    zms_rtp_ps_server_slot *slot = (zms_rtp_ps_server_slot *)param;

    (void)timestamp;
    if (!slot || !slot->ps_demuxer || !packet || bytes <= 0) {
        return 0;
    }
    if (flags & RTP_PAYLOAD_FLAG_PACKET_LOST) {
        slot->diag_ps_lost_mark++;
        return 0;
    }
    return zms_mpegps_demuxer_feed(slot->ps_demuxer, (const uint8_t *)packet, (size_t)bytes) ==
                   ZN_OK
               ? 0
               : -1;
}

/*
 * 建媒体端点：ingress（复用统一推流管道）+ PS demuxer + RTP 载荷解码器。
 *
 * 几处 clock/timeline 设定是为 PS 特性服务的：
 *   - video/audio 时钟都设 90000：PS 的 PES 时间戳就是 90k 基准；
 *   - set_stamp_max_delta(10000)：容忍 10s 的跳变，避免设备重启/回绕时被判为
 *     异常而丢帧；
 *   - defer_gop_vcfg=1：视频配置延后到真正拿到 SPS/PPS 再落地（PS 里 config
 *     可能与首帧分离）；timeline 线性化保证音视频按 DTS 单调推进。
 */
static zn_err_t rtp_ps_slot_create_media(zms_rtp_ps_server_slot *slot, const char *app,
                                          const char *stream)
{
    zms_mpegps_demuxer_opts psopts;
    struct rtp_payload_t rtp_handler;

    if (!slot || !app || !app[0] || !stream || !stream[0]) {
        return ZN_ERR_INVALID;
    }

    slot->ingress = zms_live_ingest_create_publish_schema_vhost(ZMS_SCHEMA_RTP_PS, slot->vhost,
                                                                 app, stream, NULL);
    if (slot->ingress) {
        zms_live_ingest_set_poller(slot->ingress, slot->poller);
    }
    slot->source = slot->ingress ? zms_live_ingest_source(slot->ingress) : NULL;
    if (!slot->source) {
        return ZN_ERR_STATE;
    }

    zms_live_ingest_set_rtp_clocks(slot->ingress, 90000, ZMS_CODEC_AAC, 90000);
    zms_live_ingest_set_stamp_max_delta(slot->ingress, 10000);
    zms_live_ingest_set_stamp_av_clamp(slot->ingress, 0);
    zms_live_ingest_set_timeline_linear_ms(slot->ingress, 1);
    zms_live_ingest_set_defer_gop_vcfg(slot->ingress, 1);

    memset(&psopts, 0, sizeof(psopts));
    psopts.on_frame = rtp_ps_on_ps_frame;
    psopts.on_h264_ps = rtp_ps_on_h264_ps;
    psopts.user = slot;
    slot->ps_demuxer = zms_mpegps_demuxer_create(&psopts);
    if (!slot->ps_demuxer) {
        zms_live_ingest_destroy(slot->ingress);
        slot->ingress = NULL;
        slot->source = NULL;
        return ZN_ERR_NOMEM;
    }

    memset(&rtp_handler, 0, sizeof(rtp_handler));
    rtp_handler.alloc = rtp_ps_payload_alloc;
    rtp_handler.free = rtp_ps_payload_free;
    rtp_handler.packet = rtp_ps_payload_packet;
    slot->rtp_ps_decoder = rtp_payload_decode_create(slot->payload_type, "PS", &rtp_handler, slot);
    if (!slot->rtp_ps_decoder) {
        zms_mpegps_demuxer_destroy(slot->ps_demuxer);
        slot->ps_demuxer = NULL;
        zms_live_ingest_destroy(slot->ingress);
        slot->ingress = NULL;
        slot->source = NULL;
        return ZN_ERR_NOMEM;
    }

    return ZN_OK;
}

/*
 * 拆卸媒体端点。linger 判断是重点：若媒体源处于“linger”（刚断流但保留一小段
 * 供重连/观看的宽限期），就不要 reset ingress、也不要 publish_fini，否则会把
 * 仍在被其他订阅者使用的源强行清空。只有非 linger 才真正销毁并广播下线。
 */
static void rtp_ps_slot_teardown_media(zms_rtp_ps_server_slot *slot)
{
    zms_media_source *src;

    if (!slot) {
        return;
    }
    src = slot->source;
    if (slot->rtp_ps_decoder) {
        rtp_payload_decode_destroy(slot->rtp_ps_decoder);
        slot->rtp_ps_decoder = NULL;
    }
    if (slot->ps_demuxer) {
        zms_mpegps_demuxer_destroy(slot->ps_demuxer);
        slot->ps_demuxer = NULL;
    }
    zms_buf_pool_slot_clear(&slot->rtp_ps_assembly, &slot->rtp_ps_assembly_cap);
    {
        int linger = src ? zms_media_source_linger(src, ZMS_ORIGIN_RTP_PS_PUSH) : 0;

        if (!linger && slot->ingress) {
            zms_live_ingest_reset(slot->ingress);
        }
        if (src) {
            zms_media_source_clear_publisher(src, slot);
            if (!linger) {
                zms_media_event_publish_fini(src, ZMS_ORIGIN_RTP_PS_PUSH);
            }
        }
    }
    if (slot->ingress) {
        zms_live_ingest_destroy(slot->ingress);
        slot->ingress = NULL;
    }
    slot->source = NULL;
    slot->publish_started = 0;
}

/*
 * 过滤并送一包 RTP 到 PS 解复用器。
 * 两道丢弃：payload type 不符、SSRC 不符（可选）。GB28181 场景常有多路流
 * 打到同一端口或存在探测包，靠 pt/ssrc 精确过滤掉非本会话的杂包。
 * 丢弃日志只在前几包（recv_pkts<=3）打印：错配若持续发生，每包一条日志会
 * 淹没输出；前几包足以暴露问题。
 */
static void rtp_ps_feed_rtp_packet(zms_rtp_ps_server_slot *slot, const uint8_t *data, size_t len,
                                   const char *peer_ip, uint16_t peer_port, int is_first_raw)
{
    zms_rtp_packet rtp;
    uint64_t now_ms;

    if (!slot || !data || len < ZMS_RTP_HDR_SIZE) {
        return;
    }
    /* ── 线缆级统计：先于一切过滤，回答「链路上到底来了什么」 ──────────
     * 与后面的丢帧/拒收统计对照，就能区分是摄像机没发/网络丢了，还是
     * 本地解复用与入站策略丢了。 */
    now_ms = zn_monotonic_ms();
    slot->diag_wire_bytes += (uint64_t)len;
    if (zms_rtp_is_rtcp(data, len)) {
        /* RTCP 只计入字节数。断流间隔必须按 RTP 算：若把保活 RTCP 也算进来，
         * 视频已经停了而 RTCP 还在跑时，ms_since_last_pkt 会一直显示很小。 */
        rtp_ps_rtcp_note_sr(slot, data, len);
        rtp_ps_rtcp_learn_peer(slot, peer_ip, peer_port);
        return;
    }
    /* ── RTP 到达间隔：周期性变大即对端暂停推流或链路抖动 ─────────────── */
    if (slot->diag_last_rx_ms && now_ms > slot->diag_last_rx_ms) {
        uint64_t gap = now_ms - slot->diag_last_rx_ms;

        if (gap > slot->diag_max_gap_ms) {
            slot->diag_max_gap_ms = gap;
        }
        /* 计数式指标可以两次取样作差，比「历史最大值」更适合判定一段时间内的卡顿 */
        if (gap > 200) {
            slot->diag_gap_200ms++;
        }
        if (gap > 1000) {
            slot->diag_gap_1s++;
        }
    }
    slot->diag_last_rx_ms = now_ms;
    slot->diag_wire_pkts++;
    if (is_first_raw) {
        zn_debug(
            "[GB28181 zms 4/6] first RTP/PS TCP from %s:%u len=%zu app=%s stream=%s expect_pt=%d",
            peer_ip ? peer_ip : "?", (unsigned)peer_port, len, slot->app, slot->stream,
            slot->payload_type);
    }
    if (zms_rtp_parse(data, len, &rtp) != ZN_OK) {
        return;
    }
    /* RTP 序号连续性：跨 16 位回绕比较。跳变是链路丢包最直接的证据
     * （TCP 传输理论上不丢，但设备侧应用层仍可能漏发）。 */
    {
        uint16_t last = (uint16_t)slot->diag_last_seq;
        int32_t delta = (int32_t)rtp.hdr.seq - (int32_t)last;

        if (!slot->diag_seq_valid) {
            slot->diag_seq_valid = 1;
        } else if (delta == 0) {
            slot->diag_seq_dup++;
        } else if (delta < 0) {
            delta += 65536;
            if (delta > 32768) {
                slot->diag_seq_reorder++;
            } else if (delta > 1) {
                slot->diag_seq_lost += (uint64_t)(delta - 1);
            }
        } else if (delta > 1) {
            slot->diag_seq_lost += (uint64_t)(delta - 1);
        }
        slot->diag_last_seq = rtp.hdr.seq;
    }
    if (slot->payload_type >= 0 && rtp.hdr.pt != (uint8_t)slot->payload_type) {
        slot->diag_pt_mismatch++;
        if (slot->recv_pkts <= 3) {
            zn_debug("[GB28181 zms] drop RTP pt=%u expect=%d app=%s stream=%s",
                      (unsigned)rtp.hdr.pt, slot->payload_type, slot->app, slot->stream);
        }
        return;
    }
    if (slot->enable_ssrc_filter && rtp.hdr.ssrc != slot->ssrc_filter) {
        slot->diag_ssrc_mismatch++;
        if (slot->recv_pkts <= 3) {
            zn_debug("[GB28181 zms] drop RTP ssrc=%u filter=%u app=%s stream=%s",
                      (unsigned)rtp.hdr.ssrc, (unsigned)slot->ssrc_filter, slot->app, slot->stream);
        }
        return;
    }
    if (!slot->rtp_ps_decoder) {
        return;
    }
    slot->recv_pkts++;

    /* ── RFC 3550 附录 A：序号/抖动统计 ────────────────────────────────
     * 只用于生成 RR 报告块，不影响媒体路径。序号按 16 位回绕展开成
     * 32 位，算术差永远落在有符号小范围内，避免跨回绕误判巨量丢包。 */
    {
        int32_t seq_ext = (int32_t)rtp.hdr.seq;

        if (slot->rtcp_first) {
            if (slot->rtcp_last_seq_ext >= 0) {
                int32_t delta = seq_ext - (slot->rtcp_last_seq_ext & 0xffff);
                if (delta < -32768) {
                    delta += 65536;
                } else if (delta > 32767) {
                    delta -= 65536;
                }
                seq_ext = slot->rtcp_last_seq_ext + delta;
            } else {
                seq_ext = (int32_t)rtp.hdr.seq;
            }
            if (seq_ext > (int32_t)slot->rtcp_highest_seq_ext) {
                /* 正常前进：期望包数累加序号跨度，便于算出真实丢包 */
                slot->rtcp_expected += (uint32_t)(seq_ext - (int32_t)slot->rtcp_highest_seq_ext);
                slot->rtcp_highest_seq_ext = (uint32_t)seq_ext;
            }
            slot->rtcp_received += 1;

            /* 抖动：RFC 3550 A.8，按到达间隔与 RTP 时间戳间隔之差的 1/16 平滑 */
            {
                uint64_t now_us = zn_monotonic_ms() * 1000u;

                if (slot->rtcp_last_arrival_us) {
                    int64_t d_us = (int64_t)(now_us - slot->rtcp_last_arrival_us);
                    int64_t d_ts = (int64_t)rtp.hdr.timestamp - (int64_t)slot->rtcp_last_ts;
                    /* 90kHz 时戳 → 微秒；AAC 等其它时钟按比值换算 */
                    int64_t d_ts_us = d_ts * 1000000LL / (int64_t)ZMS_RTP90_CLOCK;
                    int64_t diff = d_us - d_ts_us;
                    int64_t jitter_q4;

                    if (diff < 0) {
                        diff = -diff;
                    }
                    jitter_q4 = (int64_t)slot->rtcp_jitter_q4 + diff;
                    slot->rtcp_jitter_q4 = (uint32_t)(jitter_q4 / 16);
                }
                slot->rtcp_last_arrival_us = now_us;
                slot->rtcp_last_ts = rtp.hdr.timestamp;
            }
            slot->rtcp_last_seq_ext = seq_ext;
        } else {
            slot->rtcp_first = 1;
            slot->rtcp_last_seq_ext = seq_ext;
            slot->rtcp_highest_seq_ext = (uint32_t)seq_ext;
            slot->rtcp_base_seq_ext = (uint32_t)seq_ext;
            slot->rtcp_last_ts = rtp.hdr.timestamp;
            slot->rtcp_last_arrival_us = zn_monotonic_ms() * 1000u;
            slot->rtcp_expected = 1;
            slot->rtcp_received = 1;
        }
        /* 记录对端 SSRC 与来源，供 RR 报告块与回包地址使用 */
        slot->rtcp_src_ssrc = rtp.hdr.ssrc;
        if (peer_ip && peer_ip[0]) {
            strncpy(slot->rtp_peer_ip, peer_ip, sizeof(slot->rtp_peer_ip) - 1);
            slot->rtp_peer_ip[sizeof(slot->rtp_peer_ip) - 1] = '\0';
            slot->rtp_peer_port = peer_port;
        }
    }
    if (slot->recv_pkts == 1) {
        zn_info("[GB28181 zms 5/6] first RTP/PS app=%s stream=%s pt=%u ssrc=%u len=%zu from %s:%u "
                 "tcp_mode=%d",
                 slot->app, slot->stream, (unsigned)rtp.hdr.pt, (unsigned)rtp.hdr.ssrc, len,
                 peer_ip ? peer_ip : "?", (unsigned)peer_port, slot->tcp_mode);
    }
    (void)rtp_payload_decode_input(slot->rtp_ps_decoder, data, (int)len);
}

static int rtp_ps_tcp_asm_grow(zms_rtp_ps_server_slot *slot, size_t need)
{
    size_t cap;
    uint8_t *p;

    if (!slot) {
        return 0;
    }
    cap = slot->tcp_asm_cap ? slot->tcp_asm_cap : ZMS_RTP_PS_TCP_ASM_INIT;
    while (cap < need) {
        cap *= 2;
    }
    if (cap <= slot->tcp_asm_cap) {
        return 1;
    }
    p = (uint8_t *)realloc(slot->tcp_asm, cap);
    if (!p) {
        return 0;
    }
    slot->tcp_asm = p;
    slot->tcp_asm_cap = cap;
    return 1;
}

/** RFC4571：16 位 BE 长度 + RTP 包（GB28181 TCP/RTP/AVP） */
/* TCP 上 RTP 是定长前缀帧，且会跨 recv 边界，故必须累积到 tcp_asm 再按长度
 * 一帧帧切。长度字段非法（< RTP 头或 > 65535）时无法信任后续字节，直接清空
 * 缓冲重同步——继续按坏长度解析只会连环错位。 */
static void rtp_ps_tcp_feed(zms_rtp_ps_server_slot *slot, const void *data, size_t len,
                            const char *peer_ip, uint16_t peer_port)
{
    const uint8_t *in = (const uint8_t *)data;
    size_t off = 0;
    int first_raw = (slot->recv_pkts == 0 && slot->raw_udp_pkts == 0);

    if (!slot || !data || len == 0) {
        return;
    }
    slot->raw_udp_pkts++;
    if (!rtp_ps_tcp_asm_grow(slot, slot->tcp_asm_len + len)) {
        return;
    }
    memcpy(slot->tcp_asm + slot->tcp_asm_len, in, len);
    slot->tcp_asm_len += len;

    for (;;) {
        size_t remain = slot->tcp_asm_len;
        uint16_t pkt_len;

        if (remain < 2) {
            break;
        }
        pkt_len = (uint16_t)(((uint16_t)slot->tcp_asm[0] << 8) | slot->tcp_asm[1]);
        if (pkt_len < ZMS_RTP_HDR_SIZE || pkt_len > 65535) {
            zn_warn("[GB28181 zms] bad TCP RTP length=%u app=%s stream=%s, resync",
                     (unsigned)pkt_len, slot->app, slot->stream);
            slot->tcp_asm_len = 0;
            break;
        }
        if (remain < (size_t)2 + pkt_len) {
            break;
        }
        rtp_ps_feed_rtp_packet(slot, slot->tcp_asm + 2, pkt_len, peer_ip, peer_port, first_raw);
        first_raw = 0;
        memmove(slot->tcp_asm, slot->tcp_asm + 2 + pkt_len, remain - 2 - pkt_len);
        slot->tcp_asm_len = remain - 2 - pkt_len;
    }
}

static void rtp_ps_on_udp_packet(zn_udp_server *srv, const char *peer_ip, uint16_t peer_port,
                                 const void *data, size_t len, void *user)
{
    zms_rtp_ps_server_slot *slot = (zms_rtp_ps_server_slot *)user;

    (void)srv;
    if (!slot || !data || len < ZMS_RTP_HDR_SIZE) {
        return;
    }
    /* RTCP 常与 RTP 共用监听（GB28181 UDP 约定为 RTP 端口+1，由独立 UDP
     * 监听收取）。这里也接住混入的 RTCP，保证收到 SR 时能更新 LSR。 */
    if (zms_rtp_is_rtcp((const uint8_t *)data, len)) {
        zms_rtcp_sr sr;

        if (zms_rtcp_parse_sr((const uint8_t *)data, len, &sr) == ZN_OK) {
            slot->rtcp_last_sr_lsr = (sr.ntp_sec << 16) | (sr.ntp_frac >> 16);
            slot->rtcp_last_sr_us = zn_monotonic_ms() * 1000u;
            slot->rtcp_last_sr_valid = 1;
        }
        return;
    }
    slot->raw_udp_pkts++;
    if (slot->raw_udp_pkts == 1) {
        zn_debug("[GB28181 zms 4/6] first UDP from %s:%u len=%zu app=%s stream=%s expect_pt=%d "
                  "ssrc_filter=%s",
                  peer_ip ? peer_ip : "?", (unsigned)peer_port, len, slot->app, slot->stream,
                  slot->payload_type, slot->enable_ssrc_filter ? "on" : "off");
    }
    rtp_ps_feed_rtp_packet(slot, (const uint8_t *)data, len, peer_ip, peer_port, 0);
}

static void rtp_ps_tcp_session_close(zms_rtp_ps_server_slot *slot)
{
    if (!slot) {
        return;
    }
    if (slot->tcp_sess) {
        zn_tcp_session_close(slot->tcp_sess);
        slot->tcp_sess = NULL;
    }
    if (slot->tcp_cli) {
        zn_tcp_client_close(slot->tcp_cli);
        zn_tcp_client_destroy(slot->tcp_cli);
        slot->tcp_cli = NULL;
    }
    slot->tcp_asm_len = 0;
}

static void rtp_ps_tcp_on_recv(zn_tcp_session *session, const void *data, size_t len, void *user)
{
    zms_rtp_ps_server_slot *slot = (zms_rtp_ps_server_slot *)user;
    (void)session;
    if (!slot) {
        return;
    }
    rtp_ps_tcp_feed(slot, data, len, slot->tcp_peer_ip[0] ? slot->tcp_peer_ip : "?",
                    slot->tcp_peer_port ? slot->tcp_peer_port : 0);
}

static void rtp_ps_tcp_on_error(zn_tcp_session *session, void *user)
{
    zms_rtp_ps_server_slot *slot = (zms_rtp_ps_server_slot *)user;
    (void)session;
    if (!slot) {
        return;
    }
    zn_debug("[GB28181 zms] RTP/PS TCP session closed app=%s stream=%s", slot->app, slot->stream);
    slot->tcp_sess = NULL;
}

static void rtp_ps_tcp_client_on_connect(zn_tcp_client *client, void *user)
{
    zms_rtp_ps_server_slot *slot = (zms_rtp_ps_server_slot *)user;
    (void)client;
    if (!slot) {
        return;
    }
    zn_debug("[GB28181 zms 3/6] TCP-ACTIVE connected -> %s:%u app=%s stream=%s", slot->tcp_peer_ip,
              (unsigned)slot->tcp_peer_port, slot->app, slot->stream);
}

static void rtp_ps_tcp_client_on_recv(zn_tcp_client *client, const void *data, size_t len,
                                      void *user)
{
    zms_rtp_ps_server_slot *slot = (zms_rtp_ps_server_slot *)user;
    (void)client;
    if (!slot) {
        return;
    }
    rtp_ps_tcp_feed(slot, data, len, slot->tcp_peer_ip, slot->tcp_peer_port);
}

static void rtp_ps_tcp_client_on_error(zn_tcp_client *client, void *user)
{
    zms_rtp_ps_server_slot *slot = (zms_rtp_ps_server_slot *)user;
    (void)client;
    if (!slot) {
        return;
    }
    zn_warn("[GB28181 zms] TCP-ACTIVE error app=%s stream=%s -> %s:%u", slot->app, slot->stream,
             slot->tcp_peer_ip, (unsigned)slot->tcp_peer_port);
    slot->tcp_cli = NULL;
}

static void rtp_ps_tcp_passive_on_recv(zn_tcp_session *session, const void *data, size_t len,
                                       void *user)
{
    zms_rtp_ps_server_slot *slot = (zms_rtp_ps_server_slot *)user;
    zn_socket *sock;
    char peer_ip[64];
    uint16_t peer_port = 0;

    if (!slot) {
        return;
    }
    /* 每个槽位只接受第一条被 accept 的连接：GB28181 一个媒体通道对应一个
     * 发送端，多余连接若不是同一条 session 就忽略，防止误接到别的推流者。 */
    if (slot->tcp_sess && slot->tcp_sess != session) {
        return;
    }
    if (!slot->tcp_sess) {
        slot->tcp_sess = session;
        sock = zn_tcp_session_socket(session);
        if (sock) {
            (void)zn_socket_get_peer(sock, peer_ip, sizeof(peer_ip), &peer_port);
        }
        strncpy(slot->tcp_peer_ip, peer_ip, sizeof(slot->tcp_peer_ip) - 1);
        slot->tcp_peer_port = peer_port;
        zn_debug(
            "[GB28181 zms 3/6] TCP-PASSIVE accepted from %s:%u app=%s stream=%s listen_port=%u",
            peer_ip, (unsigned)peer_port, slot->app, slot->stream, (unsigned)slot->port);
    }
    rtp_ps_tcp_on_recv(session, data, len, slot);
}

static void rtp_ps_tcp_passive_on_error(zn_tcp_session *session, void *user)
{
    zms_rtp_ps_server_slot *slot = (zms_rtp_ps_server_slot *)user;
    if (!slot) {
        return;
    }
    if (slot->tcp_sess == session) {
        slot->tcp_sess = NULL;
    }
    rtp_ps_tcp_on_error(session, slot);
}

/*
 * 为 TCP-ACTIVE 模式“预约”一个空闲 UDP 端口号：临时 bind 一个端口拿到系统
 * 分配的端口号后立即释放，把号码告诉平台（我们随后作为 client 主动连过去）。
 * 这里其实不占用该端口——TCP 主动连接不需要监听，只需要一个对外公告的
 * 端口号（部分平台会据此校验）。用 UDP 探测只是借用内核的端口分配机制，
 * reuse=1 降低与真占用的冲突。
 */
static zn_err_t rtp_ps_reserve_port_udp(uint16_t want_port, zn_poller *poller, uint16_t *out_port)
{
    zn_udp_server_opts_t uopts;
    static const zn_udp_server_ops_t noop_ops = {NULL};
    zn_udp_server *udp;

    memset(&uopts, 0, sizeof(uopts));
    uopts.host = "0.0.0.0";
    uopts.port = want_port;
    uopts.reuse = 1;
    uopts.poller = poller;
    uopts.ops = &noop_ops;
    udp = zn_udp_server_create(&uopts);
    if (!udp || zn_udp_server_start(udp) != ZN_OK) {
        if (udp) {
            zn_udp_server_destroy(udp);
        }
        return ZN_ERR_STATE;
    }
    *out_port = zn_udp_server_port(udp);
    zn_udp_server_stop(udp);
    zn_udp_server_destroy(udp);
    return ZN_OK;
}

static zn_err_t rtp_ps_tcp_passive_listen(zms_rtp_ps_server_slot *slot, uint16_t port)
{
    static const zn_tcp_session_ops_t passive_ops = {
        rtp_ps_tcp_passive_on_recv,
        rtp_ps_tcp_passive_on_error,
        NULL,
    };
    zn_tcp_server_opts_t topts;

    if (!slot || !slot->poller_pool) {
        return ZN_ERR_INVALID;
    }
    memset(&topts, 0, sizeof(topts));
    topts.host = "0.0.0.0";
    topts.port = port;
    topts.backlog = 8;
    topts.poller_pool = slot->poller_pool;
    topts.session_ops = &passive_ops;
    topts.session_user = slot;
    slot->tcp_srv = zn_tcp_server_create(&topts);
    if (!slot->tcp_srv || zn_tcp_server_start(slot->tcp_srv) != ZN_OK) {
        if (slot->tcp_srv) {
            zn_tcp_server_destroy(slot->tcp_srv);
            slot->tcp_srv = NULL;
        }
        return ZN_ERR_STATE;
    }
    slot->port = zn_tcp_server_port(slot->tcp_srv);
    return ZN_OK;
}

static zn_err_t rtp_ps_udp_listen(zms_rtp_ps_server_slot *slot, uint16_t port)
{
    zn_udp_server_opts_t uopts;
    static const zn_udp_server_ops_t udp_ops = {rtp_ps_on_udp_packet};

    /* 端口号必须是偶数：RFC 3550 规定 RTP 用偶数端口、RTCP 用紧邻的 port+1。
     * 让系统随机分配时可能拿到奇数端口，此时对端按约定把 RTCP 发到我们没
     * 监听的 port+1（奇数+1 撞到别人的端口），表现为收不到回执。这里最多
     * 重试 8 次直到拿到偶数端口。 */
    for (int attempt = 0; attempt < 8; ++attempt) {
        memset(&uopts, 0, sizeof(uopts));
        uopts.host = "0.0.0.0";
        uopts.port = port;
        uopts.reuse = 1;
        uopts.poller = slot->poller;
        uopts.ops = &udp_ops;
        uopts.user = slot;
        slot->udp = zn_udp_server_create(&uopts);
        if (!slot->udp || zn_udp_server_start(slot->udp) != ZN_OK) {
            if (slot->udp) {
                zn_udp_server_destroy(slot->udp);
                slot->udp = NULL;
            }
            return ZN_ERR_STATE;
        }
        slot->port = zn_udp_server_port(slot->udp);
        if (port != 0 || (slot->port % 2) == 0) {
            return ZN_OK;
        }
        zn_udp_server_stop(slot->udp);
        zn_udp_server_destroy(slot->udp);
        slot->udp = NULL;
    }
    return ZN_ERR_STATE;
}

/*
 * ── RTCP 接收报告（保活）────────────────────────────────────────────
 * GB28181 设备普遍按 RFC 3550 判断「对端是否还在接收」：RTP 到了以后若在
 * 一定时间内收不到任何 RTCP 回执（RR），设备会主动 BYE 断流，表现为播放
 * 十来秒后黑屏、平台再重新 INVITE。我们只收流不发送媒体，因此这里做最小
 * 但规范的一套接收侧：监听 RTP 端口+1 收 SR、按 RFC 3550 附录 A 统计丢包
 * 与抖动、周期回 RR（带 LSR/DLSR）。RR 只有 32 字节，开销可忽略。
 */
#define RTP_PS_RTCP_FIRST_MS 1000u
#define RTP_PS_RTCP_INTERVAL_MS 2500u

static void rtp_ps_rtcp_on_udp(zn_udp_server *srv, const char *peer_ip, uint16_t peer_port,
                               const void *data, size_t len, void *user);

/* 记录对端 SR 的 NTP 中间 32 位，供 RR 的 LSR/DLSR 使用 */
static void rtp_ps_rtcp_note_sr(zms_rtp_ps_server_slot *slot, const uint8_t *data, size_t len)
{
    zms_rtcp_sr sr;

    if (!slot || !data || zms_rtcp_parse_sr(data, len, &sr) != ZN_OK) {
        return;
    }
    slot->rtcp_last_sr_lsr = (sr.ntp_sec << 16) | (sr.ntp_frac >> 16);
    slot->rtcp_last_sr_us = zn_monotonic_ms() * 1000u;
    slot->rtcp_last_sr_valid = 1;
    if (sr.ssrc) {
        slot->rtcp_src_ssrc = sr.ssrc;
    }
}

static void rtp_ps_rtcp_learn_peer(zms_rtp_ps_server_slot *slot, const char *peer_ip,
                                   uint16_t peer_port)
{
    if (!slot || !peer_ip || !peer_ip[0] || peer_port == 0) {
        return;
    }
    strncpy(slot->rtcp_peer_ip, peer_ip, sizeof(slot->rtcp_peer_ip) - 1);
    slot->rtcp_peer_ip[sizeof(slot->rtcp_peer_ip) - 1] = '\0';
    slot->rtcp_peer_port = peer_port;
}

/* 监听 RTP 端口+1。设备发来的 SR/SDES/BYE 在这里消化；偶有设备把 RTP
 * 也发到这个端口，转给主处理路径即可。 */
static void rtp_ps_rtcp_on_udp(zn_udp_server *srv, const char *peer_ip, uint16_t peer_port,
                               const void *data, size_t len, void *user)
{
    zms_rtp_ps_server_slot *slot = (zms_rtp_ps_server_slot *)user;

    (void)srv;
    if (!slot || !data || len < 8) {
        return;
    }
    if (zms_rtp_is_rtcp((const uint8_t *)data, len)) {
        rtp_ps_rtcp_note_sr(slot, (const uint8_t *)data, len);
        rtp_ps_rtcp_learn_peer(slot, peer_ip, peer_port);
        return;
    }
    rtp_ps_on_udp_packet(srv, peer_ip, peer_port, data, len, user);
}

/* 计算并回一个 RR。返回非 0 表示已发出。 */
static int rtp_ps_rtcp_send_rr(zms_rtp_ps_server_slot *slot)
{
    uint8_t pkt[32];
    uint8_t framed[34];
    uint32_t expected_interval;
    uint32_t received_interval;
    uint32_t lost_interval = 0;
    uint32_t fraction = 0;
    uint32_t cumulative;
    uint32_t dlsr = 0;
    size_t n;
    const char *ip;
    uint16_t port;
    int first_report;

    if (!slot || !slot->rtcp_first) {
        return 0;
    }

    first_report = (slot->rtcp_prev_expected == 0);

    expected_interval = slot->rtcp_expected - slot->rtcp_prev_expected;
    received_interval = slot->rtcp_received - slot->rtcp_prev_received;
    if (expected_interval > 0) {
        if (received_interval < expected_interval) {
            lost_interval = expected_interval - received_interval;
        }
        fraction = (uint32_t)(((uint64_t)lost_interval << 8) / expected_interval);
        if (fraction > 255u) {
            fraction = 255u;
        }
    }
    slot->rtcp_prev_expected = slot->rtcp_expected;
    slot->rtcp_prev_received = slot->rtcp_received;

    cumulative = slot->rtcp_expected > slot->rtcp_received
                     ? slot->rtcp_expected - slot->rtcp_received
                     : 0;
    if (cumulative > 0x7fffffu) {
        cumulative = 0x7fffffu; /* 24 位有符号上限，防溢出成负丢包 */
    }
    if (slot->rtcp_last_sr_valid && slot->rtcp_last_sr_us) {
        uint64_t now_us = zn_monotonic_ms() * 1000u;
        uint64_t d_us = now_us > slot->rtcp_last_sr_us ? now_us - slot->rtcp_last_sr_us : 0;

        dlsr = (uint32_t)((d_us * 65536u) / 1000000u);
    }

    n = zms_rtcp_build_rr_ex(pkt, sizeof(pkt), slot->rtcp_local_ssrc, slot->rtcp_src_ssrc,
                             fraction, cumulative, slot->rtcp_highest_seq_ext & 0xffffu,
                             slot->rtcp_jitter_q4 >> 4, slot->rtcp_last_sr_lsr, dlsr);
    if (n != sizeof(pkt)) {
        return 0;
    }

    if (slot->tcp_mode == ZMS_RTP_PS_TCP_PASSIVE) {
        if (!slot->tcp_sess) {
            return 0;
        }
        /* RFC4571：TCP 上的 RTCP 同样带 2 字节长度前缀 */
        framed[0] = (uint8_t)(n >> 8);
        framed[1] = (uint8_t)n;
        memcpy(framed + 2, pkt, n);
        if (zn_tcp_session_send(slot->tcp_sess, framed, n + 2) != ZN_OK) {
            return 0;
        }
        if (first_report) {
            zn_info("[GB28181 zms] first RTCP RR app=%s stream=%s mode=TCP ssrc=%u", slot->app,
                    slot->stream, (unsigned)slot->rtcp_src_ssrc);
        }
        return 1;
    }
    if (slot->tcp_mode == ZMS_RTP_PS_TCP_ACTIVE) {
        if (!slot->tcp_cli) {
            return 0;
        }
        framed[0] = (uint8_t)(n >> 8);
        framed[1] = (uint8_t)n;
        memcpy(framed + 2, pkt, n);
        if (zn_tcp_client_send(slot->tcp_cli, framed, n + 2) != ZN_OK) {
            return 0;
        }
        if (first_report) {
            zn_info("[GB28181 zms] first RTCP RR app=%s stream=%s mode=TCP-ACTIVE ssrc=%u",
                    slot->app, slot->stream, (unsigned)slot->rtcp_src_ssrc);
        }
        return 1;
    }

    /* UDP：优先回到设备发 RTCP 的地址；还没收到过就按 RFC 3550 约定
     * 发到「RTP 来源端口+1」（即设备的 RTCP 端口）。 */
    if (slot->rtcp_peer_port && slot->rtcp_peer_ip[0]) {
        ip = slot->rtcp_peer_ip;
        port = slot->rtcp_peer_port;
    } else if (slot->rtp_peer_port && slot->rtp_peer_ip[0]) {
        ip = slot->rtp_peer_ip;
        port = (uint16_t)(slot->rtp_peer_port | 1u);
    } else {
        return 0;
    }
    if (slot->rtcp_udp) {
        if (zn_udp_server_sendto(slot->rtcp_udp, ip, port, pkt, n) != ZN_OK) {
            return 0;
        }
    } else if (slot->udp) {
        if (zn_udp_server_sendto(slot->udp, ip, port, pkt, n) != ZN_OK) {
            return 0;
        }
    } else {
        return 0;
    }
    if (first_report) {
        zn_info("[GB28181 zms] first RTCP RR app=%s stream=%s -> %s:%u src_ssrc=%u lost=%u jitter=%u",
                slot->app, slot->stream, ip, (unsigned)port, (unsigned)slot->rtcp_src_ssrc,
                (unsigned)cumulative, (unsigned)(slot->rtcp_jitter_q4 >> 4));
    }
    return 1;
}

static uint64_t rtp_ps_rtcp_tick(void *user)
{
    zms_rtp_ps_server_slot *slot = (zms_rtp_ps_server_slot *)user;

    if (!slot) {
        return 0;
    }
    (void)rtp_ps_rtcp_send_rr(slot);
    return (uint64_t)RTP_PS_RTCP_INTERVAL_MS;
}

/* 停 RTCP：必须先于关闭 udp/tcp 句柄，否则在途定时器会踩到已释放的槽位 */
static void rtp_ps_rtcp_stop(zms_rtp_ps_server_slot *slot)
{
    if (!slot) {
        return;
    }
    if (slot->rtcp_timer) {
        zn_poller_timer_cancel((zn_poller_timer *)slot->rtcp_timer);
        slot->rtcp_timer = NULL;
    }
    if (slot->rtcp_udp) {
        zn_udp_server_stop(slot->rtcp_udp);
        zn_udp_server_destroy(slot->rtcp_udp);
        slot->rtcp_udp = NULL;
    }
}

/* with_udp_rtcp：UDP 模式才需要单独监听 port+1（TCP 复用同一条连接） */
static void rtp_ps_rtcp_start(zms_rtp_ps_server_slot *slot, int with_udp_rtcp)
{
    static const zn_udp_server_ops_t rtcp_ops = {rtp_ps_rtcp_on_udp};

    if (!slot || !slot->poller) {
        return;
    }
    slot->rtcp_local_ssrc = (0x4d535253u ^ ((uint32_t)slot->port << 8));
    slot->rtcp_peer_ip[0] = '\0';
    slot->rtcp_peer_port = 0;

    if (with_udp_rtcp && slot->port && slot->port < 65535u) {
        zn_udp_server_opts_t uopts;

        memset(&uopts, 0, sizeof(uopts));
        uopts.host = "0.0.0.0";
        uopts.port = (uint16_t)(slot->port + 1u);
        uopts.reuse = 1;
        uopts.poller = slot->poller;
        uopts.ops = &rtcp_ops;
        uopts.user = slot;
        slot->rtcp_udp = zn_udp_server_create(&uopts);
        if (!slot->rtcp_udp || zn_udp_server_start(slot->rtcp_udp) != ZN_OK) {
            /* 绑不上 port+1 不至于让整路点播失败：仍可从 RTP 端口发 RR */
            zn_warn("[GB28181 zms] RTCP listen port=%u failed, RR will use RTP socket",
                    (unsigned)(slot->port + 1u));
            if (slot->rtcp_udp) {
                zn_udp_server_destroy(slot->rtcp_udp);
                slot->rtcp_udp = NULL;
            }
        } else {
            zn_info("[GB28181 zms] RTCP listen port=%u (RTP %u) app=%s stream=%s",
                    (unsigned)(slot->port + 1u), (unsigned)slot->port, slot->app, slot->stream);
        }
    }

    slot->rtcp_timer =
        zn_poller_do_delay(slot->poller, RTP_PS_RTCP_FIRST_MS, rtp_ps_rtcp_tick, slot);
    if (!slot->rtcp_timer) {
        zn_warn("[GB28181 zms] RTCP timer start failed app=%s stream=%s", slot->app, slot->stream);
    }
}

static void rtp_ps_slot_destroy(zms_rtp_ps_server_slot *slot)
{
    if (!slot) {
        return;
    }
    rtp_ps_rtcp_stop(slot);
    rtp_ps_reg_remove(slot);
    rtp_ps_tcp_session_close(slot);
    if (slot->tcp_srv) {
        zn_tcp_server_stop(slot->tcp_srv);
        zn_tcp_server_destroy(slot->tcp_srv);
        slot->tcp_srv = NULL;
    }
    if (slot->udp) {
        zn_udp_server_stop(slot->udp);
        zn_udp_server_destroy(slot->udp);
        slot->udp = NULL;
    }
    free(slot->tcp_asm);
    slot->tcp_asm = NULL;
    slot->tcp_asm_cap = slot->tcp_asm_len = 0;
    rtp_ps_slot_teardown_media(slot);
    free(slot);
}

/* 加锁按键摘除并返回 slot（从注册表移除，转移所有权）。找不到返回 NULL。 */
static zms_rtp_ps_server_slot *rtp_ps_reg_take_by_key(const char *key)
{
    zms_rtp_ps_server_reg_entry **pp = &g_rtp_ps_registry;
    zms_rtp_ps_server_slot *out = NULL;
    zb_mutex *mu;

    if (!key || !key[0]) {
        return NULL;
    }
    mu = rtp_ps_reg_mu();
    if (mu) zb_mutex_lock(mu);
    while (*pp) {
        if (strcmp((*pp)->key, key) == 0) {
            zms_rtp_ps_server_reg_entry *dead = *pp;
            out = dead->slot;
            *pp = dead->next;
            free(dead);
            break;
        }
        pp = &(*pp)->next;
    }
    if (mu) zb_mutex_unlock(mu);
    return out;
}

/* 关闭并释放槽位（对外 API）。关闭顺序在 rtp_ps_slot_destroy 内固定为：
 * 先摘注册表 → 断连接 → 停监听 → 释放装配缓冲 → 拆媒体端点 → free。 */
void zms_rtp_ps_server_close(zms_rtp_ps_server_slot *slot)
{
    zb_mutex *mu;

    if (!slot) {
        return;
    }
    /* 持锁销毁：与 add/find 串行，且内部 reg_remove 复用可重入锁。 */
    mu = rtp_ps_reg_mu();
    if (mu) zb_mutex_lock(mu);
    rtp_ps_slot_destroy(slot);
    if (mu) zb_mutex_unlock(mu);
}

/* 按键关闭：先在锁内把 slot 从注册表摘除，再销毁。这样多个线程并发 close 同一 key
 * 时只有一个能摘到 slot，杜绝重复销毁；也避免 find→close 之间被别的线程抢先释放。
 * 返回 1 表示命中并已销毁，0 表示无此 key。 */
int zms_rtp_ps_server_close_by_key(const char *key)
{
    zms_rtp_ps_server_slot *slot = rtp_ps_reg_take_by_key(key);

    if (!slot) {
        return 0;
    }
    zms_rtp_ps_server_close(slot);
    return 1;
}

zn_err_t zms_rtp_ps_server_connect(zn_poller *poller, const char *vhost, const char *app,
                                    const char *stream, const char *host, uint16_t port)
{
    zms_rtp_ps_server_slot *slot;
    char key[256];
    zn_tcp_client_opts_t copts;
    static const zn_tcp_client_ops_t cli_ops = {
        rtp_ps_tcp_client_on_connect,
        rtp_ps_tcp_client_on_recv,
        rtp_ps_tcp_client_on_error,
    };

    if (!poller || !app || !stream || !host || !host[0] || port == 0) {
        return ZN_ERR_INVALID;
    }
    zms_rtp_ps_server_make_key(vhost, app, stream, key, sizeof(key));
    slot = zms_rtp_ps_server_find_by_key(key);
    if (!slot) {
        return ZN_ERR_INVALID;
    }
    if (slot->tcp_mode != ZMS_RTP_PS_TCP_ACTIVE) {
        return ZN_ERR_INVALID;
    }
    if (slot->tcp_cli || slot->tcp_sess) {
        return ZN_ERR_STATE;
    }

    {
        char ipbuf[64];

    strncpy(slot->tcp_peer_ip, host, sizeof(slot->tcp_peer_ip) - 1);
    slot->tcp_peer_port = port;
    slot->poller = poller;

    memset(&copts, 0, sizeof(copts));
    copts.poller = poller;
    copts.ops = &cli_ops;
    copts.user = slot;
    slot->tcp_cli = zn_tcp_client_create(&copts);
    if (!slot->tcp_cli) {
        return ZN_ERR_NOMEM;
    }
    zn_debug("[GB28181 zms 3/6] TCP-ACTIVE connecting -> %s:%u app=%s stream=%s", host,
              (unsigned)port, app, stream);
    if (zn_tcp_client_connect(slot->tcp_cli, zms_dns_target(host, ipbuf, sizeof(ipbuf)), port) !=
        ZN_OK) {
        zn_tcp_client_destroy(slot->tcp_cli);
        slot->tcp_cli = NULL;
        return ZN_ERR_IO;
    }
    }
    return ZN_OK;
}

zn_err_t zms_rtp_ps_server_open(const zms_rtp_ps_server_open_opts *opts,
                                 zms_rtp_ps_server_slot **out_slot, uint16_t *out_port)
{
    zms_rtp_ps_server_slot *slot;
    zms_rtp_ps_server_open_opts local;
    const char *app;
    const char *stream;
    char key[256];
    zms_rtp_ps_server_slot *old;
    zms_auth_decision auth_dec;
    zn_err_t err;
    const char *mode_name;

    if (!opts || !opts->poller || !out_slot) {
        return ZN_ERR_INVALID;
    }
    local = *opts;
    app = local.app && local.app[0] ? local.app : "live";
    stream = local.stream && local.stream[0] ? local.stream : NULL;
    if (!stream) {
        return ZN_ERR_INVALID;
    }
    if (local.tcp_mode < 0) {
        local.tcp_mode = ZMS_RTP_PS_TCP_UDP;
    }
    if (local.tcp_mode == ZMS_RTP_PS_TCP_PASSIVE && !local.poller_pool) {
        return ZN_ERR_INVALID;
    }

    memset(&auth_dec, 0, sizeof(auth_dec));
    {
        zms_auth_request auth_req;

        memset(&auth_req, 0, sizeof(auth_req));
        auth_req.action = ZMS_AUTH_ACTION_PUBLISH;
        auth_req.schema = ZMS_SCHEMA_RTP_PS;
        auth_req.vhost = local.vhost;
        auth_req.app = app;
        auth_req.stream = stream;
        auth_req.params = local.params;
        if (!zms_auth_check(&auth_req, &auth_dec)) {
            zn_warn("[rtp-ps] open denied: app=%s stream=%s", app, stream);
            return ZN_ERR_DENIED;
        }
    }

    zms_rtp_ps_server_make_key(local.vhost, app, stream, key, sizeof(key));
    old = zms_rtp_ps_server_find_by_key(key);
    if (old) {
        /* 双击点播/重复 openRtpServer：复用已有监听，避免 close+重建竞态崩溃 */
        if (old->tcp_mode == local.tcp_mode && old->port != 0 &&
            (local.port == 0 || local.port == old->port)) {
            zn_info("[GB28181 zms 2/6] openRtpServer reuse key=%s port=%u pt=%d tcp_mode=%d "
                     "publish=%d",
                     key, (unsigned)old->port, old->payload_type, old->tcp_mode,
                     old->publish_started);
            *out_slot = old;
            if (out_port) {
                *out_port = old->port;
            }
            return ZN_OK;
        }
        zn_info("[GB28181 zms 2/6] openRtpServer replace key=%s old_port=%u -> new (mode %d->%d)",
                 key, (unsigned)old->port, old->tcp_mode, local.tcp_mode);
        zms_rtp_ps_server_close(old);
    }

    slot = (zms_rtp_ps_server_slot *)calloc(1, sizeof(*slot));
    if (!slot) {
        return ZN_ERR_NOMEM;
    }
    strncpy(slot->key, key, sizeof(slot->key) - 1);
    zms_vhost_normalize(local.vhost, slot->vhost, sizeof(slot->vhost));
    strncpy(slot->app, app, sizeof(slot->app) - 1);
    strncpy(slot->stream, stream, sizeof(slot->stream) - 1);
    slot->poller = local.poller;
    slot->poller_pool = local.poller_pool;
    slot->tcp_mode = local.tcp_mode;
    slot->payload_type = local.payload_type > 0 ? local.payload_type : ZMS_RTP_PS_DEFAULT_PT;
    slot->ssrc_filter = local.ssrc;
    slot->enable_ssrc_filter = local.enable_ssrc_filter;
    slot->signaling_authorized = local.signaling_authorized ? 1 : 0;
    slot->auth_enable_mp4 = auth_dec.enable_mp4;

    if (rtp_ps_slot_create_media(slot, app, stream) != ZN_OK) {
        free(slot);
        return ZN_ERR_STATE;
    }

    switch (slot->tcp_mode) {
    case ZMS_RTP_PS_TCP_PASSIVE:
        err = rtp_ps_tcp_passive_listen(slot, local.port);
        mode_name = "TCP-PASSIVE listen";
        break;
    case ZMS_RTP_PS_TCP_ACTIVE:
        err = rtp_ps_reserve_port_udp(local.port, slot->poller, &slot->port);
        mode_name = "TCP-ACTIVE (await connectRtpServer)";
        break;
    default:
        err = rtp_ps_udp_listen(slot, local.port);
        mode_name = "UDP";
        slot->tcp_mode = ZMS_RTP_PS_TCP_UDP;
        break;
    }
    if (err != ZN_OK) {
        rtp_ps_slot_destroy(slot);
        return err;
    }

    rtp_ps_reg_add(slot);
    rtp_ps_rtcp_start(slot, slot->tcp_mode == ZMS_RTP_PS_TCP_UDP);
    ++g_rtp_ps_session_no;
    zn_info("[GB28181 zms 2/6] openRtpServer #%u key=%s port=%u pt=%d mode=%s ssrc_filter=%s",
             g_rtp_ps_session_no, key, (unsigned)slot->port, slot->payload_type, mode_name,
             local.enable_ssrc_filter ? "on" : "off");

    *out_slot = slot;
    if (out_port) {
        *out_port = slot->port;
    }
    return ZN_OK;
}
