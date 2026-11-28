/**
 * @file test_rtcp_report.c
 * @brief RTCP RR 构造/解析往返（GB28181 保活报告块）。
 *
 * 回归点：zms_rtcp_parse_rr 曾把 fraction_lost 当整字读、后续字段整体错位
 * 一个字，导致解析出来的丢包/抖动/LSR 都是别的字段的值；RR 构造也曾缺失
 * cumulative_lost / lsr / dlsr，部分摄像机据此认为平台没有在接收。
 */
#include "zms/media/wire/rtcp.h"

#include <stdio.h>
#include <string.h>

static int g_failures;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                        \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void test_rr_layout(void)
{
    uint8_t pkt[64];
    size_t n;

    /* fraction=32(12.5%), cumulative=1000, highest=65535(回绕前最大), jitter=480,
     * lsr/dlsr 为典型非零值 */
    n = zms_rtcp_build_rr_ex(pkt, sizeof(pkt), 0x11223344u, 0x55667788u, 32, 1000, 65535, 480,
                             0xaabbccddu, 0x11223344u);
    CHECK(n == 32);
    CHECK(pkt[0] == 0x81); /* V=2, RC=1 */
    CHECK(pkt[1] == 201);  /* RR */
    CHECK(((pkt[2] << 8) | pkt[3]) == 7);
    CHECK(be32(pkt + 4) == 0x11223344u);
    CHECK(be32(pkt + 8) == 0x55667788u);
    CHECK(pkt[12] == 32);
    CHECK(be32(pkt + 12) == 0x200003e8u);
    CHECK(be32(pkt + 16) == 65535u);
    CHECK(be32(pkt + 20) == 480u);
    CHECK(be32(pkt + 24) == 0xaabbccddu);
    CHECK(be32(pkt + 28) == 0x11223344u);
}

static void test_rr_roundtrip(void)
{
    uint8_t pkt[64];
    zms_rtcp_rr rr;
    size_t n;

    n = zms_rtcp_build_rr_ex(pkt, sizeof(pkt), 0x01020304u, 0x05060708u, 200, 70000, 4242,
                             1234, 0xdeadbeefu, 0x00010000u);
    CHECK(n == 32);
    memset(&rr, 0, sizeof(rr));
    CHECK(zms_rtcp_parse_rr(pkt, n, &rr) == ZN_OK);
    CHECK(rr.ssrc == 0x01020304u);
    CHECK(rr.fraction_lost == 200);
    CHECK(rr.cumulative_lost == 70000u);
    CHECK(rr.highest_seq == 4242u);
    CHECK(rr.jitter == 1234u);
    CHECK(rr.lsr == 0xdeadbeefu);
    CHECK(rr.dlsr == 0x00010000u);
}

static void test_rr_legacy_builder(void)
{
    uint8_t pkt[64];
    zms_rtcp_rr rr;
    size_t n;

    n = zms_rtcp_build_rr(pkt, sizeof(pkt), 0x0a0b0c0du, 0x01010101u, 0, 100, 0);
    CHECK(n == 32);
    memset(&rr, 0, sizeof(rr));
    CHECK(zms_rtcp_parse_rr(pkt, n, &rr) == ZN_OK);
    CHECK(rr.cumulative_lost == 0);
    CHECK(rr.lsr == 0);
    CHECK(rr.dlsr == 0);
}

static void test_rejects(void)
{
    uint8_t pkt[64];
    zms_rtcp_rr rr;

    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 0x81;
    pkt[1] = 200; /* SR，不是 RR */
    CHECK(zms_rtcp_parse_rr(pkt, 32, &rr) == ZN_ERR_INVALID);
    pkt[1] = 201;
    CHECK(zms_rtcp_parse_rr(pkt, 31, &rr) == ZN_ERR_INVALID);
    CHECK(zms_rtcp_build_rr_ex(pkt, 31, 0, 0, 0, 0, 0, 0, 0, 0) == 0);
}

static void test_sr_roundtrip(void)
{
    uint8_t pkt[64];
    zms_rtcp_sr sr;
    size_t n;

    n = zms_rtcp_build_sr(pkt, sizeof(pkt), 0x12345678u, 0x0000000au, 0x80000000u, 90000u, 30,
                          3000);
    CHECK(n == 28);
    memset(&sr, 0, sizeof(sr));
    CHECK(zms_rtcp_parse_sr(pkt, n, &sr) == ZN_OK);
    CHECK(sr.ssrc == 0x12345678u);
    CHECK(sr.ntp_sec == 0x0000000au);
    CHECK(sr.ntp_frac == 0x80000000u);
    CHECK(sr.packet_count == 30u);
    CHECK(sr.octet_count == 3000u);
}

int main(void)
{
    test_rr_layout();
    test_rr_roundtrip();
    test_rr_legacy_builder();
    test_rejects();
    test_sr_roundtrip();
    if (g_failures) {
        fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    printf("test_rtcp_report: OK\n");
    return 0;
}
