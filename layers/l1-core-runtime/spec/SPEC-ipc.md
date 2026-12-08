# L1 Core Runtime · 本地进程间通信

Linux 上，父进程和本机工作进程通过一对全双工端点交换控制消息。每条消息包含 0 到 4096 字节，允许嵌入零字节。发送方的一次成功调用对应接收方的一条完整消息，同一方向按内核接纳顺序交付。常量 `IpcChannel::max_payload_size` 给出上限。

## C++ 接口

在 Linux 上链接 `core_runtime` 并包含 `core_runtime/ipc_channel.hpp`。类型位于 `meili::runtime`。

| 操作 | 结果与所有权 |
|---|---|
| `IpcChannel::make_pair()` | 返回两个已连接的端点，均随所有者析构关闭。端点仅可移动。 |
| `send(std::span<const std::byte>)` | 阻塞到内核接纳完整消息后返回 `true`。本端或对端已关闭时返回 `false`。超长输入优先抛出 `std::length_error`，队列保留原有内容。 |
| `receive()` | 阻塞至一条消息或关闭。每条消息返回拥有数据的 `std::vector<std::byte>`，空消息返回有值的空向量。对端正常关闭后，先读出它已发送的消息，再持续返回 `std::nullopt`。 |
| `shutdown()` | 同时结束本端两个方向，可与正在进行的收发并发调用，且可重复调用。即使对端仍存活并沉默，正在等待读取或发送空间的线程也能返回。内核已接纳的数据可能仍可读出，直到 EOF。描述符仍由端点持有。 |
| `close()` | 关闭本进程持有的描述符，可重复调用。移动赋值释放被替换的端点。已关闭或移出的对象可继续查询和关闭。 |
| `native_handle()`、`IpcChannel::adopt(int)` | 前者借用文件描述符，已关闭时为 -1。后者接管一个从已连接阻塞端点继承的描述符，校验阻塞模式、套接字类型与已连接的本地地址，并恢复 close-on-exec。失败时也释放传入的有效描述符。 |

应用可在不同线程上同时收发。需要在本地停止工作线程时，控制线程先调用 `shutdown()`，等收发线程退出后再移动或 `close()`。对端进程正常退出会释放其端点，阻塞的接收方就能观察到关闭；这要求其它进程也已放弃对该端点的副本。平台调用异常以 `std::system_error` 报告。该接口适用于可阻塞的工作线程。

## 启动工作进程

1. 父进程调用 `make_pair()`。两个描述符创建时均带 `FD_CLOEXEC`。
2. 通过 `posix_spawn_file_actions_adddup2` 将子端的 `native_handle()` 映射到约定的子进程描述符，然后调用 `posix_spawn`。
3. 启动成功后，父进程关闭自己的子端副本。子程序用 `adopt` 接管约定的描述符。
4. 任一端关闭后，对端读完存量即可结束接收循环。父进程可以通过 `waitpid` 验证工作进程退出。

平台使用 Unix 域 `SOCK_SEQPACKET` 的消息边界。`send()` 在每条消息前放一个 `0x01` 标记字节，空负载会编码为只含标记的记录。通过裸描述符直接发送零字节记录会被接收方解释为 EOF。接收端使用有界缓冲识别过长记录和错误标记，丢弃该记录并抛出 `std::system_error`。发送使用 `MSG_NOSIGNAL`，对端断开时可以在调用处处理失败。[Linux Unix 域套接字](https://man7.org/linux/man-pages/man7/unix.7.html) · [Linux send](https://man7.org/linux/man-pages/man2/send.2.html)

## 本地验收

| CTest | 验收行为 |
|---|---|
| `ipc.spawned_process_exchanges_distinct_ordered_packets` | 启动独立测试程序，一次发出多条二进制和空消息，核对逐条反转回复、到达顺序、端点关闭与子进程退出状态。 |
| `ipc.payload_limit_preserves_next_packet` | 拒绝 4097 字节后，能精确收到 4096 字节消息。关闭后反复读终态，向已关闭的对端发送返回失败。 |
| `ipc.move_assignment_releases_previous_endpoint` | 验证移动构造和赋值后所有权唯一，覆盖被替换端的 EOF、重复关闭以及空消息与关闭的区别。 |
| `ipc.inherited_descriptor_ownership_and_close_on_exec` | 从继承的描述符恢复端点，核对执行新程序时的关闭标记、析构收尾和无效类型的回收。 |
| `ipc.local_shutdown_wakes_blocked_reader`、`ipc.local_shutdown_wakes_writer_with_full_socket` | 将对端保持打开并沉默，分别验证空闲接收和内核队列已满的发送可由本地 shutdown 唤醒。 |
| `ipc.adopt_rejects_nonblocking_endpoint` | 交接非阻塞端点得到错误，传入的描述符被释放。 |
| `ipc.malformed_wire_packet_is_consumed_without_truncating_next_message` | 从套接字送入不合规格的记录，接收拒绝后仍能准确读取下一条。 |

LiveKit Agents 的同步 IPC 测试通过已连接的端点发送空消息和含数据消息，验证往返值并在关闭后等待对端退出。VideoSDK Python RTC 依赖 vsaiortc 的测试连续发送含零字节、空及较长负载，再逐项比对接收和回复列表。MeiLi 的 IPC 用例采用这两种观察方式，并通过实际启动的子程序验收。[LiveKit 测试](https://github.com/livekit/agents/blob/503332fe0ac1b573a1bfa5989567afe35f72de01/tests/test_ipc.py#L67-L117) · [VideoSDK 依赖的发送测试](https://github.com/zujonow/vs-aiortc/blob/5d6a512f6b2b1a1b05e38e8f2468717753f45fc0/tests/test_rtcpeerconnection.py#L3529-L3536) · [VideoSDK 依赖的接收断言](https://github.com/zujonow/vs-aiortc/blob/5d6a512f6b2b1a1b05e38e8f2468717753f45fc0/tests/test_rtcpeerconnection.py#L3600-L3620)
