/**
 * @file rtcp.h
 * @brief RTCP SR/RR/复合包编解码。
 */
#ifndef ZMS_MEDIA_WIRE_RTCP_H
#define ZMS_MEDIA_WIRE_RTCP_H

#include "zms/zms_export.h"
#include "zn/zn_errno.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct zms_rtcp_sr {
    uint32_t ssrc;
    uint32_t ntp_sec;
    uint32_t ntp_frac;
    uint32_t rtp_ts;
    uint32_t packet_count;
    uint32_t octet_count;
} zms_rtcp_sr;

typedef struct zms_rtcp_rr {
    uint32_t ssrc;
    uint32_t fraction_lost;
    uint32_t cumulative_lost;
    uint32_t highest_seq;
    uint32_t jitter;
    uint32_t lsr;
    uint32_t dlsr;
} zms_rtcp_rr;

/**
 * 解析一个 RTCP SR 包（需 >=28 字节，版本 2、PT=200）。
 * @return ZN_OK 成功；长度不足或类型不符返回 INVALID。
 */
ZMS_API zn_err_t zms_rtcp_parse_sr(const uint8_t *data, size_t len, zms_rtcp_sr *out);
/**
 * 解析一个 RTCP RR 包（需 >=32 字节，PT=201）。
 * @param out fraction_lost/highest_seq/jitter 字段在长度足够时填充
 * @return ZN_OK 成功；长度不足或类型不符返回 INVALID。
 */
ZMS_API zn_err_t zms_rtcp_parse_rr(const uint8_t *data, size_t len, zms_rtcp_rr *out);
/**
 * 构造 28 字节 RTCP SR 包（单发送者报告）。
 * @return 写入字节数（28）；out 为空或 cap<28 返回 0。
 */
ZMS_API size_t zms_rtcp_build_sr(uint8_t *out, size_t cap, uint32_t ssrc, uint32_t ntp_sec,
                                 uint32_t ntp_frac, uint32_t rtp_ts, uint32_t packet_count,
                                 uint32_t octet_count);
/**
 * 构造 32 字节 RTCP RR 包（单接收报告，lsr/dlsr 置零）。
 * @return 写入字节数（32）；out 为空或 cap<32 返回 0。
 */
ZMS_API size_t zms_rtcp_build_rr(uint8_t *out, size_t cap, uint32_t ssrc, uint32_t sender_ssrc,
                                 uint32_t fraction_lost, uint32_t highest_seq, uint32_t jitter);

/**
 * 构造带完整接收统计的 32 字节 RTCP RR（RFC 3550 6.4.1 报告块）。
 * 与 zms_rtcp_build_rr 相比补齐了 cumulative_lost / lsr / dlsr：
 * GB28181 摄像机常以「有没有收到 RR」判断平台是否仍在接收，缺字段会因为
 * 报表被视为无效而反复 BYE。
 * @param fraction_lost 自上次报告以来丢失比例（0-255，255=100%）
 * @param cumulative_lost 累计丢失包数
 * @param highest_seq 收到的最大扩展序号（低 16 位有效）
 * @param jitter RTP 时间戳单位的抖动估计
 * @param lsr 最近一次收到 SR 的 NTP 中间 32 位；未收到过传 0
 * @param dlsr 距收到该 SR 的延迟，单位 1/65536 秒；未收到过传 0
 * @return 写入字节数（32）；out 为空或 cap<32 返回 0。
 */
ZMS_API size_t zms_rtcp_build_rr_ex(uint8_t *out, size_t cap, uint32_t ssrc, uint32_t sender_ssrc,
                                    uint32_t fraction_lost, uint32_t cumulative_lost,
                                    uint32_t highest_seq, uint32_t jitter, uint32_t lsr,
                                    uint32_t dlsr);

#ifdef __cplusplus
}
#endif

#endif /* ZMS_MEDIA_WIRE_RTCP_H */
