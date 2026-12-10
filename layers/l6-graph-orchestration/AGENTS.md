# L6 Graph Orchestration

本层规划以 TypeScript 定义 Graph、Pipeline、Node 和 Workflow 的编排与执行。目前处于设计阶段。

修改编排行为时，先明确节点的输入输出、边的触发条件，以及失败或取消如何传播。验收使用小型本地图，核对哪些节点被执行、执行顺序和最终结果。对话策略由 L5 维护，应用入口由 L7 提供。
