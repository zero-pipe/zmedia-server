#ifndef ZMS_SRC_BRIDGE_ZM_PS_MUXER_H
#define ZMS_SRC_BRIDGE_ZM_PS_MUXER_H

/**
 * @file zm_ps_muxer.h
 * @brief MPEG-PS 打包桥（libmpeg ps_muxer → 同步回调）。
 *
 * GB28181 设备端把 gop_queue 里的 ES 打成 PS，再交给 RTP 打包。
 * 本文件是唯一允许包含裸 mpeg-ps.h 的地方（bridge 边界）。
 */
#include "zms/sdk/ps.h"
#include <stddef.h>
#include <stdint.h>

/* 公共声明见 zms/sdk/ps.h；本头保留历史包含路径。 */

#endif /* ZMS_SRC_BRIDGE_ZM_PS_MUXER_H */
