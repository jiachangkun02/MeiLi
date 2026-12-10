# L2 Transport · WebSocket

该模块在 TCP 上提供明文 `ws://` 客户端与监听端。一次发送对应对端的一条完整消息，消息保留文本或二进制类型。应用自行选择路径和负载格式。TLS、鉴权、重连以及具体的信令协议属于后续能力。

## C++ 接口

启用 `MEILI_ENABLE_WEBSOCKET=ON` 并提供含 Beast 和 Asio 的 Boost 开发包。应用链接 `meili_websocket`，包含 `transport/websocket.hpp`。以下类型均在 `meili::transport` 命名空间内。

| 操作 | 调用方可观察的行为 |
|---|---|
| `WebSocketListener(address, port)` | 绑定数值 IP 地址。端口为 0 时由系统选取，调用 `port()` 读取实际端口。 |
| `listener.accept()` | 等待一个 TCP 对端并完成 HTTP Upgrade，然后返回独立连接。 |
| `WebSocketConnection::connect(host, port, target)` | 解析主机、连接 TCP 并完成客户端握手。`target` 默认是 `/`，可包含路径和查询字符串。 |
| `send({type, payload})` | 发送一条 UTF-8 文本或二进制消息。两类都允许空负载和零字节。无效 UTF-8 抛出 `std::invalid_argument`，超过 1 MiB 抛出 `std::length_error`。这两类参数错误后可继续使用连接。 |
| `receive()` | 阻塞直到收到完整消息、关闭或错误。空消息返回有值的 `optional`。读完正常关闭前已交付的消息后，后续调用均返回 `std::nullopt`。TCP 意外断开或协议错误抛出 `std::system_error`。 |
| `close()` | 主动进行正常关闭握手，成功后可重复调用。需要确认关闭结果时显式调用此方法。 |

每条入站消息上限为 1 MiB。每条连接由一个 I/O 线程驱动，最多预读四条完整消息。四个槽位占满后暂停网络读取，应用取走一条后恢复读取。积压期间对端的关闭帧也可能等到应用消费消息后才被处理。

一个线程可以等待 `receive()`，另一个线程可以调用 `send()` 或 `close()`。发送和主动关闭串行执行。所有调用返回后再移动或销毁连接。主动关闭发送状态码 1000，接收端以 EOF 表示已完成关闭握手；此版公共接口只区分握手结束和传输故障。析构会释放本地套接字并回收 I/O 线程，需要对端确认时应调用 `close()`。

TCP 建连、WebSocket 握手、一次已开始的发送和关闭握手的超时分别为 5 秒。主机名解析使用系统解析器。监听端等待 TCP 对端、连接空闲时等待下一条消息均可持续阻塞。

## 本地验收

从项目根目录执行：

```sh
cmake -S . -B build-ws -DMEILI_ENABLE_WEBSOCKET=ON -DBUILD_TESTING=ON
cmake --build build-ws --target l2_tests --parallel
ctest --test-dir build-ws/layers/l2-transport -R '^websocket\.' --output-on-failure --no-tests=error
```

测试在回环地址绑定临时端口。所有消息通过真实的 HTTP 升级和 WebSocket 帧传输。Beast 负责协议处理，MeiLi 负责连接所有权、消息交付和停止语义。[Beast 并发约定](https://www.boost.org/doc/libs/1_74_0/libs/beast/doc/html/beast/using_websocket/notes.html)

| 验收点 | 对端必须观察到的结果 |
|---|---|
| 握手 | 请求保留路径与查询参数，成功升级返回 HTTP 101，HTTP 403 导致建连失败。 |
| 双向消息 | 双方各自主动发消息，核对顺序、文本或二进制类型和完整内容。两端各有一个阻塞接收时仍可发送。 |
| 消息边界 | 保留空消息、UTF-8 和二进制零字节。片段合并为一条消息。恰好 1 MiB 后跟空的结束分片合法，超过上限的入站消息触发关闭码 1009。 |
| 正常断开 | 两种角色均能发起关闭并发送 1000。对端先发送超过预读容量的消息再关闭时，接收方按序取完后持续读到 EOF。 |
| 异常断开 | TCP 中断前收到的完整消息仍可交付，随后接收报告错误。对端发出 1000，或收到本端的 1009 后一直保持 TCP 写端打开时，本端等待关闭的调用会在截止时报告错误。 |

LiveKit 的端点测试在网络上检查 HTTP 101、文本与二进制回包、关闭码和握手拒绝；本层沿用这些可观察断言。[LiveKit WebSocket 端点测试](https://github.com/livekit/livekit/blob/258446d487fa55afcb26a8dc32e3ec26cfcf1c09/pkg/agent/endpoint/websocket_test.go#L107-L153)

VideoSDK 的公开 WebSocket 示例在连接建立后发送消息、分别处理接收和关闭。其 RTC 依赖 vsaiortc 的信令测试由两端分别主动发送，数据通道测试检查空文本与空二进制的类型和顺序。本层用这些行为设计双向交付用例。[VideoSDK WebSocket 示例](https://github.com/videosdk-live/videosdk-socket-ingest-example/blob/0baa2eab702c36a7975ea61c66f631381a63e6a4/app.js#L127-L143) · [vsaiortc 双向信令测试](https://github.com/zujonow/vs-aiortc/blob/5d6a512f6b2b1a1b05e38e8f2468717753f45fc0/tests/test_contrib_signaling.py#L85-L131) · [vsaiortc 消息顺序测试](https://github.com/zujonow/vs-aiortc/blob/5d6a512f6b2b1a1b05e38e8f2468717753f45fc0/tests/test_rtcpeerconnection.py#L3601-L3626)
