# 测试报告

测试日期：2026-10-28（Asia/Shanghai）

## 环境

- Microsoft Windows 运行时版本 10.0.26200，x64。
- Visual Studio Community 2022 17.14.42。
- MSVC 19.44.35229，Windows SDK 10.0.22621.0。
- CMake 3.28.1。
- Go 1.27.3 windows/amd64；官方 ZIP SHA-256 已校验。

## 已执行

| 测试 | 结果 | 说明 |
| --- | --- | --- |
| `go test ./...` | PASS | protocol、session、relay |
| `go test -count=3 ./...` | PASS | 新增生命周期测试连续执行三轮 |
| Protocol fuzz 10s | PASS | 约 155 万次执行，无崩溃 |
| `go vet ./...` | PASS | 无报告 |
| `go build ./cmd/relay` | PASS | 生成物已由 `.gitignore` 排除 |
| `go test -race ./...`（本机） | NOT RUN | 当前便携 Go 的 CGO_ENABLED=0，命令明确拒绝执行 |
| `go test -race ./...`（Linux CI） | PASS | [CI run 40699132150](https://github.com/1746685015/gogogoflower/actions/runs/40699132150) |
| x64 Debug build | PASS | probes、协议/连接库、Client/Server UI |
| x64 Release build | PASS | probes、协议/连接库、Client/Server UI |
| x86 Debug build | PASS | probes、协议/连接库、Client/Server UI |
| x86 Release build | PASS | probes、协议/连接库、Client/Server UI |
| x64 Viewer COM probe | PASS | exit 0 |
| x64 Sharing/Open/invitation probe | PASS | exit 0，未输出 invitation |
| x64 loopback Viewer Connect probe | PASS | exit 0 |
| x86 loopback Viewer Connect probe | PASS | exit 0 |
| Relay pair/idle timeout | PASS | 返回 PAIR_TIMEOUT / IDLE_TIMEOUT |
| Relay heartbeat | PASS | 注册后 PING/PONG |
| Relay maximum payload | PASS | 65,536 字节完整转发 |
| Relay concurrent session isolation | PASS | 非目标 session 无数据 |
| Relay TCP half-close | PASS | 对端收到 CLOSE |
| Relay repeated lifecycle | PASS | 连续 20 轮 |
| C++ Relay protocol unit tests | PASS | 正常帧、错误 magic/version/type/length、截断帧 |
| C++ ↔ Go Relay integration | PASS | x64/x86 双端真实 TCP 注册与配对 |
| Client/Server UI smoke | PASS | x64/x86 Debug/Release 窗口创建和优雅关闭 |
| UI visual screenshot | BLOCKED | computer-use 不允许启动本地新编译程序；未伪造证据 |

## 结果解释

回环 probe 证明当前机器能创建 RDP Sharing Session、打开会话、生成非空 invitation，并让 Viewer API 接受该 invitation。它不证明已经显示桌面帧，也不证明跨机/跨网可用。

## 未执行

- Windows 7/其他机器。
- GUI ActiveX Viewer 实际画面与键鼠授权；M2 外壳已验证，M3 画面尚未接入。
- Go race（当前环境缺少启用 CGO 的 GCC 工具链）、长稳、压力、fuzz、弱网和故障注入。
- 局域网/公网 Relay + RDP 端到端。

这些项目在完成前不得标记为 Verified。
