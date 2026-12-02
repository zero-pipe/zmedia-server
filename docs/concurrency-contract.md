# 并发模型契约（对齐 ZLMediaKit EventPoller 模型）

> 见 `docs/stream-pipeline.md` §3「运行模型约定」。本文件把散落的约定固化为**强制条目**（C-xxx），
> 由三层门禁共同守护：静态扫描 `tests/check_poller_safety.py`、运行期断言 `zn_poller_assert_owner`
> （`-DZN_DEBUG_AFFINITY=ON`）、soak/churn 压测 `tests/flv_ws_soak.py`。
> 事实来源：`3rdpart/znet` 的 poller 实现、`src/core/gop/queue.c` 顶部并发契约注释、各 session 的
> `destroy_token` 模式。改并发相关代码前先读本文件。

## 总体模型

多 poller 事件循环（`zn_poller_pool`）+ 连接线程亲和（socket/session 绑定固定 poller）
+ 跨线程异步投递（`zn_poller_async` / `zn_poller_async_first`）+ 少量后台 IO 线程池。
无锁化局部状态为主，**不用大锁保护连接表/播放器状态**。

## C-1 线程种类与职责

| 线程 | 数量 | 职责 | 禁止 |
|---|---|---|---|
| poller 线程 | `poller_threads`（默认 2） | 所有 socket 事件、定时器、协议状态机、鉴权验签、webhook 通知、录制同步写 | 阻塞调用（见 C-5） |
| 后台 IO 线程池 | 固定少量 | VOD 文件、录制"关文件/fflush/fclose/rename" | 访问会话状态 / poller 独占数据 |
| 专用协议线程 | 仅协议库强制时（如 SRT） | 该协议收发 | 回调里直接改 zms 会话状态；须投递回 poller |

## C-2 线程亲和

- 一条 socket / session / source 一旦分配给某 poller，后续读写、超时、关闭清理**都在该 poller 线程**执行。
- 跨线程操作属主 poller 的对象，**只能** `zn_poller_async(io, fn, ctx, may_sync)` 回投，不得直接加锁访问。
- 调试期用 `zn_poller_assert_owner(p, what)` 断言（`ZN_DEBUG_AFFINITY` 下非属主线程即 abort）。

## C-3 生命周期

- 会话对象**只在其 poller 线程释放**；有未完成异步回调时不得释放。
- 销毁用 `destroy_token` 代际防护：投递的任务携带 token，执行时 token 不匹配直接丢弃（防 UAF）。
  参照 `src/session/rtmp/session.c`、`src/session/rtsp/rtsp_server.c`。
- 延迟销毁只有**一个归属者**；`free` 不在回调栈中间做，放到本轮事件循环末尾或引用计数归零时。
- 跨线程投递的 `user` 指针须在任务执行前保持有效（引用计数或代际校验），不得传栈上局部地址。

## C-4 GOP 队列边界

- 写者（推流入站）在自身 poller 持 `r->mu` 修改槽位；读者（各协议播放）分散在各自 poller，**不持锁**读，
  用 seqlock 保证自洽快照（见 `src/core/gop/queue.c` 顶部注释）。
- 被覆盖的 buf 进 retire 环延迟释放，宽限期 + 无读者临界区后才真正 unref。
- 跨 poller 的读者唤醒经 `zn_mpsc`（`wake_q`）投递，写端不得直接回调读者。

## C-5 poller 上禁阻塞

poller 线程回调内**禁止**：
- DNS：`getaddrinfo` / `gethostbyname`；
- 阻塞网络：阻塞 `connect` / `recv` / `send`；
- 睡眠/等待：`zb_sleep_ms` / `zn_sleep_ms` / `usleep` / `sleep` / `join`；
- 慢磁盘：`fopen` / `fclose` / `fflush` / `rename` / `stat` / `readdir` / `opendir`；
- 跨线程等锁。

延时用 `zn_poller_do_delay` / `zn_timer_*`。关闭文件等慢 IO 投递后台 IO 池。

**allow-list**（合法后台/专用线程，静态门禁豁免，需保留说明）：`webhook_client.c`、`dns_cache.c`、
`http_client.c`、`hls_io.c`、`egress/recorder/*`、`ops/server/zms_server.c`、`device/gb28181/gb_playback.c`、
`util/poller_drain.c`。

## C-6 单次回调设上限

- 单次 poller 回调处理的帧/连接数必须设上限，避免单会话饿死同 poller 其它会话
  （如 egress pump 的 `frame_budget`、HTTP flush 的 `for (i<24)`）。

## C-7 慢回调可观测（看门狗）

- 所有回调派发路径（fd 事件 / 异步任务 / 定时器）统一经过 `zn_poller_invoke_*` 包装器，
  单次耗时超过 `ZN_POLLER_SLOW_CALLBACK_MS`（默认 20ms，对齐 20ms manager tick）即：
  1. 更新 per-poller 的 `max_cb_ms` / `slow_cb_count`；
  2. 以 2 秒为最小间隔写 WARN 日志（防日志风暴）。
- `zn_poller_get_slow_stats()` 可在运行期读取计数；正常值应为 0 或个位数。
- 该观测覆盖 epoll / select / wepoll 三种后端，任何新增回调派发点必须走包装器，
  否则看门狗看不见该路径的卡顿（门禁 `test_poller_watchdog` 三条路径逐一注入验证）。

## 门禁

| 契约 | 门禁 | 位置 |
|---|---|---|
| C-5 | 静态扫描变更文件禁用调用（文件级 allow-list + 行内 `/* poller-safe: ... */`） | `tests/check_poller_safety.py`（CI tidiness job） |
| C-2 | 运行期亲和断言 `zn_poller_assert_owner`（Release 下也 abort，不受 NDEBUG 影响） | 已铺：HTTP `on_recv`/`on_manager`/`stream_flush`、RTSP `on_recv`/`on_manager`、RTMP `on_recv`/`on_manager`、egress pipeline 的 FLV/RTMP/RTP pump/pull 入口 |
| C-3/C-4 | soak/churn + ASan | `tests/flv_ws_soak.py`（接 ASan） |
| C-6/C-7 | 慢回调注入：fd/task/timer 三条派发路径均须被看门狗观测到 | `tests/test_poller_watchdog.c`（unit） |
| C-3/C-6 | 异常场景压测：慢消费者停读→恢复、SO_LINGER=0 RST 弱网、源重启大抖动；断言服务存活 + 正常消费者不被饿死 | `tests/flv_exception_soak.py`（integration，CI affinity job） |

### 亲和断言的构建与运行

- `-DZN_DEBUG_AFFINITY=ON` 编译 `znet` 时，断言生效（未绑定 poller 的对象传入 NULL 时空操作）。
- CI job `affinity`：Release + `ZN_DEBUG_AFFINITY=ON` 构建，跑单测 + `flv_ws_soak`；任何跨线程误调立即 abort。
- 新增"可能跑在 poller 的入口"时，同样在该入口顶部加 `zn_poller_assert_owner(poller, "名字")`，
  并确保生产路径里该对象确实绑定了属主 poller。
