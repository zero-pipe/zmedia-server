/**
 * @file test_rtsp_client_watchdog.c
 * @brief RTSP 拉流客户端：RTP 静默看门狗 + RTCP/信令保活（对齐 ZLMediaKit）。
 *
 * 用一个极简的假 RTSP 服务器完成 OPTIONS/DESCRIBE/SETUP/PLAY 握手，PLAY 后
 * 只发几包 RTP 就不再发送。客户端应：
 *   1) 在保活间隔到达时发出 OPTIONS/GET_PARAMETER（服务器计数到 >=1）；
 *   2) 在 media_timeout_ms 收不到 RTP 后回调 on_error(ZN_ERR_TIMEOUT)。
 */
#include "zms/protocol/rtsp/client.h"
#include "zn/net/tcp_server.h"
#include "zn/poller/poller_pool.h"
#include "zb/os/platform.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "check failed: %s (%s:%d)\n", #cond, __FILE__, __LINE__);              \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

static volatile int g_ready;
static volatile int g_errors;
static volatile int g_err_code;
static volatile int g_keepalive;
static volatile int g_rtcp_rr;
static volatile int g_sdp_done;
static volatile int g_setup_done;
static volatile int g_play_done;

static char g_req[8192];
static size_t g_req_len;
static uint16_t g_port;

static int request_cseq(const char *req)
{
    const char *p = strstr(req, "CSeq:");

    if (!p) {
        p = strstr(req, "CSeq: ");
        if (!p) {
            return 1;
        }
    }
    p += 5;
    while (*p == ' ') {
        ++p;
    }
    return atoi(p);
}

static void srv_reply(zn_tcp_session *s, int cseq, const char *extra, const char *body)
{
    char buf[4096];
    int n;

    if (body) {
        n = snprintf(buf, sizeof(buf),
                     "RTSP/1.0 200 OK\r\nCSeq: %d\r\n%sContent-Type: application/sdp\r\n"
                     "Content-Length: %u\r\n\r\n%s",
                     cseq, extra ? extra : "", (unsigned)strlen(body), body);
    } else {
        n = snprintf(buf, sizeof(buf), "RTSP/1.0 200 OK\r\nCSeq: %d\r\n%s\r\n", cseq,
                     extra ? extra : "");
    }
    if (n > 0) {
        (void)zn_tcp_session_send(s, buf, (size_t)n);
        zn_tcp_session_flush(s);
    }
}

/* PLAY 之后发几包 interleaved RTP 就停发，制造“上游静默”。 */
static void srv_send_rtp(zn_tcp_session *s)
{
    uint8_t frame[4 + 12 + 8];
    unsigned i;

    memset(frame, 0, sizeof(frame));
    frame[0] = '$';
    frame[1] = 0; /* video interleaved RTP channel */
    frame[2] = 0;
    frame[3] = (uint8_t)(12 + 8);
    frame[4] = 0x80; /* RTP v2 */
    frame[5] = 96;   /* PT */
    frame[10] = 0x11;
    frame[11] = 0x22;
    frame[12] = 0x33;
    frame[13] = 0x44; /* SSRC */
    for (i = 0; i < 5; ++i) {
        frame[6] = (uint8_t)(i >> 8);
        frame[7] = (uint8_t)i; /* seq */
        frame[8] = (uint8_t)(i >> 8);
        frame[9] = (uint8_t)i; /* ts */
        frame[16] = 'R';
        frame[17] = 'T';
        frame[18] = 'P';
        frame[19] = 'A';
        (void)zn_tcp_session_send(s, frame, sizeof(frame));
    }
    zn_tcp_session_flush(s);
}

static void server_on_recv(zn_tcp_session *session, const void *data, size_t len, void *user)
{
    (void)user;
    if (len == 0 || g_req_len + len >= sizeof(g_req)) {
        g_req_len = 0;
        return;
    }
    memcpy(g_req + g_req_len, data, len);
    g_req_len += len;
    g_req[g_req_len] = '\0';

    for (;;) {
        char *end;
        size_t consumed;
        int cseq;

        /* 客户端保活会交替发 interleaved RTCP RR（通道 1），先剥掉二进制帧。 */
        while (g_req_len >= 4 && (unsigned char)g_req[0] == '$') {
            size_t plen = ((size_t)(unsigned char)g_req[2] << 8) | (unsigned char)g_req[3];
            size_t total = 4 + plen;

            if (g_req_len < total) {
                return;
            }
            if ((unsigned char)g_req[1] & 1) {
                ++g_rtcp_rr;
            }
            g_req_len -= total;
            memmove(g_req, g_req + total, g_req_len + 1);
        }

        end = strstr(g_req, "\r\n\r\n");
        if (!end) {
            return;
        }
        consumed = (size_t)(end - g_req) + 4;
        cseq = request_cseq(g_req);

        if (strncmp(g_req, "OPTIONS", 7) == 0) {
            if (g_play_done) {
                ++g_keepalive;
            }
            srv_reply(session, cseq,
                      "Public: OPTIONS, DESCRIBE, SETUP, PLAY, TEARDOWN, GET_PARAMETER\r\n", NULL);
        } else if (strncmp(g_req, "GET_PARAMETER", 13) == 0) {
            ++g_keepalive;
            srv_reply(session, cseq, "Session: 12345678;timeout=60\r\n", NULL);
        } else if (strncmp(g_req, "DESCRIBE", 8) == 0) {
            static const char *sdp =
                "v=0\r\n"
                "o=- 0 0 IN IP4 127.0.0.1\r\n"
                "s=zms-test\r\n"
                "c=IN IP4 127.0.0.1\r\n"
                "t=0 0\r\n"
                "m=video 0 RTP/AVP 96\r\n"
                "a=rtpmap:96 H264/90000\r\n"
                "a=fmtp:96 packetization-mode=1\r\n"
                "a=control:trackID=0\r\n";
            char extra[256];
            char base[128];

            snprintf(base, sizeof(base), "Content-Base: rtsp://127.0.0.1:%u/live/test/\r\n",
                     (unsigned)g_port);
            snprintf(extra, sizeof(extra), "%sSession: 12345678;timeout=60\r\n", base);
            g_sdp_done = 1;
            srv_reply(session, cseq, extra, sdp);
        } else if (strncmp(g_req, "SETUP", 5) == 0) {
            g_setup_done = 1;
            srv_reply(session, cseq,
                      "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n"
                      "Session: 12345678;timeout=60\r\n",
                      NULL);
        } else if (strncmp(g_req, "PLAY", 4) == 0) {
            g_play_done = 1;
            srv_reply(session, cseq,
                      "Session: 12345678;timeout=60\r\n"
                      "Range: npt=0.000-\r\n"
                      "RTP-Info: url=rtsp://127.0.0.1/live/test/trackID=0;seq=1;rtptime=0\r\n",
                      NULL);
            srv_send_rtp(session);
        } else {
            srv_reply(session, cseq, NULL, NULL);
        }

        g_req_len -= consumed;
        memmove(g_req, g_req + consumed, g_req_len + 1);
    }
}

static void server_on_error(zn_tcp_session *session, void *user)
{
    (void)session;
    (void)user;
}

static void client_on_ready(void *user)
{
    (void)user;
    g_ready = 1;
}

static void client_on_error(zn_err_t err, void *user)
{
    (void)user;
    g_err_code = (int)err;
    ++g_errors;
}

int main(void)
{
    zn_poller_pool_opts_t popts = {.size = 2,
                                   .prefer_current_thread = 0,
                                   .thread_priority = ZB_THREAD_PRIO_NORMAL};
    zn_tcp_session_ops_t sops = {server_on_recv, server_on_error, NULL};
    zn_tcp_server_opts_t sopts = {
        .host = "127.0.0.1",
        .port = 0,
        .backlog = 8,
        .session_ops = &sops,
        .manager_interval_sec = 0.02f,
    };
    zms_rtsp_client_opts copts;
    zn_poller_pool *pool;
    zn_tcp_server *srv;
    zms_rtsp_client *cli;
    char url[256];
    int i;
    int rc = 0;

    pool = zn_poller_pool_create(&popts);
    CHECK(pool != NULL);
    CHECK(zn_poller_pool_start(pool) == ZN_OK);

    sopts.poller_pool = pool;
    srv = zn_tcp_server_create(&sopts);
    CHECK(srv != NULL);
    CHECK(zn_tcp_server_start(srv) == ZN_OK);
    g_port = zn_tcp_server_port(srv);

    memset(&copts, 0, sizeof(copts));
    snprintf(url, sizeof(url), "rtsp://127.0.0.1:%u/live/test", (unsigned)g_port);
    copts.poller = zn_poller_pool_get(pool, 0);
    copts.url = url;
    copts.rtp_mode = ZMS_RTSP_RTP_TCP;
    copts.retry_count = -1;
    copts.reconnect_delay_ms = 2000;
    copts.media_timeout_ms = 1500;
    copts.keepalive_interval_ms = 300;
    copts.on_ready = client_on_ready;
    copts.on_error = client_on_error;
    cli = zms_rtsp_client_create(&copts);
    CHECK(cli != NULL);
    CHECK(zms_rtsp_client_play(cli) == ZN_OK);

    for (i = 0; i < 1200 && g_errors == 0; ++i) {
        zb_sleep_ms(5);
    }

    if (g_ready != 1) {
        fprintf(stderr, "client not ready (handshake failed)\n");
        rc = 1;
    }
    if (g_sdp_done != 1 || g_setup_done != 1 || g_play_done != 1) {
        fprintf(stderr, "handshake incomplete sdp=%d setup=%d play=%d\n", g_sdp_done,
                g_setup_done, g_play_done);
        rc = 1;
    }
    if (g_errors != 1 || g_err_code != (int)ZN_ERR_TIMEOUT) {
        fprintf(stderr, "media watchdog did not fire: errors=%d code=%d (want ZN_ERR_TIMEOUT=%d)\n",
                g_errors, g_err_code, (int)ZN_ERR_TIMEOUT);
        rc = 1;
    }
    if (g_keepalive < 1) {
        fprintf(stderr, "no signaling keepalive observed\n");
        rc = 1;
    }
    if (g_rtcp_rr < 1) {
        fprintf(stderr, "no RTCP RR keepalive observed\n");
        rc = 1;
    }

    zms_rtsp_client_stop(cli);
    zms_rtsp_client_destroy(cli);
    zn_tcp_server_stop(srv);
    zn_tcp_server_destroy(srv);
    zn_poller_pool_stop(pool);
    zn_poller_pool_destroy(pool);

    if (rc == 0) {
        printf("test_rtsp_client_watchdog: ok (cmd keepalive=%d, rtcp rr=%d)\n", g_keepalive,
               g_rtcp_rr);
    }
    return rc;
}
