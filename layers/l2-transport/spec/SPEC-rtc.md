# L2 WebRTC 媒体与 DataChannel

公开头文件为 [transport/rtc.hpp](../include/transport/rtc.hpp)，CMake 目标为 `meili_rtc`。每个 `RtcPeer` 代表一次连接和一次 SDP 协商。libdatachannel 负责 ICE、DTLS、SCTP、SRTP 与 RTCP 接收处理。应用传递 offer 与 answer，默认通过主机 ICE 候选直连。在本机可将两个端点都绑定到 `127.0.0.1`，由系统分配 UDP 端口。跨 NAT 的 STUN/TURN 配置、ICE 重启和会话中重新协商属于后续扩展。

## 建连与交付

1. 创建双方的 `RtcPeer`。发起端可以 `add_data_channel(label)` 增加一个可靠、有序的双向数据通道。
2. 需要本端发送 RTP 时，在协商前调用 `add_send_track(kind, ssrc)`，选择非零 SSRC。每个端点可以同时配置一路 Opus 音频和一路 H.264 或 VP8 视频。双方各自配置相同媒体和独立 SSRC 时，可以双向发送。仅发起端配置时，应答端接收。
3. 发起端调用 `offer(timeout)`，将包含 ICE 候选的完整 SDP 提供给对端。应答端调用 `answer(sdp, timeout)`，将返回的 SDP 交给发起端 `apply_answer(sdp)`。协商按媒体段处理。视频段被停用（inactive）或拒绝（端口 0）时，已接纳的音频和数据通道可以继续通信。停用的视频段可以声明本端未启用的编码，其他 MID 仍可承载有效视频。对已停用轨道调用 wait_track 或 send_rtp 会抛出状态错误，receive_rtp 返回空值。若 SDP 不合法而导致整个协商失败，关闭该对象并创建新端点。
4. 使用 `wait_data_channel(timeout)` 或 `wait_track(kind, timeout)` 等待相应通道可用。其他线程可以调用 `close()` 唤醒等待者。析构前等待所有外部调用返回。
5. `send/receive` 保留消息的文本或二进制类型，空文本和空二进制均为有效消息。支持的上限是本地 64 KiB 和对端协商值两者的较小者。`send()` 成功表示交给 SCTP；应用取走消息前最多暂存 64 条。可靠接收队列溢出以错误唤醒应用；本地 SCTP 发送积压达到 4 MiB 后会返回缓冲区不足的错误。
6. `send_rtp/receive_rtp` 交付完整 RTP 包，包括 RTP 头。发起端使用 Opus/48 kHz PT 111、H.264/90 kHz PT 96、VP8/90 kHz PT 97；应答端按对方 SDP 的负载类型进行选择。同一次协商的负载类型可通过 `payload_type(kind)` 查询。调用者控制时间戳、序号和媒体分片；发送校验 RTP 头、负载类型、SSRC 和 MTU。每路视频或音频暂存 64 个包，满时丢弃最旧包。
   BUNDLE 连接同时承载多路媒体时，已在 SDP 声明的 SSRC 由 libdatachannel 分发。对端在 RTP 中首次提供媒体源时，可通过协商的 MID 扩展识别所属轨道（支持 RFC 8285 的单字节和双字节扩展头）。应答端可以省略 offer 中的 MID 扩展，此时按已声明的 SSRC 或可唯一定位的负载类型分发。同一来源后续可省略 MID；初次出现且未携带 MID 时，只有可唯一定位轨道的负载类型才能分发。每路保留一个动态来源映射。
7. `receive/receive_rtp` 在通道关闭且队列已空时返回 `std::nullopt`。等待超时抛 `std::system_error`（`std::errc::timed_out`），连接或可靠队列故障抛异常。`close()` 发起释放并唤醒本地等待者。

## 本地验收

需要提供带媒体支持的 libdatachannel 开发包，验证版本为 0.24.2，ICE 使用 libjuice。可在系统安装该包，或用 `CMAKE_PREFIX_PATH` 指向本地安装前缀。

```sh
cmake -S . -B build-rtc -DMEILI_ENABLE_WEBRTC=ON -DBUILD_TESTING=ON
cmake --build build-rtc --target l2_tests --parallel
ctest --test-dir build-rtc/layers/l2-transport -R '^rtc\.' --output-on-failure --no-tests=error
```

GoogleTest 在真实 UDP 回环上核对 SDP 主机候选、指纹、可靠消息的类型与空负载、关闭唤醒、音视频 RTP 的头与负载字节，以及超时和错误后的正常收发。[RTC 测试](../tests/rtc/rtc_test.cpp)

双端媒体实际收包和可靠数据交付参考 LiveKit 场景测试，类型、空消息与关闭顺序参考 VideoSDK RTC 使用的 vs-aiortc 测试。[LiveKit 本地媒体和数据场景](https://github.com/livekit/livekit/blob/258446d487fa55afcb26a8dc32e3ec26cfcf1c09/test/scenarios.go#L103-L174) · [vs-aiortc DataChannel 验收](https://github.com/zujonow/vs-aiortc/blob/5d6a512f6b2b1a1b05e38e8f2468717753f45fc0/tests/test_rtcpeerconnection.py#L3585-L3626)

新的回环用例沿用上游测试中几种可以观察的结果。LiveKit 等待实际媒体字节抵达，并在退出后限时检查状态。VideoSDK 的 RTC 依赖 vsaiortc 检查同一 BUNDLE 的音频、视频与数据通道，另在路由测试中验证新 SSRC、唯一与歧义负载类型，在关闭测试中限时等待挂起操作结束。[LiveKit 媒体与退出场景](https://github.com/livekit/livekit/blob/258446d487fa55afcb26a8dc32e3ec26cfcf1c09/test/scenarios.go#L102-L175) · [vsaiortc BUNDLE 组合](https://github.com/zujonow/vs-aiortc/blob/5d6a512f6b2b1a1b05e38e8f2468717753f45fc0/tests/test_rtcpeerconnection.py#L2426-L2439) · [vsaiortc RTP 路由](https://github.com/zujonow/vs-aiortc/blob/5d6a512f6b2b1a1b05e38e8f2468717753f45fc0/tests/test_rtcdtlstransport.py#L624-L678) · [vsaiortc 关闭等待](https://github.com/zujonow/vs-aiortc/blob/5d6a512f6b2b1a1b05e38e8f2468717753f45fc0/tests/test_rtcdtlstransport.py#L215-L239)

本项目补充了三种回归检查。原生对端分别作为主叫和应答端，省略 SDP 中的 SSRC，通过两个 MID 交错发送音视频并逐包核对。只停用或拒绝视频时，测试实收音频和数据消息，并检查视频读写的终止状态。关闭测试在接收锁下标记读线程已经进入等待，再从另一线程关闭，要求读取在 1.5 秒内返回 EOF，接收自身截止时间为 6 秒。[多轨与协商回归](../tests/rtc/rtc_negotiation_test.cpp) · [关闭回归](../tests/rtc/rtc_test.cpp) · [libdatachannel 收包与分发入口](https://github.com/paullouisageneau/libdatachannel/blob/4e4f4892dccb2a57fe3a490d0c9d958de4244e74/src/impl/peerconnection.cpp#L531-L641)
