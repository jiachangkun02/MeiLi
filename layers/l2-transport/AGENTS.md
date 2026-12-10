# L2 Transport

本层负责操作系统音频设备和网络传输。每个后端可独立启用。原始 PCM 与压缩媒体的转换由 L3 负责。

| 工作内容 | 本层入口 |
|---|---|
| WebRTC 对等连接、SRTP 媒体和可靠有序的 DataChannel | [RTC 规格](spec/SPEC-rtc.md) · [公共接口](include/transport/rtc.hpp) |
| SIP 呼叫、接听、拒接与挂断 | [SIP 规格](spec/SPEC-sip.md) · [公共接口](include/transport/sip.hpp) |
| 根据 SIP 协商出的地址双向传送 PCMU 音频 | [RTP 规格](spec/SPEC-sip-rtp.md) · [公共接口](include/transport/sip_rtp.hpp) |
| WebSocket 握手、双向消息、关闭和断线 | [WebSocket 规格](spec/SPEC-websocket.md) · [公共接口](include/transport/websocket.hpp) |
| 从设备读取 PCM，处理短读、设备错误和关闭 | [采集规格](spec/SPEC-alsa-capture.md) · [公共接口](include/transport/alsa_capture.hpp) |
| 向设备提交 PCM，处理短写、设备错误和排空 | [播放规格](spec/SPEC-alsa-playback.md) · [公共接口](include/transport/alsa_playback.hpp) |

- 实现放在 `src/`，GoogleTest 用例放在 `tests/`，接口变更同步更新 `spec/`。第三方类型留在实现内。调用方按需链接 `alsa_capture`、`alsa_playback`、`meili_websocket`、`meili_rtc`、`meili_sip` 或 `meili_sip_rtp`。
- 当前 PCM 合同是 48 kHz、单声道、主机字节序的有符号 16 位样本。一次读取返回实际样本数，转交下游时只使用该前缀。设备的阻塞调用由调用方串行安排。
- 用真实 ALSA 虚拟 PCM 验证端到端样本。短传输、中断和清理错误使用可重复的故障测试。WebSocket 测试使用回环地址和系统分配的端口，用独立对端核对实际消息与关闭结果。上游测试的参考位置随各自规格维护。

## 只构建和验证 L2

WebSocket 构建需要 Boost 1.74 或更高版本的开发包（含 Beast、Asio 和 Boost 的 CMake 配置；Debian / Ubuntu 为 `libboost-dev`）。从项目根目录运行：

```sh
cmake -S . -B build-ws -DMEILI_ENABLE_WEBSOCKET=ON -DBUILD_TESTING=ON
cmake --build build-ws --target l2_tests --parallel
ctest --test-dir build-ws/layers/l2-transport -R '^websocket\.' --output-on-failure --no-tests=error
```

在同一构建中验证本地音频时，安装 ALSA 开发包（Debian / Ubuntu 为 `libasound2-dev`），配置时再传入 `-DMEILI_ENABLE_ALSA=ON`，运行 CTest 时去掉 `-R` 过滤条件。

WebRTC 使用 `MEILI_ENABLE_WEBRTC=ON`，需要安装启用媒体支持和 SCTP 的 libdatachannel 0.24 系列，测试可在无 STUN/TURN 服务器的回环网络运行。Linux 的 SIP 使用 `MEILI_ENABLE_SIP=ON`，需要 Sofia-SIP 和 libre 的开发包（Ubuntu 22.04 为 `libsofia-sip-ua-dev`、`libre-dev`）。通过 `CMAKE_PREFIX_PATH` 可指定在单独前缀中安装的依赖。
