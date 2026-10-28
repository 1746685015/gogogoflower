# Remote Desktop Course Project

这是一个按课程实施方案推进的 Win32/C++ + Go 远程协助系统。当前提交完成了 M0 技术可行性验证，并实现了可测试的 M1 Relay；完整 UI、跨网 RDP 隧道、权限审批、文件传输等功能仍按里程碑继续开发。

## 当前状态

| 能力 | 状态 | 已有证据 |
| --- | --- | --- |
| 仓库、CI、文档骨架 | Verified | 本仓库文件及需求追踪矩阵 |
| Go 控制协议与消息分帧 | Verified | 单元测试、畸形帧与长度限制测试 |
| Server 注册、Client 配对 | Verified | Relay 集成测试 |
| 会话 ID 校验与双向数据帧转发 | Verified | 双向转发和 session mismatch 测试 |
| Graceful shutdown、配对/空闲/写超时 | Verified | 超时错误码与关停集成测试 |
| 心跳、半关闭、多会话隔离 | Verified | PING/PONG、CloseWrite、并发 session 测试 |
| RDP Sharing Session / invitation | Verified on this machine | x64/x86 回环探针 |
| Viewer COM 创建与本机 invitation 接受 | Verified on this machine | x64/x86 回环探针 |
| 原生图形 UI 与跨网远控闭环 | Not Started | 后续 M2/M3 |
| 多人控制权、文件、命令、录屏 | Not Started | 后续 M4-M6 |

状态定义见 [需求追踪矩阵](docs/requirements-traceability.md)。只有实际运行过验收步骤的项目才标记为 Verified。

## 目录

- `relay-go/`：TCP Relay、协议、会话管理与自动化测试。
- `common-win32/`：COM/BSTR 的 RAII 公共代码。
- `server-win32/`：RDP Sharing 主机可行性原型。
- `client-win32/`：RDP Viewer 可行性原型。
- `tests/acceptance/`：不输出 invitation 的本机回环探针。
- `docs/`：架构、协议、安全、部署、兼容性和测试证据。

## 构建 Relay

要求 Go 1.27.3 或兼容版本：

```powershell
cd relay-go
go test ./...
go vet ./...
go build ./cmd/relay
./relay.exe -address 127.0.0.1:39090
```

默认仅监听回环地址。公网使用前必须增加服务端身份认证和传输加密，不能把配对 KEY 当作唯一安全边界。

## 构建 Windows 原型

要求 Visual Studio 2022 C++ 桌面工具、Windows SDK 与 CMake 3.23+：

```powershell
cmake --preset windows-x64
cmake --build --preset windows-x64-debug
cmake --build --preset windows-x64-release

cmake --preset windows-x86
cmake --build --preset windows-x86-debug
cmake --build --preset windows-x86-release
```

运行不泄露凭证的探针：

```powershell
./out/build/windows-x64/server-win32/Debug/rdp_host_probe.exe
./out/build/windows-x64/client-win32/Debug/rdp_viewer_probe.exe
./out/build/windows-x64/Debug/rdp_loopback_probe.exe
```

`rdp_viewer_probe --connect-stdin` 可从标准输入接收 invitation；不要把 invitation 放到命令行、日志、截图或仓库中。

## 已验证环境

- 运行时报告：Microsoft Windows 10.0.26200，x64。
- Visual Studio Community 2022 17.14.42，MSVC 19.44.35229。
- Windows SDK 10.0.22621.0。
- CMake 3.28.1。
- Go 1.27.3 windows/amd64。

这不代表已经支持全部 Windows 7+ 或全部 x86/x64 环境。准确边界见 [兼容性记录](docs/compatibility.md) 与 [已知限制](docs/known-limitations.md)。

## 文档入口

- [架构](docs/architecture.md)
- [控制协议](docs/protocol.md)
- [安全威胁模型](docs/security-threat-model.md)
- [需求追踪矩阵](docs/requirements-traceability.md)
- [测试计划](docs/test-plan.md) / [测试报告](docs/test-report.md)
- [部署说明](docs/deployment.md)

## License

MIT，详见 [LICENSE](LICENSE)。
