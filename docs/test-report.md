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
| `go vet ./...` | PASS | 无报告 |
| `go build ./cmd/relay` | PASS | 生成物已由 `.gitignore` 排除 |
| `go test -race ./...` | NOT RUN | 当前便携 Go 的 CGO_ENABLED=0，命令明确拒绝执行 |
| x64 Debug build | PASS | host/viewer/loopback |
| x64 Release build | PASS | host/viewer/loopback |
| x86 Debug build | PASS | host/viewer/loopback |
| x86 Release build | PASS | host/viewer/loopback |
| x64 Viewer COM probe | PASS | exit 0 |
| x64 Sharing/Open/invitation probe | PASS | exit 0，未输出 invitation |
| x64 loopback Viewer Connect probe | PASS | exit 0 |
| x86 loopback Viewer Connect probe | PASS | exit 0 |

## 结果解释

回环 probe 证明当前机器能创建 RDP Sharing Session、打开会话、生成非空 invitation，并让 Viewer API 接受该 invitation。它不证明已经显示桌面帧，也不证明跨机/跨网可用。

## 未执行

- Windows 7/其他机器。
- GUI ActiveX Viewer 实际画面与键鼠授权。
- Go race（当前环境缺少启用 CGO 的 GCC 工具链）、长稳、压力、fuzz、弱网和故障注入。
- 局域网/公网 Relay + RDP 端到端。

这些项目在完成前不得标记为 Verified。
