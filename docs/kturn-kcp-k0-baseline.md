# K0 TCP 基线冻结报告

测试日期：2026-11-05（Asia/Shanghai）

## 版本

- 基线 commit：`aa3582301fda91f560b2629cbfbfb8e3c223606d`
- 本地 annotated tag：`m6-tcp-baseline`
- 基线含义：M6 完成后的 framed TCP-only 主路径，尚未包含 KCP Endpoint。

## 已执行

| 检查 | 结果 | 说明 |
| --- | --- | --- |
| `go test ./...` | PASS | 含新增 UDP data plane 单元/集成测试及原有 Relay 测试 |
| `go vet ./...` | PASS | Go 静态检查 |
| x64 Debug build | PASS | 现有 Client/Server/测试目标 |
| x64 Debug CTest | PASS | 8/8 |
| x86 Debug build | PASS | 现有 Client/Server/测试目标 |
| x86 Debug CTest | PASS | 8/8 |
| x64 Release build | PASS | 全部目标 |
| x86 Release build | PASS | 全部目标 |

## 当前 TCP 基线能力

- REGISTER/CONNECT、随机 128-bit session、PING/PONG、配对/空闲超时和清理。
- RDP invitation 与真实 RDP 字节使用 framed TCP Relay。
- 一个 Server 对多个 Viewer、唯一控制者和断开隔离。
- 命令、文件、终端、诊断、远程浏览、备份和录屏工作流。
- TCP fallback 目前就是唯一正式数据路径，升级期间不得删除。

## 尚未获得的基线证据

- 独立双机、局域网和公网连接。
- W0-W9 弱网与故障注入原始数据。
- RDP 首帧、输入反馈、P50/P95/P99、CPU、内存、句柄和线程趋势。
- 8 小时长稳测试。
- Windows 7 和受限环境运行证据。

这些项目保持 `Not Started` 或 `External verification required`，不能因本次构建通过而升级状态。

## 升级门禁

后续每个 kturn/KCP 切片必须重新执行 Go 全量测试和相关 C++ 回归。任何失败都回退到
`m6-tcp-baseline` 对照定位；不得用未完成的 UDP/KCP 路径替换当前 TCP 默认路径。
