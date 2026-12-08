# L1 Core Runtime · Event Loop

多个线程向一个有界队列投递进程内任务。首次调用 `run()` 的线程按接纳顺序执行任务。调用方选择执行线程，事件循环可独立于音视频会话使用。

## 接口

公共头文件为 `core_runtime/event_loop.hpp`，命名空间为 `meili::runtime`，CMake 链接目标为 `core_runtime`。

| 调用 | 可观察的行为 |
|---|---|
| `EventLoop{capacity}` | 指定可同时排队的任务数。容量为零时抛出 `std::invalid_argument`。创建后即可投递。 |
| `post(std::function<void()> task)` | 返回 `PostResult`。空任务始终返回 `empty_task`；对有效任务，已请求停止时返回 `stopped`，队满时返回 `full`，否则入队并返回 `accepted`。 |
| `run()` | 首次调用在当前线程运行。队空时休眠等待。收到停止请求并处理完已接纳任务后返回 `true`。另一个线程并发调用、任务内递归调用，或运行结束后再次调用均返回 `false`。 |
| `request_stop()` | 任意线程均可调用，重复调用安全。关闭新任务入口并唤醒执行线程，调用本身不等待排空。在首次 `run()` 前请求停止，随后调用 `run()` 仍会执行此前接纳的任务。 |

## 顺序、容量与生命周期

任务入队与关闭入口由同一把锁排序。按接纳顺序执行，每个 `accepted` 任务在本次运行中调用一次。投递可能等待取得互斥锁，取得锁后遇满便返回 `full`，保留现有任务。容量仅计算等待执行的任务；执行线程取出任务后释放一个槽位，再在锁外调用任务，回调可以继续投递或请求停止。

第一个抛异常的任务会触发关闭入口。循环继续处理已接纳的任务，并在排空后从首个 `run()` 调用重新抛出第一个异常。调用方负责在运行线程内接收异常。任务执行到返回或抛出为止，长时间运行的任务会延后排空完成。

循环使用仓库内 Rigtorp SPSCQueue 存放任务。外部互斥锁将多个投递线程串行为一个逻辑写端，条件变量在接纳或停止时唤醒读端。调用方持有循环和运行线程。销毁循环前，应结束所有投递线程的访问；已启动的循环还需请求停止并等待运行线程退出。如果始终没有调用 `run()`，析构只释放队列中的任务及其捕获对象，不调用任务。

## 本地验收

Event Loop 使用 GoogleTest。CTest 自动发现下表中的 `event_loop.*` 用例，每项单独运行。跨线程握手设有 2 秒截止时间，超时会报告具体等待位置；CTest 为每项另设 10 秒总时限。

| ID | 用例 | 核对内容 |
|---|---|---|
| EVT-01 | `bounded_fifo`、`run_ownership` | 两个投递线程按已知先后交替入队。两个线程同时调用 `run()` 时逐个核对回调的执行线程，嵌套投递排在原有任务之后。 |
| EVT-02 | `bounded_fifo`、`prestart_stop` | 容量为 3 的队列多次填满、拒收、排空并复用。被拒任务一旦执行就报错。验证空任务在满队列和已停止状态下的结果。 |
| EVT-03 | `idle_wakeup`、`inflight_stop`、`post_stop_race` | 在发出停止前等待新任务单独唤醒循环并执行。扣住在途回调，验证停止请求先返回、释放回调后按序排空。三个生产线程与停止竞争，逐项对比投递结果与实际执行次数。 |
| EVT-04 | `prestart_stop`、`run_ownership`、`task_failure`、`capture_lifetime` | 验证提前停止仍可排空、多个实例独立、重复及递归运行的结果。验证排空后传递原始异常，以及任务在拒收、执行或销毁时释放捕获对象并重入的行为。 |

`inflight_stop` 借鉴 LiveKit 用两个同步信号控制回调进入和释放的做法。MeiLi 的 `request_stop()` 在释放前返回，`run()` 在释放并排空后返回。[LiveKit C++ 测试](https://github.com/livekit/client-sdk-cpp/blob/79d53cee75ca4e8d0ea9a8c8665ae354279474d3/src/tests/unit/test_ffi_client.cpp#L359-L392)

`prestart_stop` 用控制线程提前停止、主线程运行的方式复现 VideoSDK C++ 公开接口约定。排空尾部后重复观察终态的断言顺序取自 VideoSDK Python RTC 媒体依赖的测试。[VideoSDK 原生接口](https://github.com/videosdk-live/videosdk-rtc-cpp-sdk/blob/a864e17f0b8a98d41c45d21f1eecc548edd18d36/include/videosdk/EventLoop.hpp#L7-L27) · [vsaiortc 媒体测试](https://github.com/zujonow/vs-aiortc/blob/5d6a512f6b2b1a1b05e38e8f2468717753f45fc0/tests/test_contrib_media.py#L266-L299)

完成项目构建后，执行 `ctest --test-dir build --output-on-failure --no-tests=error -R '^event_loop\.'`。
