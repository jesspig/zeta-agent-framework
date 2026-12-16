# zeta-agent-framework

Agent 框架负责会话、模型回合、工具执行和插件生命周期。应用注入模型、工具实现与策略。

## 调用路径

- `Session::submit_prompt` 将输入排入会话队列，`run_until_idle` 驱动 `runtime::run_loop`。需要在回合中插入消息时，可直接使用运行时收件箱的 `nextTurn`、`nextStep` 与 `followUp` 三条队列。
- `SessionDeps::batch` 接受工具执行配置。工具经过准备、执行和收尾，完成事件按实际完成顺序发布，历史消息按调用顺序写回。审批来源缺失时拒绝需要审批的调用。
- `SessionOptions::compaction` 配置预算和工作区。启用后在运行结束时卸载内容并生成六段摘要。恢复快照时保留替换记录，跨进程读取内容需要使用同一文件工作区。
- 插件管理器支持按依赖和优先级运行钩子。进程传输需要显式提供可信可执行程序，仅负责协议与生命周期。系统沙箱和强制堆内存上限不在该传输的保证范围内。

## 快速开始

先初始化锁定依赖。安装后可通过 CMake 引入库，并包含 `zeta/agent_framework/agent_framework.hpp`。

```bash
git submodule update --init --recursive
```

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
- 使用 `asan` 预设检查地址错误和未定义行为。

## 依赖关系

本库直接依赖 zeta-framework。模型提供方、内置工具和应用配置由调用方接入。第三方依赖通过上游仓库的固定子模块提交获取。

## 开发

参与开发（含 AI 智能体）先读本仓 `AGENTS.md`：它规定了命令、风格、测试与不可逾越的边界。

## 许可证

MIT，见 `LICENSE`。版权持有人行待确认后定稿。