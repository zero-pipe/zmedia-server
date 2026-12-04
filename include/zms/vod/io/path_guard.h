/**
 * @file path_guard.h
 * @brief VOD/下载文件路径安全校验（防止越出点播根目录）。
 */
#ifndef ZMS_VOD_IO_PATH_GUARD_H
#define ZMS_VOD_IO_PATH_GUARD_H

#include "zms/zms_export.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 校验路径是否落在 VOD/下载允许的根目录下（拒绝 ".." 段，规范化后前缀匹配，
 * 绝对路径按解析后的真实路径比较）。允许 ./www 与 VOD 配置的 root。
 * @return 1=允许，0=拒绝
 */
ZMS_API int zms_vod_path_under_root(const char *file_path);

#ifdef __cplusplus
}
#endif

#endif /* ZMS_VOD_IO_PATH_GUARD_H */
