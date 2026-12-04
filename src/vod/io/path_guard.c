/**
 * @file path_guard.c
 * @brief VOD/下载文件路径安全校验。
 */
#include "zms/vod/io/path_guard.h"

#include "zms/vod/io/source.h"

#include <stdlib.h>
#include <string.h>

#define ZMS_VOD_PATH_MAX 768

static void path_norm_slashes(char *p)
{
    if (!p) {
        return;
    }
    for (; *p; ++p) {
        if (*p == '\\') {
            *p = '/';
        }
    }
}

static int path_has_dotdot(const char *p)
{
    const char *s;

    if (!p) {
        return 1;
    }
    for (s = p; *s; ++s) {
        if (s[0] == '.' && s[1] == '.' && (s == p || s[-1] == '/' || s[-1] == '\\') &&
            (s[2] == '\0' || s[2] == '/' || s[2] == '\\')) {
            return 1;
        }
    }
    return 0;
}

static int path_abs_under(const char *path, const char *root)
{
#if defined(_WIN32)
    char *ap = _fullpath(NULL, path, 0);
    char *ar = _fullpath(NULL, root, 0);
    int ok = 0;

    if (ap && ar) {
        size_t rl;

        path_norm_slashes(ap);
        path_norm_slashes(ar);
        rl = strlen(ar);
        while (rl > 0 && ar[rl - 1] == '/') {
            ar[--rl] = '\0';
        }
        if (rl > 0 && _strnicmp(ap, ar, rl) == 0 && (ap[rl] == '\0' || ap[rl] == '/')) {
            ok = 1;
        }
    }
    free(ap);
    free(ar);
    return ok;
#else
    char ap[4096];
    char ar[4096];
    size_t rl;

    if (!realpath(path, ap) || !realpath(root, ar)) {
        return 0;
    }
    rl = strlen(ar);
    while (rl > 0 && ar[rl - 1] == '/') {
        ar[--rl] = '\0';
    }
    return rl > 0 && strncmp(ap, ar, rl) == 0 && (ap[rl] == '\0' || ap[rl] == '/');
#endif
}

int zms_vod_path_under_root(const char *file_path)
{
    const zms_vod_config *vod = zms_vod_config_get();
    char root[ZMS_VOD_PATH_MAX];
    char www_root[ZMS_VOD_PATH_MAX];
    char path[ZMS_VOD_PATH_MAX];
    size_t root_len;

    if (!file_path || !file_path[0] || path_has_dotdot(file_path)) {
        return 0;
    }
    strncpy(path, file_path, sizeof(path) - 1);
    path[sizeof(path) - 1] = '\0';
    path_norm_slashes(path);

    strncpy(root, vod && vod->record_root[0] ? vod->record_root : "./www", sizeof(root) - 1);
    root[sizeof(root) - 1] = '\0';
    path_norm_slashes(root);
    while (root[0] && (root[strlen(root) - 1] == '/' || root[strlen(root) - 1] == '\\')) {
        root[strlen(root) - 1] = '\0';
    }
    root_len = strlen(root);
    if (root_len > 0 && strncmp(path, root, root_len) == 0 &&
        (path[root_len] == '\0' || path[root_len] == '/')) {
        return 1;
    }

    /* 兼容历史默认点播目录 ./www（含 ./www/vod、./www/record）。 */
    strncpy(www_root, "./www", sizeof(www_root) - 1);
    www_root[sizeof(www_root) - 1] = '\0';
    root_len = strlen(www_root);
    if (strncmp(path, www_root, root_len) == 0 &&
        (path[root_len] == '\0' || path[root_len] == '/')) {
        return 1;
    }

    if (path[0] == '/' || (path[0] && path[1] == ':')) {
        if (path_abs_under(path, vod && vod->record_root[0] ? vod->record_root : "./www")) {
            return 1;
        }
        if (path_abs_under(path, "./www")) {
            return 1;
        }
    }
    return 0;
}
