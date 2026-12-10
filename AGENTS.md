# MeiLi AI Voice Framework

先确定任务归属，再从对应目录的 `AGENTS.md` 开始。日常开发只加载该层规则、相关规格、源码和测试。涉及跨层接口变更时，再读直接调用方的约定并运行双方测试。

| 层 | 工作入口 |
|---|---|
| L1 Core Runtime | [事件循环、队列、线程、IPC、生命周期、内存](layers/l1-core-runtime/AGENTS.md) |
| L2 Transport | [本地音频设备、WebRTC、WebSocket、SIP、DataChannel](layers/l2-transport/AGENTS.md) |
| L3 Media Engine | [帧、缓冲、媒体处理与本地会话](layers/l3-media-engine/AGENTS.md) |
| L4 Model Interface | [ASR、LLM、TTS、Realtime、Vision](layers/l4-model-interface/AGENTS.md) |
| L5 Conversation Engine | [VAD、话轮结束、打断与发声控制](layers/l5-conversation-engine/AGENTS.md) |
| L6 Graph Orchestration | [Graph、Pipeline、Node、Workflow](layers/l6-graph-orchestration/AGENTS.md) |
| L7 Application SDK | [Agent、应用会话、Tools、Hooks](layers/l7-application-sdk/AGENTS.md) |

## 共同约定

- 原生核心使用 C++20，L4–L7 以 TypeScript 为主。跨语言接口由 C ABI、Deno FFI、Node-API 或 Python Binding 承接，明确缓冲所有权、回调线程和错误交付方式。目标系统为 Linux、Windows、macOS，当前本地验收平台为 Linux x86_64。
- 优先复用成熟、维护良好的库，包括内存池、队列和日志。根据接口语义、维护记录、平台、许可和接入成本选择，性能敏感路径在相同负载下比较。评估留在项目外，项目记录实际依赖与构建方法。
- 修改公开行为时，同步更新所属层的规格与本地测试。LiveKit、VideoSDK 和 TEN 用于源码与测试对照。验收应能在本地运行，涉及真实设备或服务时写明验证范围。
- 日志、指标、追踪、配置、错误处理和测试贯穿各层。跨层工作从[能力图](spec/CAPABILITY-MAP.md)和[验收清单](tasks/todo.md)定位受影响的接口。

## 原生核心日志

日志后端采用 Folly XLOG `v2026.12.07.00`。媒体会话的类别为 `meili.media.session`，宿主可按类别调整级别。控制线程用 `INFO` 记录会话正常结束，用 `ERR` 记录导致会话失败的首个错误。记录错误时优先写稳定的错误码名，谨慎处理可能包含用户输入的诊断文本。逐帧丢弃、积压和短读使用计数器，在控制线程汇总。调用日志后端前释放会话锁，日志级别和输出目的地的变化应保持原有的返回值与唤醒行为。[宿主配置示例](README.md#原生会话日志) · [Folly XLOG](https://github.com/facebook/folly/blob/5b47ae4a27477c59c313c6c2212ddb5665919d69/folly/logging/xlog.h)

## L3 媒体错误处理

`media::Error` 是 MeiLi 定义的值类型，包含供程序判断的 `ErrorCode code` 和拥有诊断文本的 `std::string detail`。结果类型使用 C++20 的 `std::variant`，借鉴 Folly `Expected` 显式构造失败和先判断分支再取值的做法。L2 传输的异常、超时和关闭语义遵循各传输接口的规格。[公共错误接口](layers/l3-media-engine/include/media/error.hpp) · [媒体契约](layers/l3-media-engine/spec/SPEC-media-contract.md#错误与结果) · [Folly Expected](https://github.com/facebook/folly/blob/5b47ae4a27477c59c313c6c2212ddb5665919d69/folly/Expected.h#L108-L130)

| 操作返回 | 调用方处理 |
|---|---|
| `Result<T> = std::variant<T, Error>` | 先用 `std::get_if<Error>(&result)` 检查失败，成功时取 `T`。独占的帧或资源可以从结果中移出。 |
| `Status = Result<std::monostate>` | 没有返回数据的成功分支用 `return media::ok();`。原有 `Status{}` 也表示成功。 |
| `ReadResult<F> = std::variant<F, EndOfStream, Error>` | 逐一处理收到的帧、正常读完和失败。取消或等待超时属于失败分支。 |
| `Result<std::optional<F>>` | 成功但本次没有输出时，取出的 optional 为空。例如处理器主动丢帧、VP8 解码器消费不可见参考帧。调用方继续送入下一帧。 |

创建错误用 `Error{code, detail}`。程序按 `code` 分支，日志和报告可用 `error_code_name(code)` 取得稳定的 ASCII 名称，未知枚举值返回 `"unknown"`。诊断文本可随版本或底层库变化。公开的结果返回函数标注 `[[nodiscard]]`，调用方处理或转交结果。明确采用尽力清理语义的调用可显式转为 `void`。

以下示例通过现有帧校验复用错误分类。校验失败时直接移动原错误，保留原始错误码和诊断文本。

```cpp
#include "media/frame.hpp"
#include <cstddef>
#include <utility>

[[nodiscard]] media::Result<std::size_t> sample_count(const media::AudioFrame& frame) {
    auto status = media::validate_frame(frame);
    if (auto* error = std::get_if<media::Error>(&status)) {
        return std::move(*error);
    }
    return frame.samples.size();
}
```

| `ErrorCode` | 何时使用 |
|---|---|
| `invalid_config` | 创建或初始化参数不符合约束，例如队列容量为零。 |
| `invalid_frame` | 输入数据与帧声明矛盾、内容损坏或截短，例如 PCM 时长与样本数不符。 |
| `unsupported_format` | 输入格式超出接口支持范围，例如不支持的采样率或图像尺寸。 |
| `invalid_state` | 当前阶段无法执行操作，例如向已封口的端口提交帧。 |
| `capacity_exceeded` | 单次操作超过容量或载荷限额。 |
| `operation_aborted` | 操作被取消或端口被中断。 |
| `deadline_exceeded` | 操作在单调时钟截止时间前未完成。 |
| `adapter_failed` | 端口、适配器或会话启动设施执行失败。 |
| `processor_failed` | 处理器、编解码器、重采样器内部失败，或处理器违反输出契约。 |
| `no_output` | 兼容入口 `Vp8Decoder::decode` 已消费不可见参考帧。保留解码器并推进到下一帧。`decode_next` 用成功的空 optional 表达此情形。 |

会话在调用端口或处理器的边界捕获异常，分别转换为 `adapter_failed`、`processor_failed`，并在会话报告中保留首个故障。传播已返回的 `Error` 时保留两项字段。新增错误码时同步更新名称映射、本表、媒体契约和 GoogleTest。修改端口行为时同时验证失败传播、正常交付和 EOS。[错误契约测试](layers/l3-media-engine/tests/media_contract/error_test.cpp)
