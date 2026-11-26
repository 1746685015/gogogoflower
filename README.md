# Remote Desktop Course Project

这是一个按课程实施方案推进的 Win32/C++ + Go 远程协助系统。M0-M5 的同机核心闭环已自动验收；M6 高级能力已完成代码与本机核心测试，涉及双机、双显示器、登录启动和老师验收边界的项目仍如实保留外部验收状态。

日常使用打开 `remote_desktop.exe`。已配置中继的设备会自动上线。主控输入九位设备识别码和验证码，再选「远程桌面」或「远程文件」。桌面会话默认进入全屏。独立文件会话需要两端和中继支持文件模式。

双方使用支持白板的桌面端时，主控取得键鼠权限后可从窗口或全屏工具栏点「白板」，在远程画面上按住鼠标左键画标记。被控端在共享屏幕上同步看到笔迹。「清空白板」清除两端标记，「结束白板」恢复鼠标操作。被控端可在主界面点「撤销控制」，使对方回到仅观看状态。笔迹通过现有加密桌面会话同步。结束会话、撤销控制或更换被控端共享屏幕时会关闭白板。

在远程文件窗口，左栏显示本机目录，右栏显示被控端授权读取的目录。按住 Ctrl 或 Shift 可多选文件与文件夹。点击上传或下载按钮，或把选中的项目拖到另一栏。也可以从资源管理器直接拖到右栏上传。拖到文件夹行会选用该文件夹，其余位置使用当前目录。上传时，被控端需要授权在选中的目标目录新增内容。传输保留文件夹层级和空目录，验证 SHA-256 后才提交成品。遇到同名目标会保留原文件，后续任务继续传输。失败项保存在队列中，选中后可点击「重试选中」。断线后重新连接，浏览原授权目录并点「开始／继续」，接收端从与当前内容匹配的断点继续。

远程文件窗口的「传输历史」和主界面「设备和记录」里的「文件传输历史」都能查看本机最近 200 条队列传输结果。记录包含本地结束时间、对方识别码、文件或文件夹名称、方向、结果和已确认字节数。重新连接或重启程序后仍可查看。

主界面的「设备和记录」可以收藏常用设备、查看本机发起的连接结果并带回识别码与连接方式。会话内的「连接详情」显示 RTT、估算丢包或重传率、上下行速率，桌面会话还显示可见画面的采样刷新率。通过「Linux SSH／SFTP」可用 Windows 的 OpenSSH 客户端直接连接可达的 Linux SSH 服务，进行命令行管理或 SFTP 文件操作。

新生成的临时验证码为 13 位，一次有效，最长五分钟。新生成的长期验证码为 16 位，保存在 Windows 凭据管理器。旧的长期验证码仍可使用到主动更换。新版主控也接受旧被控端显示的十六进制识别码。关闭连接详情窗口仍可接收，退出程序或停止接收则结束连接。

发布时向 `tools/package-release.ps1` 传入 `-RelayAddress` 和可选的 `-RelayPort` 即可预配中继。受信任 CA 签发的域名证书随系统信任校验，私有测试证书可另传 `-RelayCertificateSha256`。未预配的构建可在应用的中继设置中配置。

## 当前状态

| 能力 | 状态 | 已有证据 |
| --- | --- | --- |
| 仓库、CI、文档骨架 | Verified | 本仓库文件及需求追踪矩阵 |
| Go 控制协议与消息分帧 | Verified | 单元测试、畸形帧与长度限制测试 |
| HELLO/能力协商 | Verified core | TLS 后首帧协商 app protocol v2、角色、能力位、nonce 与最大帧；不兼容端点结构化拒绝 |
| 连接阶段与 KCP 指标 | Verified core | TCP/TLS/HELLO/配对分阶段耗时和错误码；KCP 包、字节、拒绝及队列快照 |
| Server 注册、Client 配对 | Verified | Relay 集成测试 |
| 会话 ID 校验与双向数据帧转发 | Verified | 双向转发和 session mismatch 测试 |
| Graceful shutdown、配对/空闲/写超时 | Verified | 超时错误码与关停集成测试 |
| 心跳、半关闭、多会话隔离 | Verified | PING/PONG、CloseWrite、并发 session 测试 |
| RDP Sharing Session / invitation | Verified on this machine | x64/x86 回环探针 |
| Viewer COM 创建与本机 invitation 接受 | Verified on this machine | x64/x86 回环探针 |
| Client/Server 原生图形 UI | Verified on this machine | x64/x86 启停烟测、后台 Relay 联调 |
| C++ Client/Server 与 Go Relay 配对 | Verified on this machine | 双端真实 TCP 配对探针 |
| TLS 控制面与 Relay 身份 | Verified on this machine | Go `crypto/tls`、Win32 Schannel、系统信任/测试证书固定、错误指纹拒绝 |
| 一次性配对令牌 | Verified on this machine | CNG 256-bit 随机数、默认 300 秒/1 次、Relay 原子消费、在线轮换、重用/过期拒绝 |
| 长期设备身份与撤销 | Verified core | CNG 持久化 ECDSA P-256、临时 ECDH 签名、首次 SAS 固定指纹、已知设备提示、信任列表/撤销 |
| Relay/kturn 资源治理 | Verified core | 全局/单 IP 连接、全局/单 Server/单 Client IP 会话、认证退避、单 Route UDP 包/字节令牌桶 |
| kturn UDP/KCP 数据面 | Verified core | 认证 Route、官方 KCP、AES-256-GCM、重放窗口、丢包下 128 KiB 双向流 |
| 受控 TLS/TCP 降级 | Verified core | KCP 就绪失败后撤销旧 route、替换 session、重新认证 Viewer；不继承控制权 |
| E2E 临时密钥认证 | Verified core / UI acceptance pending | P-256 commit/reveal、人工六位码、HKDF 方向密钥、确认 MAC；独立安全评审待完成 |
| Relay 承载真实 RDP 字节流 | Verified on this machine | 自定义 transport 单元测试、双进程探针、三轮 UI 闭环 |
| invitation 安全转发 | Verified on this machine | Server-only `INVITATION` 控制帧与权限测试 |
| Client 内嵌 Viewer | Verified on this machine | `AtlAxWin` ActiveX 宿主与 UI 集成验收 |
| 观看/键鼠权限切换 | Verified on this machine | Server 明确授权与暂停，默认只读 |
| Server 管理员重启 | Implemented / UAC acceptance pending | 本机 UAC 前停止旧会话，使用新令牌重新配对；权限指示与菜单限制已烟测 |
| 两个 Client 同时观看 | Verified on this machine | 两个独立 Viewer、唯一 session ID 与 RDP transport |
| 单控制者仲裁与切换 | Verified on this machine | A 获权、B 拒绝、A 释放、B 获权、撤销与断开隔离 |
| 授权命令任务 | Verified on this machine | Server 明确确认、输出/退出码、超时/取消、JSONL 审计 |
| 双向文件任务 | Verified on this machine | 48 KiB 分块、ACK 偏移、断点续传、取消、SHA-256 校验 |
| 交互终端 | Verified core / UI acceptance pending | 持续 `cmd.exe`、分块输出、退出码、15 分钟默认超时、Job Object 中断 |
| 同意式诊断 / AI 辅助入口 | Implemented | Server 逐次确认、内容有界、Client 人工复核；不会自动执行 AI 建议 |
| 多显示器共享区域切换 | Implemented | 显示器枚举、单屏/完整虚拟桌面切换、`WM_DISPLAYCHANGE` 刷新 |
| 可见会话录屏 | Verified core | 用户选路径与确认、5 FPS AVI、磁盘余量检测、停止后文件完整性测试 |
| 文件映射等价能力 | Implemented / boundary confirmation required | 单会话授权根目录、路径穿越拒绝、列表和校验下载；不冒充盘符映射 |
| 用户选择备份上传 | Verified core | 流式 `.rdsbackup`、范围/容量确认、现有 SHA-256 续传通道 |
| Relay 端点 / 可见常驻 | Implemented | Credential Manager 只保存地址/端口，启动时生成新令牌；可启停 HKCU 登录启动 |
| VS 远程调试 | Implemented / external verification required | 可构建目标、只读前置检查和断点/单步/变量工作流 |
| 局域网/公网双机闭环 | Not Tested | 仍需独立机器和安全部署前置条件 |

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
go run ./cmd/testcert -output-directory ../out/dev-tls
./relay.exe -address 127.0.0.1:39090 `
  -tls-cert ../out/dev-tls/relay-test-cert.pem `
  -tls-key ../out/dev-tls/relay-test-key.pem
```

Relay/kturn 控制 listener 默认要求 TLS 证书和私钥，缺失时拒绝启动。Win32 端默认使用 Schannel
系统信任、主机名、有效期、服务器用途和撤销检查；上面的自签名证书只能用于本机测试，自动化脚本会通过
`RDS_RELAY_CERT_SHA256` 固定其精确 SHA-256 指纹。生产环境禁止使用测试证书或测试指纹模式。

控制面使用 TLS，配对使用 256-bit 短期限次令牌；KCP payload 使用临时 ECDH 密钥，并由不可导出的长期
设备密钥签名。当前版本已有单进程连接、会话与 UDP Route 配额。公网双机、证书运维、独立密码协议审计、
跨实例共享限流和生产容量数据仍待验证。

Win32 可设置 `RDS_TRANSPORT_MODE=auto|kcp|tcp`，默认自动选择；强制 KCP 时不允许 TCP 降级。
降级会重建 RDP 会话，并重新申请控制授权。绑定失败或持续无 ACK 默认 15 秒超时。UDP 映射变化使用
带 MAC 的五秒挑战/应答重新绑定，五秒 HELLO 保活；控制 TCP 连接断开仍需重新连接。

`RDS_RDP_BACKEND=auto|direct|loopback` 设置初始 RDP 后端。默认自动协商，双方允许时优先 Loopback。
Windows 10 及以上可在断开后从 **Session** 菜单选择 Direct COM，再用新令牌配对。
Loopback 使用临时回环端口、进程归属校验和受限 XML DOM。两种后端共用 TLS/KCP、认证和权限状态机。
可运行 `tools/test-rdp-transport-integration.ps1 -Backend loopback [-Kcp]` 验证。

双方支持 `KEY_ROTATION` 时，KCP 方向密钥每 30 分钟、1 GiB 或 2²⁰ 包触发 HKDF 更新，认证 ACK 后切换。
旧接收 epoch 最多保留 3 秒，15 秒确认失败进入传输恢复。可用 `-Kcp -RotateKeys -RebindDataPort
-LeaseHoldSeconds 20` 同时验证续租、换密钥和 NAT 映射变化。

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
./tools/test-kturn-control-integration.ps1
./tools/test-ui-smoke.ps1
./tools/test-rdp-transport-integration.ps1
./tools/test-ui-rdp-integration.ps1 -Iterations 3
./tools/test-ui-rdp-integration.ps1 -Iterations 3 -ClientCount 2
./tools/test-ui-rdp-integration.ps1 -ClientCount 2 -ControlLeaseSeconds 2
./tools/test-task-channel-integration.ps1
./tools/test-ui-rdp-integration.ps1 -TestTasks
./tools/check-vs-remote-debug.ps1 -SkipDebuggerCheck
```

Relay 联调脚本会生成短期测试证书并启动本机 Go Relay，以独立 Server/Client 完成真实 TLS 配对；
同时验证无证书启动和错误证书指纹均 fail closed。kturn 脚本验证 TLS 控制 listener 与 UDP 数据 listener
可同时启动。RDP transport 探针验证协议字节双向流动；UI 集成脚本进一步验证 Viewer ActiveX、
已认证参与者、控制授权/撤回和优雅退出。测试配对凭证仅为固定的非秘密测试值，不会进入日志。

## M3 可视证据

下图由同一套 UI 集成脚本生成；一次性令牌已由密码控件遮蔽。Client 图中的空白区域是 `PrintWindow` 对 ActiveX 图形表面的捕获限制，自动化测试另外验证了 `AtlAxWin` 子窗口和 Server 已认证参与者。

![Server permission evidence](docs/evidence/m3-server-permission.png)

![Client Viewer evidence](docs/evidence/m3-client-viewer.png)

## M4 可视证据

双 Client 模式会验证两个 session 隔离、唯一控制者、冲突拒绝、释放后切换，以及一个 Client 退出不影响另一个。截图中的日志显示两个匿名 session 派生的 Viewer 名称；测试令牌仍被遮蔽。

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
- [老师架构差距与公网优化清单](docs/teacher-architecture-gap-and-optimization-checklist.md)
- [需求追踪矩阵](docs/requirements-traceability.md)
- [测试计划](docs/test-plan.md) / [测试报告](docs/test-report.md)
- [部署说明](docs/deployment.md)
- [VS 远程调试工作流](docs/vs-remote-debugging.md)

## License

MIT，详见 [LICENSE](LICENSE)。
