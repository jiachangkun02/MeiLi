# media-session 模块规格

## 目标

`media-session` 为应用提供可独立运行的一路音频、一路视频或双路处理会话。同一组节点依靠公共端口接入本地源和内存输出。每路帧顺序确定，某一路因输出背压而等待时，另一路仍能前进。调用方可以分别观察启动请求、会话就绪、等待超时和最终回收。

**v0 假设**　C++20，Linux x86_64，单进程。每会话一个监管线程，每条启用的流一个工作线程，每路固定串行处理链和唯一输出写入者。模块依赖 [media-contract](SPEC-media-contract.md) 和 [media-buffer](SPEC-media-buffer.md)。本地端口负责其队列与调用期间的借用内存。

## 构建与验证命令

以下命令在项目根目录运行。CTest 测试名统一以 `media_session` 开头。

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure -R '^media_session'
```

## 项目结构

| 路径 | 内容 |
|---|---|
| `include/media/session.hpp` | `Session`、按媒体类型约束的会话配置、只读状态和报告 |
| `src/media_session/` | 监管、会话状态、每路的处理和资源管理 |
| `tests/media_session/` | 假端口生命周期测试、本地音视频集成测试与 CTest 注册 |
| `SPEC-media-session.md` | 本模块接口语义及验收条件 |

## 接口与代码约定

类型用 `PascalCase`，方法和成员用 `snake_case`。配置移动所拥有的端口和节点。帧由工作线程在端口与节点间按值移动，统计和终止结果按只读快照交付。

```cpp
enum class SessionState { created, starting, running, stopping, closed, failed };
enum class SessionOutcome { eos, drained, discarded, failed };

template <class F>
struct LaneSpec {
  std::string stream_id;
  std::string clock_id;
  std::unique_ptr<FrameSource<F>> source;
  std::vector<std::unique_ptr<Processor<F>>> nodes;
  std::unique_ptr<FrameSink<F>> sink;
};

struct SessionConfig {
  std::optional<LaneSpec<AudioFrame>> audio;
  std::optional<LaneSpec<VideoFrame>> video;
  std::chrono::milliseconds start_timeout{10'000};
  std::chrono::milliseconds drain_timeout{1'000};
  std::chrono::milliseconds cleanup_timeout{1'000};
};

struct LaneReport {
  std::string stream_id;
  std::optional<NativeTail> discarded_tail;
};

struct SessionReport {
  SessionOutcome outcome;
  std::optional<Error> first_error;
  std::vector<LaneReport> lanes;
};

struct LaneStats {
  std::string stream_id;
  std::uint64_t frames_read;
  std::uint64_t processor_dropped;
  std::uint64_t writes_accepted;
};

using SessionStats = std::vector<LaneStats>;
struct WaitTimedOut {};
using WaitResult = std::variant<WaitTimedOut, std::shared_ptr<const SessionReport>>;

class Session {
 public:
  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;
  [[nodiscard]] Status start();
  void request_stop(StopMode mode) noexcept;
  [[nodiscard]] WaitResult wait_until(Deadline deadline) const;
  [[nodiscard]] SessionState state() const;
  [[nodiscard]] SessionStats stats() const;
  ~Session();

  [[nodiscard]] static Result<std::unique_ptr<Session>> create(SessionConfig config);

 private:
  struct Impl;
  explicit Session(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};
```

`SessionConfig` 可分别提供一路音频或视频 `LaneSpec<F>`，至少提供一路。每路含唯一流 ID、时钟 ID、输入、零到多个节点及输出。工厂拒绝空会话、重复流 ID 或缺失端口。启动、排空、清理预算采用单调钟，默认分别为 10 秒、1 秒、1 秒，值必须为正。`Deadline`、`Status`、`StopMode`、`NativeTail`、`Operation`、`OpenContext`、`PortEvents` 及端口签名沿用公共合同。`Operation` 交付 stop token 和该操作的绝对截止时间。

### 启动、处理和错误

- 状态从 `created` 经 `starting`、`running` 到 `stopping`，进入 `closed` 或 `failed`。`start()` 成功表示监管线程已获准调度。并发启动至多创建一个监管线程，`starting` 或 `running` 上的重复调用返回同样的接纳结果。就绪以 `state()` 观察到 `running` 为准。启动被拒、无法调度或在终止后调用时返回 `Status` 错误。
- 先准备全部输出，再打开输入，所有 `open` 成功才允许处理。首帧等待放在运行阶段。启动失败或启动中收到停止请求时，按尝试打开的相反顺序回收，部分初始化的端口也参加回收。创建后直接停止可产生报告，端口保持未打开。
- 工作线程逐帧执行 `read → process… → write`。按公共合同验证入口及节点输出，节点保留输入的 `FrameMeta`。源端交付的无效帧沿用帧校验错误码。节点返回成功却交付无效帧时，会话以 `processor_failed` 报告校验详情，跳过输出写入。已交给该路的帧按原顺序处理，节点返回空值时计一次节点丢帧。一路 `EndOfStream` 触发该路本地排空，其他路可以继续。所有路自然结束且排空成功时选择 `eos`。
- `OpenContext.events` 提供弱引用。端口通过 `PortEvents::report_failure` 提交致命事件。即使所属工作线程正阻塞在另一端口中，监管线程也接收该事件并触发全会话丢弃。错误保持首个有效原因。由已请求的中断产生的 `operation_aborted` 作为预期收尾。工作线程边界将异常转换为失败报告。

### 停止、截止时间与报告

| 操作 | 可观察语义 |
|---|---|
| `request_stop(drain)` | 线程安全地提交停止请求并唤醒监管线程，然后返回。监管封住输入，保留已接纳的队列存量和处理中帧，并等待各路完成处理及本地 `sink.drain`。 |
| `request_stop(discard)` | 丢弃优先于进行中的排空，状态变更以同一监管顺序协调。封闭输出提交闸门，使旧处理任务的代次失效并触发端口 `interrupt()`。适配器确认相关在途调用退出后才执行该路 `discard`，最后 `close`。端口释放和回调退出各归唯一责任方。 |
| `wait_until(deadline)` | 用单调钟等待，返回带标签的 `WaitTimedOut` 或同一个只读终止报告。观察超时不会触发停止或改变会话，也可再次等待。 |
| 析构 | 请求 `discard`，等待监管和剩余工作线程退出。调用线程须在会话所有者侧，避免从工作线程或端口回调中析构自己的会话。 |

排空和丢弃采用独立的停机信号。排空信号驱动源端封口和唤醒尚未接纳的输入等待，工作线程继续读取、处理和提交已接纳帧。丢弃信号取消在途 `open/read/process/write/drain`。监管线程持续处理控制、故障及截止点，将可能阻塞的端口操作交给工作线程。共享状态锁只保护状态和快照，端口调用、可能执行停止回调的取消通知、回调退出等待和线程 `join` 均在锁外执行。回收期间只有指定责任方可以调用 `close`，失败后可在同一责任方重试，每项资源只释放一次。

启动预算自启动被接纳起计算。主动排空预算从首个排空请求计算，覆盖封口、处理和本地排空。单路自然 EOS 自该路 EOS 起使用排空预算。启动或排空到期时转为丢弃，并在没有更早错误时记录 `deadline_exceeded`。进入最终回收时开始单独计算清理预算。`close` 失败或清理超时会锁存错误并保持 `stopping`，继续由原责任方确认释放。`wait_until()` 超时可以先返回，最终报告只在各路线程结束、端口关闭及回调退出全部得到确认后发布。`std::jthread` 使用协作式取消，析构可能等超过调用方的观察期限。 [C++ 工作草案](https://eel.is/c++draft/thread.jthread.cons)

`SessionReport` 含 `eos`、`drained`、`discarded` 或 `failed` 结果、首个错误及取得的逐路 `NativeTail`。错误决定 `failed`，启动中收到停止且回收成功时结果为 `discarded`。`unknown` 表示端口已确认在途操作结束，端口尾部状态仍不可见。`stats()` 提供线程安全的快照，包含各路已读取、节点丢弃和写入确认计数。队列指标由拥有该队列的适配边界提供。`write` 获得本地确认才计入成功。

发布终态报告、释放会话锁并唤醒等待者后，会话通过 Folly XLOG 类别 `meili.media.session` 记录一次结束事件。正常结束为 INFO，失败为 ERR，失败事件包含首错的稳定名称。宿主可过滤类别或级别，`wait_until` 按报告的发布时间返回。日志回调可以读取最终会话状态。[日志回归测试](../tests/media_session/session_logging_test.cpp)

## 测试策略与验收

CTest 下用可控假端口做行为测试，用合成音视频和内存输出做本地集成。并发用 `std::latch`、事件或测试时钟推进，测试先记录实际到达的阶段再释放阻塞点。对照所有验收 ID，不设与验收无关的覆盖率门槛。

| ID | 通过条件 |
|---|---|
| SES-01 | 并发 `start()` 只调度一个监管线程。扣住一个 `open`，确认 `start()` 成功时仍为 `starting`，释放后才能进入 `running` 并开始读帧。 |
| SES-02 | 用一秒同钟合成样本得到 50 帧 PCM 和 30 帧 I420。样例音频节点把样本乘 0.5 并向零取整，视频节点将测试图案的 Y 平面加 32 并限制在 235 以内，U/V 保持原样。节点输出、序号和 PTS 与逐帧基准一致。扣住视频写入时，音频仍推进。 |
| SES-03 | 单路 EOS 后独立完成本地排空，另一条路继续。主动排空后仅交付封口前已接纳帧，每路只执行一次本地排空和关闭。 |
| SES-04 | 在第二个输出或输入 `open` 中注入部分失败，验证已尝试端口按逆序、各一次关闭。启动中停止不得进入 `running`。 |
| SES-05 | 一路阻塞于 `write` 时，由该路的输入侧报告致命错误。监管独立收到错误，唤醒阻塞端口并终止双路，报告保留首个原因。 |
| SES-06 | 排空遇到阻塞写入时并发请求丢弃。晚返回的旧处理结果无法写入，等待中的写入返回 `operation_aborted`，未确认写入计数不增加，所有等待者拿到同一终止报告。 |
| SES-07 | 持有一次在途端口回调，越过排空与清理预算。等待者先观察超时且未取得最终报告。释放回调后验证线程退出、资源只释放一次，新的等待者得到一致终止报告。 |
| SES-08 | 创建后直接停止不打开端口。会话析构时中断一个可协作的等待，确认回收完成后才离开作用域。 |
| SES-09 | 让端口首次 `close` 报错并保持回调存活，断言当前没有终止报告。允许原责任方重试并确认释放后，验证结果为 `failed`，首次错误保持不变，每项资源只释放一次。 |

## 边界

- **始终**复用帧、端口及有界等待合同。端口适配器说明何处接纳、何处排空，以及如何确认在途回调退出。
- **先确认新规格**再扩大到动态处理图、热换轨、就地打断后续播、跨进程或设备播放确认。
- **禁止**分离工作线程、在回调仍可访问时释放上下文，以及将等待超时或本地入队回执记为资源已回收或输出已消费。不能协作退出的端口不符合本模块的关闭合同。

**规格状态**　见[实施计划](../../../tasks/plan.md)。
