# Chacha 实施计划

2026-12-29 · 草案 · Go 行为基准为 uniai 提交 `8e22ce7`

在 `chacha/` 用 C23 和 FTLC 实现 uniai。先交付一个能发 HTTPS 请求、能逐段返回文本、能中途取消的 OpenAI Chat Completions 客户端，再按协议补齐其他功能。首个目标平台为 Linux x86-64。Go 版继续独立运行，作为行为对照。

设计起点见 [uniai 移植提案](../../uniai/docs/feat/feat_20261229_ftlc_c_port.md)。下文按 chacha 的实际开发顺序重新编号。

## 1. 已验证的边界

| 项目 | 已确认 | 对实现的影响 |
| --- | --- | --- |
| FTLC 0.5.4 | 可用 `-c` 生成目标文件，用 `ar` 归档，再用 `-L`、`-l` 链接。已用 yyjson 跑通 | 可交付头文件和 `libchacha.a`。记录编译器版本和目标平台，先只承诺同版本、同目标使用 |
| 工具链互通 | FTLC 拒绝 GCC 的目标文件和静态库，GCC 也未能链接 FTLC 的 yyjson 库。FTLC 不支持 `-shared` | 保留源码构建。GCC 或 Clang 调试时用对应编译器重编全部依赖 |
| [离线 demo](../README.md) | FTLC 全量编译约 57 ms，单条 22 KB 样本的 CPU 时间约 11 µs，进程 RSS 采样峰值 216 KiB | 仅覆盖内存中的单行 SSE 和文本拼接。保留原样本作性能对照 |
| HTTPS | [M0 验证通过](m0.md)，FTLC 全量联编 190 ms，TLS 1.2 和 1.3 均通过 | 默认使用源码联编。DNS 暂限 IPv4，[M1](m1.md) 已接入 HTTP 和 SSE 解码 |

现有 `stream.c` 一次读完整个文件，每帧使用固定的 8 KiB 内存池。保留它作为微基准。生产解析器要能跨任意读边界继续解析，不能沿用这些输入限制。

## 2. 第一版的调用方式和边界

第一版包含一个 C SDK 和一个 `stream` 示例。调用方提供 Base URL、凭据、模型、文本消息和超时。无回调时读取普通 JSON，有回调时读取 SSE。两条路径都返回最终文本、结束原因和上游提供的用量。先支持单个 choice。未支持的工具、多模态、推理及其他选项必须明确报错，避免静默丢字段。

建议公共符号使用 `chacha_` 前缀。先只公开实际用到的类型和函数。

- `chacha_client_new` 复制长期配置。调用方在所有请求结束后用 `chacha_client_free` 释放。首版同步调用，不启动后台线程。
- `chacha_chat` 借用只读请求。请求、取消状态和回调上下文由调用方保留到函数返回。每次调用拥有独立的临时内存区，结束时释放。超时使用单调时钟。
- 回调在调用线程执行，事件数据只在回调期间有效。回调返回错误时立即停止读取，保留原错误，不再发送成功事件。成功时只发一次完成事件。
- 最终结果拥有独立存储，用 `chacha_result_free` 一次释放。错误信息也须在临时内存释放后可读。区分配置、连接、TLS、超时、取消、HTTP 状态、协议和内存错误。保留 HTTP 状态码和有限长度的错误摘要，日志不输出凭据或完整请求体。
- 公共头文件不暴露 yyjson 或 mbedTLS 类型。可选字段按需区分未设、显式 null 和具体值。字符串使用指针和长度，明确哪些输入需要以零结尾。

## 3. 目录与构建

按阶段创建用到的文件，现有 benchmark 命令保持可用。

| 目录 | 职责 |
| --- | --- |
| `include/chacha/` | 对外头文件、字段所有权与回调约定 |
| `src/` | 客户端、请求生命周期、错误、JSON 和公共数据类型 |
| `src/net/` | 系统调用、TLS、HTTP/1.1、SSE |
| `src/providers/` | 各协议的请求映射、响应解析和流式状态 |
| `vendor/` | 固定版本的依赖源码、许可、配置和必要补丁 |
| `tests/fixtures/` | 脱敏请求、响应字节、分块方式、预期事件和最终结果 |
| `cmd/` | 首先实现 stream，后续加入其他 CLI 和代理 |

先用简单的 Makefile 管理源文件列表。应用可由 FTLC 一次联编。SDK 用 `ftlc -c` 和 `ar` 归档，先验证把所需依赖目标文件一同打包后，外部最小程序仅凭公共头和静态库即可运行。保留独立源码构建，暂不维护手工拼接的单文件版本。最终应用用 `file` 或 `readelf` 检查静态链接。

### Go 程序接入

在 Linux x86-64 上用 Go 1.26.3、cgo 和系统 GCC 链接 FTLC 0.5.4 生成的静态库，最小函数和 yyjson 均报未定义符号。同一份源码改用 GCC 编译归档后，两例均能调用。FTLC 的归档不能直接作为这套 cgo 工具链的输入。

需要进程内调用时，保留一份 C 源码和公共头文件，分别构建 FTLC 版和 GCC 版静态库，产物按工具链分目录。Go 用 cgo 链接 GCC 版，所有依赖也用 GCC 构建。先用最小调用程序验证创建客户端、读取结果和释放内存，再处理流式回调。若必须使用 FTLC 生成的程序，可通过子进程或本地 HTTP 调用，需要另计进程通信开销。首版暂不开发 Go 绑定。

## 4. 实施顺序

### M0 · 先验证 HTTPS

1. 固定一个仍受维护的 mbedTLS 版本，记录来源、许可、配置和补丁。先编译客户端所需的 TLS、X.509 和随机数模块，验证 FTLC 源码联编与静态库链接。遇到缺失符号先缩小到可复现的最小程序，再决定是否补兼容代码。
2. 用本地测试服务验证受信任证书、错误主机名、未知 CA 和过期证书。使用系统随机源，验证 SNI、证书链和主机名。分别记录 TLS 1.2 和 1.3 的结果。禁止关闭证书校验来绕过问题。
3. 验证 DNS、非阻塞连接、短读写、TLS 读写等待和取消唤醒。单独测 DNS 能否受总超时约束。若解析器会阻塞，记录限制并单独解决。
4. 从受控 HTTPS 服务读取分块响应，再用不需要密钥的公网端点确认系统根证书可用。公网验证独立执行，日常测试只访问本地服务。

**验收**　有效证书能收到完整响应，无效证书必须失败。连接和读等待均可超时或取消。记录加入 TLS 后的全量构建时间、增量构建时间、二进制大小和峰值内存。若超过 1 秒，分别测 TLS 库和业务代码，评估复用静态库的收益。若 TLS 暂时受阻，M1 可继续用离线响应开发，HTTPS 保持未验收状态。

### M1 · 跑通第一条 Chat 请求

1. 建立最小请求与结果类型。参照 [Client.Chat](../../uniai/client.go) 和 [chat 类型](../../uniai/chat/types.go)，先实现请求指定的 provider 优先，其次用客户端配置，最后默认 openai。处理模型、消息、认证和错误响应。
2. 分离 HTTP 响应体解码、SSE 事件解析、厂商 JSON 映射。HTTP 层处理 Content-Length、chunked 和连接关闭。SSE 层处理 LF、CRLF、注释、空行、多行 data、跨块 UTF-8 及大小限制。只有厂商层识别 `[DONE]`。
3. 参照 [Go 流解析器](../../uniai/internal/oaicompat/stream.go)，收到 `[DONE]` 立即结束。没有该标记时，只有已收到 choice 且所有 choice 均给出结束原因，才接受正常 EOF。保留末尾单独到达的 usage。协议截断或回调失败不得伪装为成功。
4. 提供可注入的测试传输，捕获发出的请求并按指定边界返回响应。用相同样本跑 Go 和 C。最后将 M0 的实际传输接入 SDK 和 stream 示例。

**验收**　普通响应与流式响应得到相同文本。把同一份样本按整块、逐字节、指定位置拆分，事件顺序和最终结果一致。覆盖 401、429、无效 JSON、中途断开和主动取消。SDK 外部调用示例可独立编译。到这里交付首个可用版本。

### M2 · 补齐 OpenAI 兼容行为

| 工作 | Go 对照与验收重点 |
| --- | --- |
| 请求映射 | [OpenAI 测试](../../uniai/providers/openai/openai_test.go)、[modelcompat](../../uniai/internal/modelcompat/)。逐模型核对公共参数、Raw Options、推理预算、采样限制和 token 上限。合并后再检查禁用字段，避免原始选项绕过限制。输入深层对象保持不变 |
| 流式状态 | [流测试](../../uniai/internal/oaicompat/stream_test.go)。按索引隔离 choice 和工具调用，处理交错增量、重复工具名、负索引、原始分块和推理回放。只向当前无索引回调发送 choice 0 |
| 工具与结构化输出 | 对照 `internal/toolschema`、`internal/jsonoutput`、`tool_emulation.go`。覆盖 off、fallback、force，模拟时只输出最终文本，合并多次调用的用量 |
| 缓存和费用 | 对照 `pricing*.go`、`default_pricing.go`、`usage_aggregate.go`。先读现有价格目录，再补阶梯价格、缓存读写、币种和推理提供商差异。未知价格保持未知。核对完成事件与最终结果中的费用 |
| 兼容厂商 | 按 Go 路由逐一加入 DeepSeek、Ark、xAI 等。Kimi、MiniMax 等模型差异按现有规则归类，避免为每个模型复制一套协议代码 |

**验收**　每个声明支持的模型或路由都有对应 Go 样本，覆盖请求、普通响应、流和错误。加入等功能基准，单独测保留全部原始分块带来的内存成本。

### M3 · 增加其他 Chat 协议

先实现 OpenAI Responses 和 Azure，再实现 Anthropic、Gemini、Cloudflare，最后处理 Bedrock 的签名和二进制事件流。按协议分别验证工具结果、缓存边界、推理签名和加密内容的下一轮回放。同步补齐 `ListModels`、`SupportsCountTokens`、`CountTokens` 和配置读取。各协议只声明 Go 已支持且 C 已验证的能力。

### M4 · 补齐非 Chat 接口

依次实现 Evaluate 及模拟路径、Embedding、Rerank、Classify、Image、EditImage、Audio、AudioTask 和 Speech。按实际需要加入 multipart、流式上传和 WebSocket。对照 `evaluate.go`、`evaluate_emulation.go`、`internal/providers/` 以及对应的公开请求类型。验证二进制内容、超时取消、任务状态和计费。

### M5 · 订阅认证与工具

对照 `subscription/` 和 `providers/codex`、`providers/xaioauth`，实现 Claude、Codex 和 xAI 认证与刷新。补齐 modelcheck、speedtest、evalbench、imagetest 和 subscriptionproxy。代理最后接入，单独验证并发请求隔离、下游断开时取消上游、凭据脱敏及流式转发。

## 5. 如何判断迁移完成

- 每次只迁移一组 Go 行为。样本记录 Go 提交、测试名、输入、预期 HTTP 请求、事件与结果。JSON 按结构比较，区分缺失、null 和零值。签名输入、二进制和需原样回放的字段按字节比较。
- 每个阶段记录已支持、部分支持和未支持的接口。离线样本通过与真实厂商验证分别记录。付费 API 不进入默认测试。
- 用 FTLC 跑离线样本，用 GCC 或 Clang 的 ASan、UBSan 检查同一批成功和失败路径。重点检查提前取消、解析失败及结果释放后的内存访问。
- 分开记录解析、HTTPS 和完整 SDK 的耗时。比较相同功能、输入和并发度下的每请求 CPU 时间、常驻内存、首次事件延迟和构建时间。旧 demo 仅作为解析参考。
- 最后按 Go 公共接口、厂商路由、工具和示例逐项核对，列出仍有差异的行为。未验证的能力不标为兼容。

**当前进度**　[M2 首版](m2.md) 已通过 FTLC、GCC 和 Go 离线对照。未覆盖的模拟 JSON 修复、分段缓存和计费明细列在 M2 文档末尾。[M3 第一批](m3.md) 已实现 OpenAI Responses、Azure、Responses 输入 token 计数和兼容路由的模型列表。下一步实现 Anthropic Messages。
