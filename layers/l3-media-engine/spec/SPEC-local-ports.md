# local-ports · 进程内媒体端口

## 目标与接口

为每种帧提供两对端点。一端可装入 Session，另一端由应用持有，可从独立线程送帧或读结果。公共接口在 include/media/local_ports.hpp，复用媒体契约和有界缓冲。

| 边界 | 应用侧操作 | 会话侧合同 |
|---|---|---|
| 输入 | 交付自有帧或复制借用帧、正常封口和报告失败 | FrameSource 依序读出；存量读完后得到 EOS |
| 输出 | 读取已处理的帧、EOS 或错误，读操作可取消／设置时限 | FrameSink 写入有界队列；容量不足时等待，调用方读取后释放容量 |

工厂创建各媒体独立的端点与有界容量。应用可在启动前备好输入，提交后持有的借用数据可以立即改写。输入采用满时淘汰最旧帧；输出保留顺序和原序号，以消费速度施加背压。写成功表示队列已接纳，正常排空会封口并允许应用继续读取已接纳的输出。丢弃时清除存量并唤醒读写双方。关闭支持重复调用；一端点的生命周期不能让另一端点悬空。

### 使用入口

- 在命名空间 `media` 调用 `make_local_input<AudioFrame>()` 或 `make_local_input<VideoFrame>()`。成功结果中的 `source` 交给会话；应用持有 `feeder`，用 `submit(F)` 移交自有帧，用 `submit_copy(BorrowedFrame<F>)` 交付本次调用有效的样本或三平面视图。最后调用 `seal()`，或在捕获失败时调用 `fail(Error)`。
- `make_local_output<F>()` 返回会话独占的 `sink` 和应用持有的 `reader`。读端的 `read(Operation)` 返回一帧、EOS 或具名错误。提前销毁读端会解除被背压阻塞的写入。读端在排空前销毁并清除了尚未读出的帧，或输出已被中断时，`sink->drain()` 返回 `operation_aborted`。读端取完所有存量后释放，仍可成功排空。
- 两个工厂都接受可选的 `LocalPortLimits{frames, payload_bytes, audio_time}`。默认限制见[有界缓冲](SPEC-media-buffer.md)。连续推送场景需要同步消费输出，或者按离线批次明确配置容量，避免同一线程等待自己释放空间。[公共声明](../include/media/local_ports.hpp) · [双路装配示例](../examples/local_loopback.cpp)

应用可在 `feeder` 和 `reader` 上调用 `stats() const`，得到 `std::optional<QueueStats>`。本地工厂创建的端点始终提供快照，从创建到句柄销毁前均可查询；自定义端点可以返回 `std::nullopt` 表示未提供。每次调用取得单条队列在同一时刻的值副本，可以与送帧、读取和关闭并发进行。

新增虚函数带有默认实现，已有自定义端点可直接从源码重新编译。使用先前版本头文件构建的端口实现和调用方需一同重新编译，以使用新的 C++ 虚函数表。

快照含当前帧数、媒体分配字节数、累计排队音频时长、最老帧入队至今的时长，以及从创建起的接纳、读出、容量淘汰、入队拒绝和终止清除计数。`accepted == queued_frames + read + evicted + purged`。空队列的两项时长为零，视频队列的音频时长恒为零。`rejected` 统计到达队列后被拒的入队尝试；借用帧在复制前的校验错误和端口在打开前拒绝的写入发生在队列之外。同一会话各端点分别取样。[快照类型](../include/media/queue_stats.hpp)

## 本地验收

| ID | 观测 |
|---|---|
| LOC-01 | PCM 与带行填充的 I420 借用帧成功交付后，覆盖原内存，再读出原样本、平面和时间戳；非法帧得到明确错误。 |
| LOC-02 | 堵住读者触发输入淘汰，首个可读帧携带缺口；封口后拒收新帧，原有帧按序读完后可重复读 EOS。 |
| LOC-03 | 填满输出后取消等待中的写入，原有输出保持；正常排空后仍可读，丢弃和输入故障能解除等待，句柄在会话端口关闭后可安全使用。 |
| LOC-04 | 一秒合成 PCM/I420 经过同一 Session 和本地端口。读回 50 个音频块和 30 个视频帧，逐帧核对音量减半、亮度增加并限幅、U/V、序号及 PTS；两路均读到 EOS。 |
| LOC-05 | 从公开端点读取快照，验证输入淘汰、输出读出和终止清除的计数，并确认查询保留队首、旧快照独立。真实会话中两个线程同时提交，核对输出序号缺口、输入淘汰数、会话处理数和最终 EOS。 |

构建与验收在项目根目录执行。实现与示例使用同一组公开头文件。

```sh
cmake -S . -B build -DBUILD_TESTING=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure --no-tests=error -R '^(local_ports|local_loopback)'
```
