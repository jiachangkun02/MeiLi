# L1 Core Runtime

本层维护 C++20 的调度、队列、线程、生命周期、内存与 Linux 本地 IPC。公共头文件在 `include/core_runtime/`，库目标为 `core_runtime`。

| 修改范围 | 先读的规格 |
|---|---|
| 有界投递、线程归属、FIFO、停止排空 | [Event Loop](spec/SPEC-event-loop.md) |
| 专属线程、回调异常与回收 | [LoopThread](spec/SPEC-loop-thread.md) |
| 固定块、移动租约与跨线程归还 | [BufferPool](spec/SPEC-buffer-pool.md) |
| 进程消息、描述符与阻塞收发的中断 | [IpcChannel](spec/SPEC-ipc.md) |

队列复用 Rigtorp，字节池复用 Boost.Pool。用户任务和捕获对象释放都在循环锁外执行。停止、归还、关闭或回收发生竞争时，用同步事件控制时序，按每次接纳结果核对实际交付与最终资源状态。

从项目根目录完成测试构建后运行 `ctest --test-dir build/layers/l1-core-runtime --output-on-failure --no-tests=error`。
