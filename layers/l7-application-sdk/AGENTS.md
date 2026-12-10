# L7 Application SDK

本层规划面向应用开发者的 TypeScript SDK，公开 Agent、Session、Tools 和 Hooks。目前处于设计阶段。

从开发者调用方式定义 API，明确应用会话的创建、工具调用、钩子时机和关闭结果。用最小应用通过公开接口完成一轮会话作为验收入口。底层媒体会话与应用 Session 的生命周期在各自接口中描述。
