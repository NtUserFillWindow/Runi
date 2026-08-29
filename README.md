# Runi

Runi 是一个以 C++20 重实现的终端编程 Agent。设计基线来自
[`earendil-works/pi`](https://github.com/earendil-works/pi) 的固定提交
`4e494929998d6bc4fccf75e0a233f727db4b70ee`，不是在 C++ 外壳中启动 Node.js。

当前版本已经覆盖 Agent 状态机、编码工具、JSONL v3 会话树、资源发现、
OpenAI/Anthropic SSE 流式映射、严格 Protocol v1 DTO、传输无关 Client/Server 核心、
CBOR framing、SQLite WAL 后端、Telemetry 和客户端会话租约。它还不是上游 pi 的完整
功能等价版本；高级 TUI 补全/主题、WebSocket/Socket 实际传输、OAuth 和扩展生态等差异见
[兼容矩阵](docs/PI_PARITY_MATRIX.md)。

## 已实现边界

- C++20 `std::variant` 消息/事件模型，`Result<T>` 错误边界和 `std::stop_token` 取消入口。
- pi 语义的 Agent Loop：模型 turn、工具调用、并行/顺序批次、hooks、steering/follow-up；
  同时提供同步 `prompt()` 与非阻塞 `prompt_async()`。
- `read`、`bash`、`edit`、`write` 默认工具，以及 `powershell`、`grep`、`find`、`ls`。
- 2,000 行或 50 KiB 输出截断；同一目标文件的并发写操作串行化。
- JSONL v3 树形会话、resume/list/branch/clone、模型与 thinking 变更、手动/自动 compaction。
- AGENTS.md/CLAUDE.md、skills、prompt templates 和系统提示词资源加载。
- interactive、text、JSON event 和 stdin/stdout RPC 四种 CLI 入口。
- 交互 TTY 默认启用全屏 TUI：UTF-8 多行编辑、历史、bracketed paste、窗口 resize、
  流式 transcript/tool 状态、差量行重绘、运行中 steering 与 `Ctrl+C` 中止。
- OpenAI Chat Completions、Anthropic Messages 的真 SSE 增量解析，支持跨网络分片的
  text/thinking/tool-call 组装，并保留缓冲 JSON 兼容路径。
- `uint32-be + definite CBOR` 编解码、Protocol v1 严格 DTO、分片/粘包处理与资源上限。
- 请求乱序关联、revision 权威客户端状态、hello/snapshot/session/attach/detach 服务端核心。
- Windows Job Object 进程树取消，shell 工具可响应 Agent 的 `std::stop_token`。
- SQLite WAL + revision CAS 会话后端；no-op/in-memory Telemetry；shared/exclusive 本地租约。

## 构建与验证

本地验证环境是 Windows、MSYS2 UCRT64 GCC、CMake 3.24+、Ninja 和 SQLite3。
内置 HTTP 客户端当前使用 WinHTTP，因此真实 Provider 调用只在 Windows 可用。

```powershell
cmake --preset default
cmake --build --preset default --parallel
ctest --preset default --output-on-failure
```

当前测试清单共 21 项：Agent Core、Session、Coding Tools、HTTP Provider、AgentSession、
CBOR Protocol、Protocol DTO/Client/Server/Connection、SSE、Process Runner、SQLite、Telemetry、
Session Lease、TUI Editor/State/Renderer，以及 CLI help/version 烟雾测试。测试使用伪模型与本地
fixture，不需要 API Key，也不代表真实 Provider、跨平台或生产环境验证。

## 使用

```powershell
# 仅为当前测试终端添加仓库内的构建目录；关闭终端后自动失效
$env:Path = "$PWD\build\windows-msys2;$env:Path"
```

在当前工作区的 `.env` 中填写：

```dotenv
RUNI_API_KEY=你的API密钥
RUNI_BASE_URL=https://你的OpenAI兼容服务地址
RUNI_MODEL=你的模型名称
```

之后直接启动全屏 TUI：

```powershell
runi
```

Runi 以当前文件夹为工作区，向上查找最近的 `.env`，运行状态保存在当前工作区的
`.runi/`。它也兼容已有的 `RUNI_<PROVIDER>_API_KEY/API_BASE/MODEL` 字段。

其他入口：

```powershell
# 查看参数
runi --help

# 非交互终端或需要旧逐行界面时
runi --no-tui

# 一次性任务
runi --provider openai --model gpt-4o --print `
  "Summarize the architecture"

# JSON 事件流
runi --mode json --print "Inspect this repository"

# stdin/stdout RPC
runi --mode rpc
```

默认工具是 `read,bash,edit,write`。可用 `--tools`、`--exclude-tools` 或 `--no-tools`
改变工具集合。Runi 与 pi 一样不提供进程级安全沙箱；工具继承宿主权限，应只在可信工作区运行。

## 代码导航

- [迁移与架构计划](docs/PI_CPP_MIGRATION_PLAN.md)：功能边界、模块划分、数据结构与接口。
- [功能兼容矩阵](docs/PI_PARITY_MATRIX.md)：已验证、部分实现和缺失项。
- [简历项目内容](docs/RESUME_PROJECT_EXPERIENCE.md)：只使用本仓库已验证的事实。
- `include/runi/ai`：统一消息、模型和 Provider 接口。
- `include/runi/agent`：Agent 状态机、工具接口、事件与 hooks。
- `include/runi/harness`：编码工具、资源、会话与 AgentSession。
- `include/runi/protocol`、`client`、`server`、`telemetry`：远程与观测性基础模块。

## 许可证与来源

项目保留 pi 的 MIT 许可证与原作者版权。固定源码基线和移植说明见
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。
