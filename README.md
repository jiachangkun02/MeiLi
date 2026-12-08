# MeiLi AI Voice Framework · L1 Core Runtime

L1 是 MeiLi 的 C++20 运行时。公共接口位于 `layers/l1-core-runtime/include/core_runtime/`，CMake 库目标为 `core_runtime`。

| 接口 | 职责 |
|---|---|
| `EventLoop` | 跨线程投递有界任务，由一个执行线程按接纳顺序运行。请求停止后排空已接纳任务。 |
| `LoopThread` | 持有事件循环和工作线程，管理停止、等待退出和任务异常。 |
| `BufferPool` | 管理固定大小的内存块，通过可移动租约支持跨线程归还。 |
| `IpcChannel` | 在 Linux 进程间传递有边界的本地控制消息。 |

## 本地构建与测试

Linux x86_64 使用 C++20 编译器、CMake/CTest 3.26+ 和 Make 或 Ninja。Rigtorp SPSCQueue、Boost.Pool 头文件子集、GoogleTest 源码和相应许可证均随仓库提供。以下命令从仓库根运行，可离线编译。

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure --no-tests=error
```

单个进程间集成用例可用 `ctest --test-dir build -R '^runtime_pipeline\.' --output-on-failure --no-tests=error` 运行。它经工作线程向子进程发送租用缓冲中的数据，核对应答、退出状态与池槽归还。[接口规格和测试入口](layers/l1-core-runtime/AGENTS.md)

## 许可证

MeiLi 原创代码和文档采用 Elastic License 2.0，并附免费托管许可。企业可在内部使用。向第三方收费托管 MeiLi 并开放其相当一部分框架功能（包括通过 API 开放），须事先取得权利人的书面商业授权。完全免费的托管可按附加许可运行。第三方组件适用各自许可证。[许可全文](LICENSE) · [免费托管条款与商业授权](MEILI-LICENSING.md)
