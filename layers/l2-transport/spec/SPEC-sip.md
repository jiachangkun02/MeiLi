# L2 SIP 通话信令

`meili_sip` 使用 Sofia-SIP 的 NUA 用户代理管理 SIP 事务和对话。两个端点可以在 IPv4 UDP 上直接通话，由应用选择 SDP 中的媒体地址、端口和编解码器。本阶段覆盖带初始 SDP offer 的呼叫。注册、运营商账号认证、代理服务、转接和通话中重新协商留待后续扩展。

## C++ 接口

公开接口是 [transport/sip.hpp](../include/transport/sip.hpp)，位于 `meili::transport`。监听需要具体的本机 IPv4 地址。`SipEndpoint("127.0.0.1", 0)` 由系统选择端口，`uri()` 返回对端可拨打的 SIP URI。

| 动作 | 对应用的承诺 |
|---|---|
| `invite(uri, offer)` | 返回本端的呼叫 ID。Sofia-SIP 发送带 `application/sdp` 正文的 INVITE。支持 `sip:` URI，UDP 传输参数值忽略大小写，例如 `;transport=UDP`。 |
| 收到来电 | `wait_event(timeout)` 返回 `incoming`、本端呼叫 ID 和对端的 SDP offer。此时已安排发送 180 Ringing。 |
| `answer(id, answer)` | 发送带 SDP answer 的 200 OK。在 ACK 确认后的 `established` 事件中，主叫得到对端的 SDP answer。被叫已从 `incoming` 取得对端 SDP。 |
| `reject(id, status)` | 用 400–699 的 SIP 终态码拒接来电，默认 486 Busy Here。两端得到 `ended` 事件。 |
| `hangup(id)` | 正在拨号时发 CANCEL。取消先于应答生效时，两端收到 487。通话建立后发 BYE，正常挂断两端收到 200。若 CANCEL 与成功应答交叉，主叫继续终结已建立的对话。 |
| 主叫收到认证质询 | 当前接口未设置认证凭据。收到 401 或 407 时，确认该响应，对这个呼叫交付一次带原始状态码的 `ended`，并释放呼叫名额。 |
| `wait_event(timeout)` | 以先入先出顺序取一次事件。等待超时返回 `std::nullopt`，呼叫继续。结束事件发布后，已结束的 ID 不可再操作。 |

SDP 是最多 16 KiB 的非空文本，在双方之间按字节传递。媒体协商由应用按其支持的媒体配置解释。每个端点使用独立的事件循环，Sofia-SIP 负责 UDP 重传、ACK 和对话路由。调用可来自不同线程，网络操作在端点线程中串行提交。调用方应在所有公共方法返回后再析构端点。需要确认远端已结束通话时，应显式挂断并等候终态。

一个端点同时最多持有 32 个呼叫。若已达此数或积累了 128 个未读事件，端点暂停接纳新呼叫，现有呼叫仍可结束。入站超载回复 503，主动拨号超出容量抛出 `std::runtime_error`。未识别的 ID 或不合时序的操作抛出 `std::logic_error`。

## 本地验收

Linux 开发包为 `libsofia-sip-ua-dev`，当前验证版本为 Ubuntu 的 Sofia-SIP 1.12.11。启用 `MEILI_ENABLE_SIP=ON` 后构建 `l2_tests`。默认验证使用回环地址和系统分配的端口。

```sh
cmake -S . -B build-sip -DMEILI_ENABLE_SIP=ON -DBUILD_TESTING=ON
cmake --build build-sip --target l2_tests --parallel
ctest --test-dir build-sip/layers/l2-transport -R '^sip\.' --output-on-failure --no-tests=error
```

[双端测试](../tests/sip/sip_test.cpp) 核对 offer 与 answer 的完整字节、双方确认建立、通话结束状态、拒接和取消。LiveKit SIP 的对话测试会核对两端 SDP 的来源与所有权，本层同样使用不同的本端和对端 SDP 验证交付。VideoSDK Agents 1.0.30 中的 `SIPManager.make_outbound_call` 和 `end_call` 提供应用层的拨打和挂断语义；线级协议验收由本地 UDP 对端完成。[LiveKit SIP 对话测试](https://github.com/livekit/sip/blob/75f50398d06ee4420377177c5e32a9af80b70335/pkg/sip/dialog_test.go#L49-L98) · [VideoSDK Agents 源码发行包](https://pypi.org/project/videosdk-agents/1.0.30/#files)

[认证质询测试](../tests/sip/challenge_test.cpp)用本地 UDP 对端交替发回带 Digest 头的 401 和 407。连续 33 次呼叫跨过 32 路上限，每次都检查线上 ACK、终态状态码和呼叫 ID。无凭据时以原始状态码结束呼叫的断言，参考 LiveKit SIP 的同类用例。[LiveKit SIP 无凭据的 407 测试](https://github.com/livekit/sip/blob/75f50398d06ee4420377177c5e32a9af80b70335/pkg/sip/signaling_events_test.go#L735-L740)
