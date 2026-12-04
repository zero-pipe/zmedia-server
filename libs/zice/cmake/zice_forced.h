#ifndef ZMS_ZICE_FORCED_H
#define ZMS_ZICE_FORCED_H

/*
 * zice 的 Win32 兼容垫片（MSVC 下经 /FI 强制包含到每个 zice 源文件）。
 *
 * zice 声称跨平台，但它的源码在 Windows 上有两个短板，需要这个垫片兜住：
 *   1) 用到 assert 却未统一包含 <assert.h>；
 *   2) 未处理 winsock2.h 与 windows.h 的顺序（老 winsock.h 先被拉入时
 *      winsock2.h 会重复定义），这里统一 WIN32_LEAN_AND_MEAN + 先引 winsock2。
 * 这是 zice 自身应当解决的问题，垫片随 zice 一起维护（放在 libs/zice/cmake/），
 * 不再由 zmedia-server 顶层 cmake/ 兜底。
 */
#include <assert.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#endif /* ZMS_ZICE_FORCED_H */
