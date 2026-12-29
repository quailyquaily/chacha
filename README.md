# Chacha

[实施计划](docs/plan.md) · [M0 构建与 HTTPS 验证](docs/m0.md)

[M5 订阅、工具、接口核对与 HTTPS 基准](docs/m5.md) · [订阅接口](include/chacha/subscription.h)

[M4 判断、向量、图片和音频](docs/m4.md) · [非 Chat 接口](include/chacha/services.h)

[M3 协议支持表与配置](docs/m3.md) · [M2 工具、推理与计费](docs/m2.md) · [M1 使用与验证](docs/m1.md) · [C 公共接口](include/chacha/chacha.h) · [示例](cmd/stream.c)

目前支持 Linux x86-64 上的 OpenAI 兼容 Chat Completions、OpenAI Responses、Azure OpenAI、Anthropic Messages、Gemini、Cloudflare Workers AI 和 Bedrock Claude。SDK 功能包含多选择、流式文本、函数工具、推理回放和费用估算。运行 `make` 生成静态程序，`make sdk` 生成包含依赖的静态库。

独立客户端可以在不同线程同步调用。mbedTLS 的 PSA 状态由进程共享，默认构建已启用 pthread 保护。用 GCC 链接 SDK 时加 `-pthread`。外部项目可用 `make sdk OUT=绝对输出目录` 将依赖和静态库写入自己的构建目录。

以下验证只访问本地服务，无需 API 密钥。

```sh
make
make tools
make test
make integration
```

OpenAI 调用从环境变量读取 `OPENAI_API_KEY`，可通过 `OPENAI_BASE_URL` 指定包含 API 版本路径的 HTTPS 地址。模型名由调用方指定。可用 `CHACHA_PROVIDER` 选择兼容路由，切换时需核对地址和密钥。

```sh
build/ftlc/stream "$MODEL" "你好"
build/ftlc/stream "$MODEL" "你好" --no-stream
```

Anthropic 使用 `ANTHROPIC_API_KEY` 和可选的 `ANTHROPIC_BASE_URL`（含版本路径）。

```sh
CHACHA_PROVIDER=anthropic build/ftlc/stream "$MODEL" "你好"
```

Gemini、Cloudflare、Bedrock 的环境变量和 `stream --config FILE run [NAME]` 用法见 [M3 配置](docs/m3.md#配置和调用)。Cloudflare 需要 `--no-stream`。

M0 探针保留在 `make full` 与 `make check`。运行 `./bench.sh sdk` 对照当前 SDK 和 Go 流解析。下方的离线基准只测旧 demo 的文本拼接。

## Chat Completions SSE 离线基准

在此目录运行，旁边需要有 uniai 源码。脚本使用 Python 3 生成固定输入，文件读取和生成都在计时区间外。Go 通过 `go test -overlay` 把 benchmark 临时加入 uniai 的 internal/oaicompat 包，无需修改该仓库。

```sh
./bench.sh
CC=gcc ./bench.sh
./bench.sh go
```

默认编译器为 FTLC，也可以通过 CC 指定可执行文件。C 依赖为 [yyjson 0.12.0](https://github.com/ibireme/yyjson/tree/0.12.0/src)，保留上游源码和许可。构建 FTLC 时可参考[上游引导步骤](https://github.com/rysana-os/ftlc/blob/7773ef165f5602d729ad668c44235d5949c898c5/docs/build.md)。

每次操作从内存读取 22,251 字节，解析 128 个文本事件、一个 stop 事件和一个 [DONE]，逐字节校验 608 字节的输出。文本包含中文、引号和换行。单线程运行五轮，每轮至少一秒。

- C 和 Go TextOnly 只处理样本中的单行 data、LF 分隔、单个 choice，拼接 delta.content。C 每条流分配输入长度的输出缓冲区，每帧重用 8 KiB 栈内存池。Go 使用 encoding/json 和 strings.Builder。
- Go Uniai 调用现有 ChatStreamFromResponse，包含 OpenAI SDK 解码、累积 choice 状态、保留原始分块和构造结果。没有注册回调。

这里测的是内存中的解码和拼接。未测 DNS、TCP、TLS、HTTP 分块传输、跨读缓冲区的 SSE 解析或模型生成时间。样本上限为 65,535 字节。

## 一次测量结果

Linux x86-64，五轮中位数。每次操作处理一条完整的样本流。

| 实现 | 每条流耗时 | 输入吞吐量 |
| --- | ---: | ---: |
| FTLC 0.5.4 + yyjson | 11.54 µs | 1928 MB/s |
| GCC 15.2 + yyjson | 11.22 µs | 1983 MB/s |
| Go 1.26.3 TextOnly | 209.97 µs | 106 MB/s |
| Go 1.26.3 Uniai | 1136.51 µs | 19.58 MB/s |

FTLC 在 FTLC_NOCACHE=1 下联编 stream.c 和 yyjson.c，五次均约 0.05 秒，静态 ELF 为 136,256 字节。此处没有编译 mbedTLS。GCC 的 ASan 和 UBSan 检查通过。

Go TextOnly 每条流分配 55,240 字节，共 1,457 次。Uniai 约 1.30 MB，共 7,163 次。两组 Go 结果说明 SDK 解码和结果构造等额外工作对总耗时影响很大。C 与 Go TextOnly 的差距也包含 JSON 库和内存管理方式的差异。

## CPU 和常驻内存

Linux 下运行 `./bench.sh resources`。先编译，再把四组程序依次绑定到同一个逻辑 CPU，每轮各启动一次独立进程，取五轮中位数。CPU 时间由 wait4 返回的用户态和内核态时间相加，再除以该进程处理的流数，包含启动和测试框架开销。每隔约 20 ms 从 smaps_rollup 采样，分别记录 RSS 和私有常驻页（Private_Clean + Private_Dirty）的最大值。短暂峰值可能漏采。

| 实现 | CPU 时间/流 | 单核占用 | RSS 采样峰值 | 私有内存采样峰值 |
| --- | ---: | ---: | ---: | ---: |
| FTLC | 11.38 µs | 99.3% | 216 KiB | 204 KiB |
| GCC | 10.41 µs | 99.3% | 2,284 KiB | 388 KiB |
| Go TextOnly | 200.90 µs | 97.8% | 16,928 KiB | 15,160 KiB |
| Go Uniai | 1,021.29 µs | 97.8% | 17,900 KiB | 16,132 KiB |

两组 Go 使用同一份 oaicompat 测试二进制，包含 Go 运行时、测试框架及依赖。GCC 动态链接，FTLC 静态链接。进程常驻内存不能直接换算为单个请求的内存开销。

## 编译耗时

运行 `./bench.sh build`。计时从启动编译命令到可执行文件生成，包含链接，不运行产物。依赖源码已在本地，未清空操作系统文件缓存。

| 目标 | 全量构建 | 改一行后 | 无改动 |
| --- | ---: | ---: | ---: |
| FTLC 0.5.4 | 57.42 ms | 56.86 ms | 同全量 |
| GCC 15.2 | 6,432 ms | 83.19 ms | 未测 |
| Go 1.26.3 精简程序 | 2,395 ms | 133.41 ms | 34.52 ms |
| Go 1.26.3 oaicompat 测试程序 | 13,985 ms | 1,070.69 ms | 69.00 ms |

C 两组均为 -O3。FTLC 禁用缓存，每次联编 yyjson。GCC 改动后复用 yyjson.o。Go 精简程序从 benchmark 提取 textOnly，加上读取文件和打印结果的入口。oaicompat 使用 go test -c，包含包内测试和 SDK。两组 Go 各用独立空 GOCACHE 构建一次，随后复用缓存。修改发生在临时副本中，C 改内存池大小，Go 改解码函数的输出预分配大小。GCC 全量取三次中位数，其他重复测量取五次中位数。
