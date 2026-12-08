# L1 Core Runtime · 托管工作线程

当调用方需要让任务在独立线程执行时，可以创建 `meili::runtime::LoopThread`。构造函数启动一条线程并在其中运行一个 `EventLoop`。执行线程、队列和异常传播都归该实例管理。公共头文件为 `core_runtime/loop_thread.hpp`，CMake 目标为 `core_runtime`。

| 操作 | 调用方可观察的行为 |
|---|---|
| `LoopThread{capacity}` | 容量必须大于零，零容量抛出 `std::invalid_argument`。构造成功后即可投递。 |
| `post(task)` | 复用 Event Loop 的有界接纳、FIFO 和单次执行保证。每个实例的所有回调在同一工作线程执行。 |
| `request_stop()` | 任意线程均可关闭接纳并唤醒工作线程。此操作可重复调用，工作线程随后排空已接纳任务。 |
| `join()` | 等待工作线程退出；入口仍开放时可等待其他线程发起停止。允许多次或多线程调用。工作线程上调用会抛出 `std::logic_error`。 |
| 任务抛异常 | 关闭入口，排空此前已接纳任务。每个外部 `join()` 的调用方都收到首个任务的原始异常。 |
| 析构 | 在外部线程析构时，关闭入口并等待工作线程退出，任务异常由显式 `join()` 交付。若回调释放此句柄的最后一个所有者，析构即关闭入口，工作线程持有内部状态直至排空并退出。 |

其他正在调用公共方法的线程须持有有效的实例生命周期。任务若一直阻塞，排空及回收也会等待。需要检查执行失败时，应显式调用 `join()`。

## 本地验收

| 编号 | GoogleTest 用例 | 检查 |
|---|---|---|
| THR-01 | `loop_thread.stops_admission_before_draining_on_one_worker` | 扣住运行中的任务，填满队列，检查线程归属、满队列拒收、停止后的拒收与 FIFO 排空。 |
| THR-02 | `loop_thread.joiners_observe_first_failure_after_tail` | 两名 joiner 等同一任务；两个任务抛出不同异常，尾任务检查入口已关。两名 joiner 及后续重复 join 均得到原始异常。 |
| THR-03 | `loop_thread.callback_can_stop_and_recovers_from_self_join` | 外部线程等待，同时在回调内和线程退出时的本地对象析构器中尝试自回收，两处都检查具名异常。 |
| THR-04 | `loop_thread.owner_destruction_drains_and_waits_for_thread_exit`、`loop_thread.callback_releases_last_owner_and_drains_tail` | 通过线程局部析构通知验证析构与线程退出的顺序；分别从外部和回调内释放最后一个所有者，核对尾任务交付。 |
| THR-05 | `loop_thread.exiting_worker_can_create_and_join_another_worker` | 回调释放最后一个线程句柄，旧工作线程退出时的本地对象析构器创建第二条工作线程，投递、停止并成功回收新线程。 |

THR-01 借鉴 LiveKit C++ 的在途回调测试，先通过两个同步事件控制回调进入和释放，再在回调暂停期间验证关闭行为。[LiveKit C++ 测试](https://github.com/livekit/client-sdk-cpp/blob/79d53cee75ca4e8d0ea9a8c8665ae354279474d3/src/tests/unit/test_ffi_client.cpp#L359-L392)

THR-02 借鉴 VideoSDK 的 Python RTC 媒体依赖 vsaiortc 的停止测试。上游让两个读取者在停止后读取缓冲，再重复观察终止异常；此处由两个 joiner 验证尾任务完成和首个异常的交付。VideoSDK C++ 公开包提供的是事件循环接口，对照测试取自其媒体依赖。[vsaiortc 测试](https://github.com/zujonow/vs-aiortc/blob/5d6a512f6b2b1a1b05e38e8f2468717753f45fc0/tests/test_contrib_media.py#L266-L299) · [VideoSDK C++ 接口](https://github.com/videosdk-live/videosdk-rtc-cpp-sdk/blob/a864e17f0b8a98d41c45d21f1eecc548edd18d36/include/videosdk/EventLoop.hpp#L7-L27)
