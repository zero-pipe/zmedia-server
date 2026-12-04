/**
 * @file test_poller_watchdog.c
 * @brief Goal 4：poller 单次回调耗时看门狗门禁。
 *
 * 覆盖三条派发路径：fd 事件、异步任务、定时器。任一路径上的慢回调都必须被
 * 观测到（max_cb_ms 与 slow_cb_count 上升），否则说明该后端的 dispatch 绕过了
 * zn_poller_invoke_* 包装器 —— 这正是「某 poller 被慢回调卡住但看不见」的缺陷。
 */
#include "zn/poller/poller.h"
#include "zn/util/timer.h"
#include "zn/platform.h"
#include "zb/os/thread.h"
#include "zb/os/sync.h"

#include <stdio.h>

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "check failed: %s (%s:%d)\n", #cond, __FILE__, __LINE__);              \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

static volatile int g_slow_fired;

static void slow_cb(int fd, unsigned events, void *user)
{
    (void)fd; (void)events; (void)user;
    ++g_slow_fired;
    zn_sleep_ms(ZN_POLLER_SLOW_CALLBACK_MS + 15u); /* poller-safe: 故意制造慢回调以验证看门狗 */
}

static void slow_task(void *user)
{
    (void)user;
    ++g_slow_fired;
    zn_sleep_ms(ZN_POLLER_SLOW_CALLBACK_MS + 15u); /* poller-safe: 故意制造慢任务以验证看门狗 */
}

static uint64_t slow_timer(void *user)
{
    (void)user;
    ++g_slow_fired;
    zn_sleep_ms(ZN_POLLER_SLOW_CALLBACK_MS + 15u); /* poller-safe: 故意制造慢定时器以验证看门狗 */
    return 0;
}

static volatile int g_stop;
static void poller_main(void *user)
{
    zn_poller_run((zn_poller *)user, &g_stop);
}

int main(void)
{
    zn_poller *p = zn_poller_create();
    CHECK(p != NULL);

    /* 1) fd 事件路径：把 wake pipe 读端注册为慢回调，唤醒后单次 poll 触发。 */
    int wake_fd = zn_poller_wake_read_fd(p);
    CHECK(wake_fd >= 0);
    CHECK(zn_poller_add(p, wake_fd, ZN_POLL_IN, slow_cb, NULL) == ZN_OK);
    CHECK(zn_poller_wake(p) == ZN_OK);
    CHECK(zn_poller_poll(p, 100) > 0);
    CHECK(g_slow_fired == 1);
    zn_poller_slow_stats st = zn_poller_get_slow_stats(p);
    CHECK(st.slow_cb_count >= 1);
    CHECK(st.max_cb_ms >= ZN_POLLER_SLOW_CALLBACK_MS);
    printf("watchdog fd: max=%llums count=%llu\n",
           (unsigned long long)st.max_cb_ms, (unsigned long long)st.slow_cb_count);
    zn_poller_del(p, wake_fd);

    /* 2) 异步任务路径：process_pending 直接排空任务队列。 */
    CHECK(zn_poller_async(p, slow_task, NULL, 0) == ZN_OK);
    zn_poller_process_pending(p);
    CHECK(g_slow_fired == 2);
    st = zn_poller_get_slow_stats(p);
    CHECK(st.slow_cb_count >= 2);

    /* 3) 定时器路径：在独立 poller 线程上触发并等到完成。 */
    zn_poller_timer *t = zn_poller_do_delay(p, 5, slow_timer, NULL);
    CHECK(t != NULL);
    zb_thread *th = zb_thread_create(poller_main, p);
    CHECK(th != NULL);
    int waited_ms = 0;
    while (g_slow_fired < 3 && waited_ms < 3000) {
        zn_sleep_ms(5); /* poller-safe: 测试主线程轮询，不是 poller 回调 */
        waited_ms += 5;
    }
    g_stop = 1;
    zn_poller_wake(p);
    CHECK(zb_thread_join(th) == ZB_OK); /* poller-safe: 测试主线程 join poller 线程，非回调内 */
    zb_thread_destroy(th);
    CHECK(g_slow_fired == 3);
    st = zn_poller_get_slow_stats(p);
    CHECK(st.slow_cb_count >= 3);
    CHECK(st.max_cb_ms >= ZN_POLLER_SLOW_CALLBACK_MS);
    printf("watchdog task+timer: max=%llums count=%llu\n",
           (unsigned long long)st.max_cb_ms, (unsigned long long)st.slow_cb_count);

    zn_poller_destroy(p);
    printf("test_poller_watchdog: OK\n");
    return 0;
}
