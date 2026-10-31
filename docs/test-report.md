# 测试报告

测试日期：2026-10-30（Asia/Shanghai）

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
| RDP transport unit | PASS | buffer、待定/缓冲读取、异步完成和关闭契约 |
| Relay invitation authorization | PASS | Server 转发；Client 伪造返回 `NOT_AUTHORIZED` |
| RDP transport integration | PASS | 独立进程双向交换真实 RDP 会话字节并优雅关闭 |
| Client/Server RDP UI integration | PASS | Viewer ActiveX、参与者、授权/暂停、连续三轮重连 |
| UI visual screenshot | PASS | UI 集成脚本生成 Server 权限与 Client Viewer 截图；KEY 已遮蔽 |
| Relay one-to-many session unit/integration | PASS | 同一 Server 两个 session、双向定向、单 Client 清理隔离 |
| Two-Viewer RDP UI integration | PASS | 两个 Viewer 同时认证并保持独立 transport |
| Single-controller arbitration | PASS | A 获权、B 拒绝、A 释放、B 获权、Server 撤销 |
| Participant disconnect isolation | PASS | 当前控制者退出后另一 Viewer 保持 RDP/Relay 连接，并成功重新取得控制 |
| Control lease timeout | PASS | 测试配置 2 秒，超时自动撤销并通知 Client；默认 300 秒 |
| M4 repeated lifecycle | PASS | 双 Client 完整仲裁与退出流程连续三轮 |
| M4 visual screenshot | PASS | Server 双参与者日志与 Client 权限状态；KEY 已遮蔽 |

## 结果解释

M3/M4 UI 集成证明当前机器上的两个独立 Client 与一个 Server 能经 Go Relay 同时完成 RDP 认证。Server 能按匿名 session 派生名称识别参与者，并保证最多一个 attendee 为 `INTERACTIVE`。自动化覆盖冲突拒绝、释放、切换、撤销和一个参与者退出后的隔离。由于没有人工视觉录像和实际输入事件，本报告不把“持续画面质量”或“键鼠动作效果”标为完全验收；也不把同机 Relay 误写成双机或公网结果。

## 未执行

- Windows 7/其他机器。
- GUI Viewer 的人工画面持续性与真实键鼠事件。
- 三个以上 Viewer、基于时间的控制租约和长时间多人压力。
- Go race（当前环境缺少启用 CGO 的 GCC 工具链）、长稳、压力、fuzz、弱网和故障注入。
- 局域网/公网 Relay + RDP 端到端。

这些项目在完成前不得标记为 Verified。
