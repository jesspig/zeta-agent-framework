# zeta-agent-framework

**Agent 框架**：Agent 框架层：主循环、收件箱、决策回流、会话面与上下文压缩机制，以及工具三段流水线框架（发现、校验、执行）与贡献注册面。

> 状态：框架面已实现并可独立构建测试（见下方能力口径）。本仓为独立仓库，由主仓在验收后以 Git submodule 钉版引入组装。

## 功能

- 主循环与收件箱语义、会话创建恢复与压缩机制
- 决策回流与事件订阅面
- 工具管线框架与结果规范化，贡献替换与依赖校验

## 非范围

- 内置工具实现、模式与 profile 装配、前端（主仓应用层以插件注入）
- 模型提供方实现（在 zeta-providers）

## 快速开始

首个标签发布前，下游仓库以下列目标方式接入本仓（接口以首个标签冻结的公共头为准）：

```cmake
find_package(zeta-agent-framework REQUIRED)
target_link_libraries(your_target PRIVATE zeta_agent_framework)
```

## 构建与测试

CMake presets（Ninja + clang++）：`dev`（调试）、`release`（发布优化）、`asan`（ASan+UBSan）。等价通用命令如下：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure
```

预设方式：

```bash
cmake --preset dev
cmake --build --preset dev
ctest --test-dir build/dev --output-on-failure
```

- 跑单个测试：`ctest --test-dir build -R <pattern>`
- 质量门：测试计数棘轮（只增不减、零未登记跳过）、ASan/UBSan 构建常绿。

## 能力口径

| 能力 | 状态 | 说明 |
| --- | --- | --- |
| 主循环与收件箱（FIFO、背压、取消检查点） | 已实现 | 替身模型多轮与取消用例覆盖 |
| 决策回流与事件订阅 | 已实现 | 批准/拒绝/改参的回流记录与事件顺序可核 |
| 会话创建、快照恢复与文档存储持久化 | 已实现 | 中断后恢复的转录与未中断参照一致 |
| 上下文压缩机制（阈值与摘要策略由应用注入） | 已实现 | 固定条目与最近条目保留，摘要替代已丢弃前缀 |
| 工具发现/校验/执行/结果规范化管线 | 已实现 | 替身工具全通；校验失败不执行 |
| 贡献登记、替换与依赖校验 | 已实现 | 与上游框架六类贡献同面登记 |
| 内置工具实现、模型提供方、模式装配 | 不在本仓 | 由主仓应用层以注入方式提供 |

## 依赖关系

| 关系 | 内容 |
| --- | --- |
| 上游 | zeta-framework |
| 下游 | zeta-providers、主仓应用层 |
| 第三方 | 无直接第三方依赖（经上游仓） |

- 第三方只经 Git submodule 按锁定提交引入，禁止 FetchContent 与构建期下载。
- 许可证红线：GPL、LGPL、AGPL、MPL 一律先找替代、无替代则自研。

## 开发

参与开发（含 AI 智能体）先读本仓 `AGENTS.md`：它规定了命令、风格、测试与不可逾越的边界。

## 许可证

MIT，见 `LICENSE`。版权持有人行待确认后定稿。