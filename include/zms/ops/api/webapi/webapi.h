/**
 * @file webapi.h
 * @brief Web API。
 */
#ifndef ZMS_OPS_API_WEBAPI_WEBAPI_H
#define ZMS_OPS_API_WEBAPI_WEBAPI_H

/**
 * HTTP REST API。
 */
#include "zms/zms_export.h"
#include "zn/zn_errno.h"
#include "zn/net/tcp_server.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 对齐 server/WebApi.h ApiErr */
typedef enum zms_api_err {
    ZMS_API_SUCCESS = 0,
    ZMS_API_OTHER_FAILED = -1,
    ZMS_API_AUTH_FAILED = -100,
    ZMS_API_INVALID_ARGS = -300,
    ZMS_API_NOT_FOUND = -500,
} zms_api_err;

typedef struct zms_config zms_config;

typedef struct zms_web_api_opts {
    const char *api_secret;
    zn_poller *poller;
    zn_poller_pool *poller_pool;
    const zms_config *cfg;
} zms_web_api_opts;

/**
 * 处理 /index/api/* 请求。
 * @param method GET/POST
 * @param path_with_query 含 query 的 path，如 /index/api/media/list?app=live
 * @return 写入 body 的字节数；*http_status 为 HTTP 状态码
 */
ZMS_API size_t zms_web_api_handle(zn_tcp_session *tcp, const char *method,
                                  const char *path_with_query, const zms_web_api_opts *opts,
                                  int *http_status, char *body, size_t body_cap);

/**
 * 宿主（云存储节点）自定义 API 分派：在鉴权通过之后、内置路由之前调用。
 * @param fn 回调；返回 >0 表示已写响应（body/http_status），zms 直接返回；
 *           返回 0 表示未处理，继续内置路由。回调运行在 HTTP session 的 poller 线程。
 */
typedef size_t (*zms_web_api_host_dispatch_fn)(void *user, const char *method, const char *path,
                                                const char *query, int *http_status, char *body,
                                                size_t body_cap);
ZMS_API void zms_web_api_set_host_dispatch(zms_web_api_host_dispatch_fn fn, void *user);

/** 记录单调时钟启动时间，供 health/statistic 计算 uptime（服务启动时调用一次）。 */
ZMS_API void zms_web_api_note_boot(void);

#ifdef __cplusplus
}
#endif

#endif /* ZMS_OPS_API_WEBAPI_WEBAPI_H */
