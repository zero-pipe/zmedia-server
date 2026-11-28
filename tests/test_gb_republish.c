/**
 * @file test_gb_republish.c
 * @brief 国标 RTP/PS 槽位在源被外部清空后，应能在下一个关键帧自愈重发布。
 *
 * 回归点：ps_server 的 publish_started 一旦置 1 就永不复位。平台侧
 * close_stream / 录像收尾 / 读者清理任一路径把 source 清掉（publishing=0、
 * GOP 与轨道信息全清）之后，槽位继续收 RTP 却再也不会重新 publish，
 * 表现为「设备一直在发，平台看到流没了」，进而重发 INVITE 或直接 BYE。
 *
 * 测试用真实链路：zm_ps_muxer 造 PS → zm_rtp_ps 切片 → UDP 打到槽位端口。
 */
#include "bridge/zm_ps_muxer.h"
#include "bridge/zm_rtp_ps.h"
#include "zms/core/stream/hub.h"
#include "zms/core/module_registry.h"
#include "zms/protocol/rtp/ps_server.h"
#include "zn/platform.h"
#include "zn/poller/poller.h"
#include "zb/os/thread.h"

#include <stdio.h>
#include <string.h>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET sock_t;
#define SOCK_INVALID INVALID_SOCKET
#define sock_close closesocket
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int sock_t;
#define SOCK_INVALID (-1)
#define sock_close close
#endif

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "check failed: %s (%s:%d)\n", #cond, __FILE__, __LINE__);              \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

#define APP "gb"
#define STREAM "repub1"

/* 最小 H.264 Annex-B：SPS + PPS + IDR */
static const uint8_t k_idr[] = {
    0x00, 0x00, 0x00, 0x01, 0x09, 0xE0,
    0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0x00, 0x1E, 0x95, 0xA8, 0x28, 0x0F, 0x00,
    0x44, 0xFC, 0xB8, 0x08, 0x80, 0x00, 0x00, 0x00, 0x01, 0x68, 0xCE, 0x3C, 0x80,
    0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x00, 0x21, 0x00, 0x22, 0x33, 0x44,
    0x55, 0x66, 0x77, 0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x11, 0x22,
};
static const uint8_t k_p[] = {
    0x00, 0x00, 0x00, 0x01, 0x09, 0xE0,
    0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0x00, 0x22, 0x33, 0x44, 0x55, 0x66,
    0x77, 0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x12, 0x34, 0x56,
};

static volatile int g_stop;

static void poller_main(void *user)
{
    zn_poller_run((zn_poller *)user, &g_stop);
}

typedef struct rtp_sink {
    sock_t sock;
    struct sockaddr_in dst;
    int count;
} rtp_sink;

static int rtp_write(void *user, const uint8_t *rtp, size_t len)
{
    rtp_sink *s = (rtp_sink *)user;

    if (!s || s->sock == SOCK_INVALID) {
        return -1;
    }
    if (sendto(s->sock, (const char *)rtp, (int)len, 0, (struct sockaddr *)&s->dst,
               sizeof(s->dst)) != (int)len) {
        return -1;
    }
    s->count++;
    return 0;
}

/* 造一帧 PS 并用 RTP 切片发到槽位端口。key=1 时带 SPS/PPS/IDR。 */
static int push_frame(zms_zm_ps_muxer *mux, int vid, int key, uint32_t ts90)
{
    return zms_zm_ps_muxer_input_video(mux, vid, key ? k_idr : k_p, key ? sizeof(k_idr) : sizeof(k_p),
                                       key, (int64_t)ts90, (int64_t)ts90) == 0
               ? 0
               : -1;
}

static uint64_t g_ps_ts;

/* zm_ps_muxer 的输出回调：每段 PS 立即按 MTU 切片成 RTP 发出。 */
static int ps_out(void *user, int stream, const uint8_t *ps, size_t len)
{
    zms_zm_rtp_ps *rtp = (zms_zm_rtp_ps *)user;

    (void)stream;
    return zms_zm_rtp_ps_input(rtp, ps, len, (uint32_t)g_ps_ts) == 0 ? 0 : -1;
}

static int wait_publishing(int want, int ms)
{
    int i;

    for (i = 0; i < ms / 10; ++i) {
        zms_media_source *src = zms_media_source_find("rtp-ps", APP, STREAM);

        if (src && (!!src->publishing == !!want)) {
            return 1;
        }
        zb_sleep_ms(10);
    }
    return 0;
}

int main(void)
{
    zn_poller *p = NULL;
    zb_thread *th = NULL;
    zms_rtp_ps_server_slot *slot = NULL;
    zms_rtp_ps_server_open_opts oopts;
    zms_zm_ps_muxer_opts mopts;
    zms_zm_ps_muxer *mux = NULL;
    zms_zm_rtp_ps_opts ropts;
    zms_zm_rtp_ps *rtp = NULL;
    rtp_sink sink;
    uint16_t port = 0;
    int vid;
    int i;
    int rc = 1;

#if defined(_WIN32)
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        fprintf(stderr, "WSAStartup failed\n");
        return 1;
    }
#endif
    zn_platform_init();
    zms_media_source_registry_init();
    /* 不注册 ingest codec 分发表的话，input_frame 会返回 ZN_ERR_NOT_IMPL，
     * 槽位永远进不了发布态——这是测试环境搭建问题，不是产品行为。 */
    zms_modules_register_all();

    p = zn_poller_create();
    CHECK(p != NULL);
    th = zb_thread_create(poller_main, p);
    CHECK(th != NULL);
    for (i = 0; i < 200 && !zn_poller_is_running(p); ++i) {
        zb_sleep_ms(1);
    }
    CHECK(zn_poller_is_running(p));

    memset(&oopts, 0, sizeof(oopts));
    oopts.poller = p;
    oopts.app = APP;
    oopts.stream = STREAM;
    oopts.payload_type = 96;
    oopts.tcp_mode = ZMS_RTP_PS_TCP_UDP;
    oopts.signaling_authorized = 1;
    CHECK(zms_rtp_ps_server_open(&oopts, &slot, &port) == ZN_OK);
    CHECK(slot != NULL && port > 0);

    memset(&sink, 0, sizeof(sink));
    sink.sock = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(sink.sock != SOCK_INVALID);
    sink.dst.sin_family = AF_INET;
    sink.dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sink.dst.sin_port = htons(port);

    memset(&ropts, 0, sizeof(ropts));
    ropts.payload_type = 96;
    ropts.ssrc = 0x0BADF00Du;
    ropts.seq = 1;
    ropts.mtu = 1200;
    ropts.write = rtp_write;
    ropts.user = &sink;
    rtp = zms_zm_rtp_ps_create(&ropts);
    CHECK(rtp != NULL);

    memset(&mopts, 0, sizeof(mopts));
    mopts.write = ps_out;
    mopts.user = rtp;
    mux = zms_zm_ps_muxer_create(&mopts);
    CHECK(mux != NULL);
    vid = zms_zm_ps_muxer_add_video(mux, ZMS_CODEC_H264);
    CHECK(vid > 0);

    /* 1) 首帧必须让槽位进入发布态 */
    g_ps_ts = 0;
    for (i = 0; i < 5; ++i) {
        g_ps_ts = (uint64_t)i * 3600u;
        CHECK(push_frame(mux, vid, i == 0, (uint32_t)(i * 3600)) == 0);
        zb_sleep_ms(20);
    }
    CHECK(wait_publishing(1, 2000));

    /* 2) 模拟外部 close_stream / 录像收尾把源清空 */
    {
        zms_media_source *src = zms_media_source_find("rtp-ps", APP, STREAM);

        CHECK(src != NULL);
        CHECK(src->publishing == 1);
        zms_media_source_clear(src);
        src->publishing = 0;
    }

    /* 3) 设备仍在发：下一个关键帧应触发自愈重发布 */
    for (i = 1; i <= 30; ++i) {
        g_ps_ts = (uint64_t)i * 90000u / 25u;
        uint32_t ts90 = 90000u * (uint32_t)i / 25u;

        g_ps_ts = ts90;
        CHECK(push_frame(mux, vid, (i % 10) == 0, ts90) == 0);
        zb_sleep_ms(10);
    }
    CHECK(wait_publishing(1, 3000));

    /* 4) 重发布后视频参数应重新可用（SPS 再次被解析） */
    {
        zms_media_source *src = zms_media_source_find("rtp-ps", APP, STREAM);

        CHECK(src != NULL);
        CHECK(src->has_video == 1);
        CHECK(src->video.ready == 1);
        CHECK(src->video.width >= 320 && src->video.height >= 240);
    }

    rc = 0;

    if (rc == 0) {
        printf("test_gb_republish: OK (rtp_pkts=%d)\n", sink.count);
    }
    zms_zm_rtp_ps_destroy(rtp);
    zms_zm_ps_muxer_destroy(mux);
    if (sink.sock != SOCK_INVALID) {
        sock_close(sink.sock);
    }
    if (slot) {
        zms_rtp_ps_server_close(slot);
    }
    g_stop = 1;
    if (p) {
        zn_poller_wake(p);
    }
    if (th) {
        zb_thread_join(th);
        zb_thread_destroy(th);
    }
    if (p) {
        zn_poller_destroy(p);
    }
    return rc;
}
