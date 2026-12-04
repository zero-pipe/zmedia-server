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

## C-8 对象生命周期：单写者注销 + 打开权串行化（VOD 源）

点播源按 `(vhost,app,stream)` 复用同一节点，HTTP playback / RTSP DESCRIBE / RTMP play
可能**同时**解析到同一路并各自去开文件。节点只有一个，谁负责 `free` 必须唯一。
参照 `src/core/stream/hub.c` 的 `vod_opening` / `zms_media_source_vod_begin_open` 与
`src/vod/io/source.c` 的打开流程。

- **打开权原子获取**：查找 / 建节点 / “已有 reader” / “别人正在打开”四个判断必须在
  `g_registry_mtx` 内一次完成（`zms_media_source_vod_begin_open`）。禁止“先 register 再自己
  加锁判断”——中间对方可能已注销并 `free`，拿到的是野指针。
- **单一注销者**：`ZMS_VOD_OPEN_OK` 的持有者是该节点唯一引用，只有它有资格
  `zms_media_source_unregister_vod_opened`（清 `vod_opening` + 释放同锁完成）。
  其余线程只走 `HAS_READER`（复用）或 `BUSY`（让出）。
- **注销幂等防二次 free**：所有 unregister 入口先用 `source_node_registered(s)`（只做指针
  比较，不解引用）判定句柄是否仍在表内；不在表内直接返回。同一文件两路同时打开、双双失败
  时，旧代码在这里 `free` 两次 → `0xc0000005`。
- **延迟回收只有一个触发点**：`reader_count > 0 || vod_play_lane_ref > 0` 时 `unregister/stop`
  一律推迟，绝不在读者/lane 还在用时 `destroy buffer + free`；最终回收交给 reader 计数归零后的
  `none_reader`（在 media poller 上执行）。
- `reader_count` / `vod_play_lane_ref` 的增减**全部在 `g_registry_mtx` 内**（`event.c`、
  `play_lane.c`），通知回调在锁外做（`notify_reader_changed`），持锁调回调视为违约。

## C-9 定时器停止 ≠ 等待在途回调

`zn_timer_stop` / `zn_poller_timer_cancel` 的语义是**“不再重挂 + 标记取消”**：跨线程调用时
只是把 cancel 任务投递回 poller（引用计数保护对象不悬空），**不会等待正在执行的那一轮回调
（如 `mp4_tick → mp4_pump`）结束**。因此：

- 在**非属主线程**释放/重置定时器回调会碰到的对象（reader / fifo / demux），或改其归属 poller
  之前，必须先在属主 poller 上**加屏障**，确认在途回调已退出（参照
  `file_reader.c:reader_wait_poller_idle` 与 `play_lane.c:vod_lane_destroy` 的 `zn_poller_async(...,1)`）。
  屏障与定时器回调在同一线程串行，屏障返回即回调那一轮已结束。
- **同线程**（`zn_poller_is_current_thread`）可直做：当前线程就是属主，回调不可能与自身并发。
- 销毁优先“投递回属主 poller 执行”（`zn_poller_async(poller, destroy, ctx, /*may_sync=*/1)`），
  而不是“跨线程 stop 后自旋等”。这样同线程时同步执行、跨线程时整段销毁串行化。
- 顺序纪律：**先停定时器、再加屏障、后释放**；起定时器要在**预填/初始化完成之后**，否则 poller
  可能在初始化进行中就并发进入回调（两线程同改 demux → `0xc0000374` 堆损坏）。

## C-10 禁止用 sleep 自旋在 poller 上等跨线程结果（C-5 的强化）

C-5 已禁 `zn_sleep_ms`。本契约进一步明确：**凡“提交到别的线程执行、再等它完成”的同步语义，
都不得用 `zn_sleep_ms` 自旋实现**：

- **首选**是“投递 + 续延（continuation）”：把“结果就绪后要做的下一步”作为回调投递回发起方
  poller，中间不占线程、不阻塞事件循环。
- **确需同步返回**（老接口形态）的**有界控制面等待**，唯一许可的原语是 `zb_sem_timedwait`
  （`zb_sem_create` 初值 0 → 投递任务 → 任务里 `zb_sem_post` → 等待方 `timedwait`），
  与 znet 自身 `zn_poller_del_sync` 完全同款。**禁止手写 `while(!flag) zn_sleep_ms(1)` 轮询**：
  轮询既占 CPU 又被门禁 C-5 拦截。等待必须有上限，超时释放语义要防悬空（任务可能仍在队列，
  宁可泄漏闸门对象也不 free 其栈/堆地址）。
- 若某个同步等待确实会落在 poller 上，应显式标注这是**有界控制面阻塞**（当前：VOD 打开/seek/
  关 reader 的屏障，见 C-8/C-9），并把彻底消除它的方向记为“迁到 IO 线程池 + 续延”
  （参考 RTMP 已用的 `zms_vod_thread_pool_run`：阻塞 open 在 IO 池、结果 `on_io` 回 poller）。

### 已偿还的债（实现基线，勿回退）

`file_reader.c`（`reader_wait_poller_idle`、`mp4_seek_task`）与 `source.c`（打开 BUSY 等待）
曾用 `zn_sleep_ms(1/2)` 自旋，现已全部改为 `zb_sem_timedwait` 有界等待；BUSY 等待由
`zms_media_source_vod_open_signal/_wait`（hub.c 内全局 `zb_sem`）事件驱动唤醒，失败/成功收尾
都会 post。这三处文件与 `hub.c` 均不得再出现 `zn_sleep_ms`（门禁 `check_poller_safety.py --diff`）。

## C-11 VOD 缓冲背压与 seek 代次

- 写满（`write_seq - consumed_seq >= cap`）时 `zms_vod_buffer_write` **返回 `ZN_ERR_BUFFER_TOO_SMALL`**，
  由写者（demux 线程）按背压丢/等，**不得覆盖尚未被最慢 reader 读到的槽**。旧实现在写末尾按
  `oldest` 主动清槽，会删掉慢 reader 的帧（回放丢帧/停顿），已移除；槽真正被复用时的
  `slot_clear` 自会回收。
- `zms_vod_buffer_reset`（seek 触发）让整个 fifo 归零并 `++generation`；挂在旧游标上的 reader
  在下一次 `peek/advance/seek/lag` 时发现代次不符，`vod_buffer_reader_realign_locked` 把游标对齐到
  当前窗口最旧处。避免 seek 后旧会话 `read_seq` 指向空洞、`lag 满 + peek_fail` 刷屏、画面不动。
- `zms_vod_buffer_reader_lag` 现持 `fifo->mtx` 读取（与 realign 一致），返回值是自洽快照。

## C-12 组帧器残留回拼不得破坏首字节

`zms_http_message_framer_input` 处理完完整包后要把尾部半包留到下一轮。回拼路径里 `ptr` 可能
就指向 `remain` 自身：此时**必须 `zn_byte_buf_erase_front` 原地前移，禁止 `clear + append`**——
`clear` 会把 `data[0]` 写成 `'\0'`，随后又从同一块内存把头拷回开头（`off==0` 时是原地 memmove），
RTSP interleaved 的 `'$'(0x24)` 首字节被抹成 0，分帧永久失步（录像间歇断流数秒）。见
`tests/test_http_message_framer.c`。RTP 模式下残留超过 `ZMS_RTSP_RESYNC_BYTES`(64KB) 仍找不到帧界，
splitter 主动跳到下一个 `'$'` 重新对齐（`src/protocol/rtsp/splitter.c`）。

## 门禁

| 契约 | 门禁 | 位置 |
|---|---|---|
| C-5 | 静态扫描变更文件禁用调用（文件级 allow-list + 行内 `/* poller-safe: ... */`） | `tests/check_poller_safety.py`（CI tidiness job） |
| C-2 | 运行期亲和断言 `zn_poller_assert_owner`（Release 下也 abort，不受 NDEBUG 影响） | 已铺：HTTP `on_recv`/`on_manager`/`stream_flush`、RTSP `on_recv`/`on_manager`、RTMP `on_recv`/`on_manager`、egress pipeline 的 FLV/RTMP/RTP pump/pull 入口 |
| C-3/C-4 | soak/churn + ASan | `tests/flv_ws_soak.py`（接 ASan） |
| C-6/C-7 | 慢回调注入：fd/task/timer 三条派发路径均须被看门狗观测到 | `tests/test_poller_watchdog.c`（unit） |
| C-3/C-6 | 异常场景压测：慢消费者停读→恢复、SO_LINGER=0 RST 弱网、源重启大抖动；断言服务存活 + 正常消费者不被饿死 | `tests/flv_exception_soak.py`（integration，CI affinity job） |
| C-8 | VOD 打开串行化 + 单写者注销：并发双开同文件不崩溃、只 free 一次 | 代码评审必查（`hub.c` `source_node_registered` / `source.c` `vod_begin_open`）；soak 偶发复现 `0xc0000005` 即为回归 |
| C-9 | 跨线程销毁/seek 前在属主 poller 加屏障；定时器先停后放 | 评审必查 `reader_wait_poller_idle` / `vod_lane_destroy` / `mp4_bind_poller` 顺序 |
| C-10 | `check_poller_safety.py --diff` 对 `zn_sleep_ms` 等返回 1；跨线程等待只能用 `zb_sem_timedwait`（同 `zn_poller_del_sync`），禁止自旋轮询 | `tests/check_poller_safety.py`（CI tidiness job） |
| C-11/C-12 | 缓冲背压不覆盖未读槽、seek 代次对齐、组帧器首字节不被抹 | `tests/test_http_message_framer.c`（unit）；VOD 回放不丢帧为验收口径 |

### 亲和断言的构建与运行

- `-DZN_DEBUG_AFFINITY=ON` 编译 `znet` 时，断言生效（未绑定 poller 的对象传入 NULL 时空操作）。
- CI job `affinity`：Release + `ZN_DEBUG_AFFINITY=ON` 构建，跑单测 + `flv_ws_soak`；任何跨线程误调立即 abort。
- 新增"可能跑在 poller 的入口"时，同样在该入口顶部加 `zn_poller_assert_owner(poller, "名字")`，
  并确保生产路径里该对象确实绑定了属主 poller。
