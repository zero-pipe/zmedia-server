#ifndef ZN_POLLER_WATCHDOG_INTERNAL_H
#define ZN_POLLER_WATCHDOG_INTERNAL_H

#include "poller_internal.h"
#include "zn/poller/poller.h"

/* 回调耗时超过 poller.h 的 ZN_POLLER_SLOW_CALLBACK_MS 即告警。 */
void zn_poller_watchdog_init(zn_poller *p);
void zn_poller_watchdog_fini(zn_poller *p);

/* 统一经过这三个包装器派发回调，所有 poller 后端都能看见慢调用。 */
void zn_poller_invoke_cb(zn_poller *p, int fd, unsigned events, zn_poller_cb cb, void *user);
void zn_poller_invoke_task(zn_poller *p, zn_poller_task_fn fn, void *user);
uint64_t zn_poller_invoke_timer(zn_poller *p, zn_poller_delay_cb cb, void *user);

#endif /* ZN_POLLER_WATCHDOG_INTERNAL_H */
