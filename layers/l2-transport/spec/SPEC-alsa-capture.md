# L2 Transport · Linux ALSA 采集

`meili::transport::AlsaCapture` 从具名 ALSA PCM 采集 48 kHz 单声道、有符号 16 位主机字节序样本。应用通过调用方提供的可写缓冲接收数据。公共头文件为 `transport/alsa_capture.hpp`，CMake 目标为 `alsa_capture`，Linux 构建以 `-DMEILI_ENABLE_ALSA=ON` 启用。

## 公开接口

| 操作 | 可观察行为 |
|---|---|
| `AlsaCapture(device)` 或 `AlsaCapture(device, Mode::blocking)` | 以阻塞模式打开采集设备并设置格式。设备名含内嵌 NUL 时抛出 `std::invalid_argument`，设备打开或格式设置失败时抛出 `std::system_error`。 |
| `AlsaCapture(device, Mode::nonblocking)` | 以 `SND_PCM_NONBLOCK` 打开 PCM 并设置相同格式。设备正忙等打开失败由构造函数直接报告。 |
| `read(std::span<std::int16_t>)` | 阻塞模式使用该方法。对非空缓冲进行一次成功的读取，返回写入的样本数。遇到 `EINTR` 用同一缓冲重试。设备对非空请求返回零进度时报告 `EIO`。 |
| `try_read(std::span<std::int16_t>)` | 非阻塞模式使用该方法。对非空缓冲尝试一次读取。返回值为正时表示写入的样本数，遇到 `EAGAIN`、`EINTR` 或本次没有样本时返回 0，保留设备，调用方可检查取消请求后再次读取。 |
| 读取或关闭失败 | 以 `std::system_error` 报告首个终止采集的设备错误并释放句柄。后续 `read()`、`try_read()` 和 `close()` 重报原始错误。采集缓冲溢出 `EPIPE` 表示样本序列可能有缺口。 |
| `close()` 与析构 | 释放设备，舍弃尚未读取的数据。成功关闭后可重复关闭，再读（含空缓冲）会抛出 `std::logic_error`。析构释放仍打开的设备，显式关闭可观察释放错误。 |

两种读取都将有效样本写入调用方缓冲的前缀，其余元素保留原值。设备打开且方法与模式匹配时，空缓冲返回 0。方法与模式不匹配时抛出 `std::logic_error`，即使缓冲为空也会检查模式。

实例由一个调用方串行使用，包括读取、关闭与析构。需要固定块长的调用方可分次读入剩余部分。需要响应取消的循环可用 `try_read()`，在返回 0 时安排可中断的短暂等待，并在同一线程结束采集和关闭设备。

## 本地验收

按[层内构建说明](../AGENTS.md#只构建和验证-l2)构建后，运行 `ctest --test-dir build-l2/layers/l2-transport -R '^alsa_capture\.' --output-on-failure --no-tests=error`。

测试用 ALSA 文件输入和输出插件完成采集到播放的本地回环。先构造含正负边界值的 8,193 个 PCM 样本，以不同容量分块读取，逐段核对采集的有效前缀和剩余缓冲，再将有效样本写入播放端，排空后逐样本比对输出文件。虚拟输入的测试长度由已知样本数确定。ALSA 设备流的结束由应用显式关闭控制。另通过真实句柄查询采集方向与协商格式，在调用边界注入短读、`EINTR`、溢出、零进度及配置和关闭错误，核对样本数、剩余缓冲与句柄释放次数。

非阻塞测试检查打开标志、设备忙和不同模式的方法误用。通过注入验证 `EAGAIN`、`EINTR` 与零进度各自只尝试一次后返回，随后仍可采集样本。真实故障 `EPIPE` 在后续操作中继续报告同一个错误。

样本序列复原参考 LiveKit Agents 对不同分块位置的逐字节比对。VideoSDK Python RTC 的依赖 vsaiortc 从 48 kHz 测试文件读取音频并核对结束状态，本层据此选择有真实样本的输入源及独立的关闭断言。[LiveKit AudioByteStream 测试](https://github.com/livekit/agents/blob/503332fe0ac1b573a1bfa5989567afe35f72de01/tests/test_audio_byte_stream.py#L12-L32) · [vsaiortc 48 kHz 读取测试](https://github.com/zujonow/vs-aiortc/blob/5d6a512f6b2b1a1b05e38e8f2468717753f45fc0/tests/test_contrib_media.py#L467-L488)

设备打开、交错读、采集状态和资源关闭遵循 ALSA lib 接口。读取单位为音频帧，单声道时每帧对应一个样本。[ALSA 读取接口](https://github.com/alsa-project/alsa-lib/blob/v1.2.6.1/src/pcm/pcm.c#L1617-L1649) · [ALSA 关闭接口](https://github.com/alsa-project/alsa-lib/blob/v1.2.6.1/src/pcm/pcm.c#L756-L795)
