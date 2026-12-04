#include "poller_watchdog_internal.h"
#include "zn/platform.h"
#include "zn/util/log.h"
#include <string.h>

/* 观测 wrapper：所有 poller 后端（fd 事件 / 异步任务 / 定时器）共用，
 * 单一实现保证「慢回调」在任何后端都可见。计数走 load.mtx，不额外加锁。 */
static void note_duration(zn_poller *p, uint64_t elapsed_ms, const char *kind)
{
    if (!p || !p->load.mtx || elapsed_ms < ZN_POLLER_SLOW_CALLBACK_MS)
        return;

    int warn = 0;
    zb_mutex_lock(p->load.mtx);
    if (elapsed_ms > p->load.max_cb_ms)
        p->load.max_cb_ms = elapsed_ms;
    ++p->load.slow_cb_count;
    uint64_t now = zn_monotonic_ms();
    if (now - p->load.last_warn_ms >= 2000u) {
        p->load.last_warn_ms = now;
        warn = 1;
    }
    zb_mutex_unlock(p->load.mtx);

    if (warn)
        zn_warn("poller slow callback: poller=%p %s took %llums (threshold %dms)",
                (void *)p, kind ? kind : "?", (unsigned long long)elapsed_ms,
                ZN_POLLER_SLOW_CALLBACK_MS);
}

void zn_poller_invoke_cb(zn_poller *p, int fd, unsigned events, zn_poller_cb cb, void *user)
{
    uint64_t t0 = zn_monotonic_ms();
    cb(fd, events, user);
    note_duration(p, zn_monotonic_ms() - t0, "fd");
}

void zn_poller_invoke_task(zn_poller *p, zn_poller_task_fn fn, void *user)
{
    if (!fn)
        return;
    uint64_t t0 = zn_monotonic_ms();
    fn(user);
    note_duration(p, zn_monotonic_ms() - t0, "task");
}

uint64_t zn_poller_invoke_timer(zn_poller *p, zn_poller_delay_cb cb, void *user)
{
    uint64_t t0 = zn_monotonic_ms();
    uint64_t next = cb ? cb(user) : 0;
    note_duration(p, zn_monotonic_ms() - t0, "timer");
    return next;
}

void zn_poller_watchdog_init(zn_poller *p)
{
    if (!p)
        return;
    p->load.max_cb_ms = 0;
    p->load.slow_cb_count = 0;
    p->load.last_warn_ms = 0;
}

void zn_poller_watchdog_fini(zn_poller *p)
{
    (void)p; /* 计数器跟随 zn_poller 生命周期，无需单独释放 */
}

zn_poller_slow_stats zn_poller_get_slow_stats(zn_poller *p)
{
    zn_poller_slow_stats out = {0, 0};
    if (!p || !p->load.mtx)
        return out;
    zb_mutex_lock(p->load.mtx);
    out.max_cb_ms = p->load.max_cb_ms;
    out.slow_cb_count = p->load.slow_cb_count;
    zb_mutex_unlock(p->load.mtx);
    return out;
}
