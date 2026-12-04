/**
 * @file test_http_message_framer.c
 * @brief 回归：组帧器在“残留字节回拼”时不得破坏首字节。
 *
 * 历史缺陷：input() 处理完完整包后，把尾部半包从 remain 自身 clear+append
 * 回 remain；zn_byte_buf_clear() 会把 data[0] 写成 '\0'，于是 RTSP
 * interleaved 帧头 '$'(0x24) 被抹成 0，分帧永久失步，只能等缓存涨到上限
 * 溢出才重新对齐 —— 表现为拉流录像间歇断流几秒到十几秒。
 *
 * 本测试用自定义 on_search_tail 模拟 interleaved 分包：先喂完整包 + 半个包，
 * 再分两次补齐。修复前第二次小块读入会触发 offset==0 的自回拼，后续包全部
 * 无法派发；修复后三个包都应完整派发。
 */
#include "zms/protocol/http/message_framer.h"

#include <stdio.h>
#include <string.h>

static int g_dispatched;
static int g_bad_header;

static const char *interleaved_tail(const char *data, size_t len, void *user)
{
    (void)user;
    if (len > 0 && (unsigned char)data[0] == '$') {
        size_t total;

        if (len < 4) {
            return NULL;
        }
        total = 4 + (((size_t)(unsigned char)data[2] << 8) | (unsigned char)data[3]);
        return len < total ? NULL : data + total;
    }
    return zms_http_message_search_tail(data, len);
}

static intptr_t on_header(const char *header, size_t header_len, void *user)
{
    (void)user;
    if (header_len < 4 || (unsigned char)header[0] != '$') {
        g_bad_header++;
        return 0;
    }
    g_dispatched++;
    return 0;
}

static void on_content(const char *data, size_t len, void *user)
{
    (void)data;
    (void)len;
    (void)user;
}

static void make_pkt(unsigned char *buf, size_t plen, unsigned char fill)
{
    buf[0] = '$';
    buf[1] = 0;
    buf[2] = (unsigned char)(plen >> 8);
    buf[3] = (unsigned char)plen;
    memset(buf + 4, fill, plen);
}

int main(void)
{
    zms_http_message_framer_opts o;
    zms_http_message_framer *f;
    unsigned char p1[4 + 8];
    unsigned char p2[4 + 100];
    unsigned char p3[4 + 8];
    unsigned char chunk[256];
    int rc = 0;

    memset(&o, 0, sizeof(o));
    o.on_header = on_header;
    o.on_content = on_content;
    o.on_search_tail = interleaved_tail;
    o.max_cache_size = 256u * 1024u;
    f = zms_http_message_framer_create(&o);
    if (!f) {
        fprintf(stderr, "framer create failed\n");
        return 1;
    }

    make_pkt(p1, 8, 'A');
    make_pkt(p2, 100, 'B');
    make_pkt(p3, 8, 'C');

    /* 一次给：完整 P1 + P2 的前 30 字节（跨 chunk 的半包）。 */
    memcpy(chunk, p1, sizeof(p1));
    memcpy(chunk + sizeof(p1), p2, 30);
    zms_http_message_framer_input(f, chunk, sizeof(p1) + 30);
    if (g_dispatched != 1) {
        fprintf(stderr, "after call1 dispatched=%d, want 1\n", g_dispatched);
        rc = 1;
    }

    /* 再给 10 字节：P2 仍不完整，且残留从 remain 起始处回拼（缺陷触发点）。 */
    zms_http_message_framer_input(f, p2 + 30, 10);
    if (g_dispatched != 1) {
        fprintf(stderr, "after call2 dispatched=%d, want 1\n", g_dispatched);
        rc = 1;
    }

    /* 补齐 P2：首字节若被抹成 0，这里及后面的 P3 都不会派发。 */
    zms_http_message_framer_input(f, p2 + 40, sizeof(p2) - 40);
    if (g_dispatched != 2) {
        fprintf(stderr, "after call3 dispatched=%d, want 2 (frame header corrupted)\n",
                g_dispatched);
        rc = 1;
    }

    zms_http_message_framer_input(f, p3, sizeof(p3));
    if (g_dispatched != 3) {
        fprintf(stderr, "after call4 dispatched=%d, want 3 (framer lost sync)\n", g_dispatched);
        rc = 1;
    }
    if (g_bad_header != 0) {
        fprintf(stderr, "bad headers=%d, want 0\n", g_bad_header);
        rc = 1;
    }

    zms_http_message_framer_destroy(f);
    if (rc == 0) {
        printf("test_http_message_framer: ok (3 frames dispatched)\n");
    }
    return rc;
}
