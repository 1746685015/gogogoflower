# Remote Desktop Course Project

这是一个按课程实施方案推进的 Win32/C++ + Go 远程协助系统。当前已完成 M0-M5：同机 Relay 端到端 RDP、多 Viewer 独立隧道、单控制者仲裁、授权命令任务和可续传文件任务均已自动验收。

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
| Client/Server 原生图形 UI | Verified on this machine | x64/x86 启停烟测、后台 Relay 联调 |
| C++ Client/Server 与 Go Relay 配对 | Verified on this machine | 双端真实 TCP 配对探针 |
| Relay 承载真实 RDP 字节流 | Verified on this machine | 自定义 transport 单元测试、双进程探针、三轮 UI 闭环 |
| invitation 安全转发 | Verified on this machine | Server-only `INVITATION` 控制帧与权限测试 |
| Client 内嵌 Viewer | Verified on this machine | `AtlAxWin` ActiveX 宿主与 UI 集成验收 |
| 观看/键鼠权限切换 | Verified on this machine | Server 明确授权与暂停，默认只读 |
| 两个 Client 同时观看 | Verified on this machine | 两个独立 Viewer、唯一 session ID 与 RDP transport |
| 单控制者仲裁与切换 | Verified on this machine | A 获权、B 拒绝、A 释放、B 获权、撤销与断开隔离 |
| 授权命令任务 | Verified on this machine | Server 明确确认、输出/退出码、超时/取消、JSONL 审计 |
| 双向文件任务 | Verified on this machine | 48 KiB 分块、ACK 偏移、断点续传、取消、SHA-256 校验 |
| 局域网/公网双机闭环 | Not Tested | 仍需独立机器和安全部署前置条件 |
| 录屏与高级扩展 | Not Started | 后续 M6 |

状态定义见 [需求追踪矩阵](docs/requirements-traceability.md)。只有实际运行过验收步骤的项目才标记为 Verified。

## 目录

- `relay-go/`：TCP Relay、协议、会话管理与自动化测试。
- `common-win32/`：COM/BSTR、Relay 协议/连接和原生 UI 公共代码。
- `server-win32/`：RDP Sharing 主机探针和 Server 图形程序。
- `client-win32/`：RDP Viewer 探针和 Client 图形程序。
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

运行 M2 图形程序：

```powershell
./out/build/windows-x64/server-win32/Debug/remote_server.exe
./out/build/windows-x64/client-win32/Debug/remote_client.exe
```

运行自动化验收：

```powershell
ctest --test-dir out/build/windows-x64 -C Debug --output-on-failure
./tools/test-relay-integration.ps1
./tools/test-ui-smoke.ps1
./tools/test-rdp-transport-integration.ps1
./tools/test-ui-rdp-integration.ps1 -Iterations 3
./tools/test-ui-rdp-integration.ps1 -Iterations 3 -ClientCount 2
./tools/test-ui-rdp-integration.ps1 -ClientCount 2 -ControlLeaseSeconds 2
./tools/test-task-channel-integration.ps1
./tools/test-ui-rdp-integration.ps1 -TestTasks
```

Relay 联调脚本会构建并启动本机 Go Relay，以独立 Server/Client 完成真实 TCP 配对。RDP transport 探针验证协议字节双向流动；UI 集成脚本进一步验证 Viewer ActiveX、已认证参与者、控制授权/撤回和优雅退出，并连续运行三轮。测试配对凭证仅为固定的非秘密测试值，不会进入日志。

## M3 可视证据

下图由同一套 UI 集成脚本生成；配对 KEY 已由密码控件遮蔽。Client 图中的空白区域是 `PrintWindow` 对 ActiveX 图形表面的捕获限制，自动化测试另外验证了 `AtlAxWin` 子窗口和 Server 已认证参与者。

![Server permission evidence](docs/evidence/m3-server-permission.png)

![Client Viewer evidence](docs/evidence/m3-client-viewer.png)

## M4 可视证据

双 Client 模式会验证两个 session 隔离、唯一控制者、冲突拒绝、释放后切换，以及一个 Client 退出不影响另一个。截图中的日志显示两个匿名 session 派生的 Viewer 名称；配对 KEY 仍被遮蔽。

![Server multi-client arbitration evidence](docs/evidence/m4-server-multi-client.png)

![Client controller evidence](docs/evidence/m4-client-controller.png)

## M5 可视证据

命令任务必须由 Server 用户逐次确认；自动化使用显式测试开关代替弹窗点击。审计日志只记录时间、角色、匿名 session 前缀、请求 ID 和结果，不记录命令内容或文件内容。

![Server task approval evidence](docs/evidence/m5-server-task-approval.png)

![Client task result evidence](docs/evidence/m5-client-task-result.png)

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
