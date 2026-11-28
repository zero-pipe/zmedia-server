/**
 * @file test_gb_rtp_diag.c
 * @brief 收流诊断计数：区分「链路丢包」与「本地没解出帧」。
 *
 * 回归点：诊断值必须在 RTP 过滤和 PS 解复用之前统计，否则一旦本机丢帧，
 * 我们就无法证明问题不在自己这一侧。这里用裸 RTP 包（不构造 PS）验证：
 *   1. 序号连续时 seq_lost 恒为 0；
 *   2. 序号跳变时 seq_lost 精确等于跳变数，loss_pct 同步变化；
 *   3. payload type 不符的包计入 pt_mismatch 且仍算链路包；
 *   4. 无有效 PS 载荷时 wire_pkts 增长而 frames_video 不增长（本地没解出帧）。
 */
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
#define STREAM "diag1"

static volatile int g_stop;

static void poller_main(void *user)
{
    zn_poller_run((zn_poller *)user, &g_stop);
}

typedef struct diag_sink {
    sock_t sock;
    struct sockaddr_in dst;
    const zms_rtp_ps_server_slot *slot;
    int sent;
} diag_sink;

/* 只发 12 字节 RTP 头 + 少量填充：足够走完序号/PT 统计，但解不出 PS 帧。 */
static void send_pkt(diag_sink *s, uint16_t seq, uint8_t pt)
{
    uint8_t buf[12 + 16];

    memset(buf, 0x55, sizeof(buf));
    buf[0] = 0x80;
    buf[1] = pt;
    buf[2] = (uint8_t)(seq >> 8);
    buf[3] = (uint8_t)(seq & 0xff);
    buf[4] = 0x00;
    buf[5] = 0x00;
    buf[6] = 0x00;
    buf[7] = 0x01;
    buf[8] = 0x00;
    buf[9] = 0x00;
    buf[10] = 0x00;
    buf[11] = 0x01;
    sendto(s->sock, (const char *)buf, (int)sizeof(buf), 0, (struct sockaddr *)&s->dst,
           sizeof(s->dst));
    s->sent++;
}

static int wait_wire_pkts(const zms_rtp_ps_server_slot *slot, unsigned long long want, int ms)
{
    int i;

    for (i = 0; i < ms / 5; ++i) {
        zms_rtp_ps_server_diag d;

        if (zms_rtp_ps_server_diag_get(slot, &d) && d.wire_pkts >= want) {
            return 1;
        }
        zb_sleep_ms(5);
    }
    return 0;
}

int main(void)
{
    zn_poller *p = NULL;
    zb_thread *th = NULL;
    zms_rtp_ps_server_slot *slot = NULL;
    zms_rtp_ps_server_open_opts oopts;
    zms_rtp_ps_server_diag d;
    diag_sink sink;
    uint16_t port = 0;
    uint16_t seq = 100;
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
    sink.slot = slot;

    /* 1) 连续序号：不应报丢包 */
    for (i = 0; i < 50; ++i) {
        send_pkt(&sink, seq++, 96);
    }
    CHECK(wait_wire_pkts(slot, 50, 3000));
    CHECK(zms_rtp_ps_server_diag_get(slot, &d) == 1);
    CHECK(d.wire_pkts == 50);
    CHECK(d.seq_lost == 0);
    CHECK(d.frames_video == 0 && d.frames_audio == 0); /* 没带 PS，本地解不出帧 */
    CHECK(d.ms_since_last_pkt < 3000);

    /* 2) 每包跳 3 个号：丢包数应精确累加 */
    for (i = 0; i < 10; ++i) {
        seq += 3;
        send_pkt(&sink, seq++, 96);
    }
    CHECK(wait_wire_pkts(slot, 60, 3000));
    CHECK(zms_rtp_ps_server_diag_get(slot, &d) == 1);
    CHECK(d.wire_pkts == 60);
    CHECK(d.seq_lost == 30);
    CHECK(d.loss_pct > 30.0 && d.loss_pct < 34.0);

    /* 3) PT 不符：计入链路包，同时计入 pt_mismatch，不进解复用 */
    for (i = 0; i < 5; ++i) {
        send_pkt(&sink, seq++, 97);
    }
    CHECK(wait_wire_pkts(slot, 65, 3000));
    CHECK(zms_rtp_ps_server_diag_get(slot, &d) == 1);
    CHECK(d.wire_pkts == 65);
    CHECK(d.pt_mismatch == 5);
    CHECK(d.frames_video == 0);

    /* 4) 非法入参不崩 */
    CHECK(zms_rtp_ps_server_diag_get(NULL, &d) == 0);
    CHECK(zms_rtp_ps_server_diag_get(slot, NULL) == 0);

    rc = 0;
    printf("test_gb_rtp_diag: OK (wire=%llu lost=%llu pt_mismatch=%llu)\n", d.wire_pkts,
           d.seq_lost, d.pt_mismatch);

    sock_close(sink.sock);
    zms_rtp_ps_server_close(slot);
    g_stop = 1;
    zn_poller_wake(p);
    zb_thread_join(th);
    zb_thread_destroy(th);
    zn_poller_destroy(p);
    return rc;
}
