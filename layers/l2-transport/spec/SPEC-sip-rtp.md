# SIP 通话的 RTP 音频

`PcmuRtpPort` 在 Linux 上绑定具体 IPv4 地址和 UDP 端口。端口 0 由系统分配。调用方把 `offer()` 交给 `SipEndpoint::invite()`，被叫将 `answer(incoming.sdp)` 交给 `SipEndpoint::answer()`，主叫在收到应答时调用 `apply_answer(event.sdp)`。libre 编解码 SDP 和 RTP 头，两端用实际协商得到的 IP、端口建立双向 UDP 媒体路径。

每个端口用于一个对话，支持 `RTP/AVP`、静态 PT 0、G.711 μ-law、8 kHz 单声道、sendrecv。收发接口处理编码后的 PCMU 字节，每字节代表一个采样。一次发送 1–1600 个采样，调用方负责节拍。序号每包加一，时间戳按采样数递增。收到的数据保留到达顺序、marker、SSRC、序号与时间戳。UDP 丢包、乱序可由上层根据这些字段处理。此实现适用于明文单播 RTP，未提供 RTCP、重传或 SRTP。

SDP 中的地址和端口决定发往对端的目的地。默认接收来自该 IP 的 RTP，允许对端从另一个 UDP 端口发送。若对端的收发 IP 也不同，可在构造时通过第三个参数 `remote_source_ipv4` 指定允许的源 IP。接收端忽略其他源 IP，回程目的地始终取自 SDP。[RFC 3264 §5.1](https://www.rfc-editor.org/rfc/rfc3264#section-5.1) · [RTP 接口](../include/transport/sip_rtp.hpp)

完成协商后允许一个发送者和一个接收者并行工作。接收超时返回空值，无效包或其他负载类型跳过。参数或 SDP 不兼容时抛出异常。收到无效应答后，主叫可再次发起 offer。应用在收发操作返回后销毁对象以释放端口。

`sip_rtp.*` 在回环地址绑定临时端口，验证 SDP 协商、双向有效负载、RTP 序号和时钟、拒绝不兼容 SDP，以及通过 SIP 建立音频后挂断。PCMU 的静音字节和 8 kHz 时钟参考 VideoSDK RTC 依赖中的编解码用例。[vsaiortc G.711 测试](https://github.com/zujonow/vs-aiortc/blob/5d6a512f6b2b1a1b05e38e8f2468717753f45fc0/tests/test_g711.py#L97-L165)

[UDP 对端测试](../tests/sip_rtp/rtp_test.cpp)分别绑定发送和接收端口，核对收到的 PCMU 以及回程实际到达的端口；另在两个回环 IP 上验证独立的源地址过滤。
