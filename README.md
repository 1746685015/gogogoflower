# Remote Desktop Course Project

这是一个按课程实施方案推进的 Win32/C++ + Go 远程协助系统。本机集成测试覆盖桌面、键鼠授权、批处理、交互终端、诊断和双向文件。Win7 SP1、跨机调试、双显示器和公网表现见验收矩阵。

日常使用打开 `remote_desktop.exe`。已配置中继的设备启动后两端均自动上线，无需手动点击「恢复接收」。主控输入九位设备识别码和 6 位验证码，可选择三种连接模式：
- **远程桌面**：通过 Windows 原生 `IRDPSRAPI*` + Go 中转建立加密远程桌面，窗口打开后可切换全屏；全屏时工具栏自动收纳为顶部居中浮窗收纳篮（支持展开、收起、固定及快捷触发画质/去壁纸/光标/切屏/传文件/终端/AI诊断/录屏/白板/详情/退出全屏/断开）。会话进行中按 `Esc` 或关闭主控启动窗不会中断远控（启动窗自动隐藏并在断开后恢复），关闭远控窗前会二次确认。
- **文件传输 ▾**：集成「免远端授权直传（全磁盘免确认，含 C 盘）」与「需远端授权安全模式（由被控端确认目录与上传）」两种策略；桌面会话内点击「传文件」亦直接全磁盘免确认直传。
- **纯终端/AI**：纯 TLS 加密终端、AI 诊断与文件传输通道，**无需 RDP 组件、无需 UDP/KCP**；桌面模式下若检测到系统缺失 RDP 组件（如精简版 Windows/PE），亦会自动降级至此应急通道。

会话顶部工具栏与底部指令抽屉集成 **「AI诊断」**、**「复制AI提示词」** 与 **「发.bat」**：点击「AI诊断」经被控端本机确认后采集脱敏的系统版本、CPU/内存/磁盘、网卡 IP、关键服务、Top-10 内存进程、显示器/DPI 与 RDP DLL 状态；点击「复制AI提示词」一键导出包含诊断快照、链路实时指标与最近终端日志的 Markdown 文本到剪贴板，便于直接粘贴给外部 AI 工具协助远程开发与排障；点击「发.bat」可直接将命令栏内容通过 RDP 虚拟通道侧信道下发，或选取本地 `.bat`/`.cmd` 脚本远程执行。

双方使用支持白板的桌面端时，主控取得键鼠权限后可从窗口或全屏工具栏点「白板」，在远程画面上按住鼠标左键画标记。被控端在共享屏幕上同步看到笔迹。「清空白板」清除两端标记，「结束白板」恢复鼠标操作。被控端可在主界面点「撤销远控权」，使对方回到仅观看状态。笔迹通过现有加密桌面会话同步。结束会话、撤销控制或更换被控端共享屏幕时会关闭白板。

在远程文件窗口，使用「上传文件」「下载文件」和「传输队列」三个页签。按住 Ctrl 或 Shift 可多选文件和文件夹，点击上传或下载，或将所选项目拖到当前页的目标目录栏。资源管理器拖入文件可上传到当前远程目录，拖到可见的远程文件夹行可选用该子目录。传输保留文件夹层级和空目录，验证 SHA-256 后提交。遇到同名目标会保留原文件，后续任务继续。失败项可在队列中按需重试。断线后连回同一设备，重新浏览原授权目录并点「开始／继续」。

远程文件窗口的「传输历史」和主界面「文件传输历史」都能查看本机最近 200 条队列传输结果。记录包含本地结束时间、对方识别码、文件或文件夹名称、方向、结果和已确认字节数。重新连接或重启程序后仍可查看。

主界面的「设备与记录」可以收藏常用设备、查看本机发起的连接结果并带回识别码与连接方式。会话内的「连接详情」显示 RTT、估算丢包或重传率、上下行速率、通道滞后与被控端生效画质模式，桌面会话还显示可见画面的采样刷新率。主界面的「SSH / SFTP」通过 Windows OpenSSH 客户端连接已配置 SSH 的 Windows 或 Linux，支持在系统之外连接任意 SSH 主机。

新生成的临时验证码与长期验证码均为 **6 位**（隐藏时显示 6 个圆点 `●●●●●●`，点击「显示」时按 `XXX XXX` 分组展示）：临时验证码一次有效、最长五分钟，消费或过期后自动轮换并保持在线；长期验证码保存在当前用户的 Windows 凭据管理器中。旧版已保存的 8/16/24 位长期码会在启动或切换策略时自动升级为 6 位。使用九位识别码连接时，两端应使用兼容的握手版本。

发布时向 `tools/package-release.ps1` 传入 `-RelayAddress` 和可选的 `-RelayPort` 即可预配中继。受信任 CA 签发的域名证书随系统信任校验，私有测试证书可另传 `-RelayCertificateSha256`。未预配的构建可在应用的中继设置中配置。

## 当前状态

| 能力 | 状态 | 已有证据 |
| --- | --- | --- |
| 仓库结构、构建与文档骨架 | Verified | 本仓库源码、CMake 预设及需求追踪矩阵 |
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
| 交互终端与纯 TLS 应急通道 | 本机核心与协议测试通过 | 桌面会话内 `cmd.exe`、纯 TLS「纯终端/AI」模式（无需 RDP/UDP）、RDP 缺失自动降级、跨盘 `cd /d` 与 `cls` |
| 同意式 AI 诊断与提示词导出 | 本机单测通过 | Server 逐次确认、采集 OS/CPU/内存/磁盘/网卡/服务/Top-10 进程/显示/RDP DLL 脱敏快照、一键复制 Markdown AI 提示词；绝不自动执行 |
| 多显示器共享区域切换 | Verified | 显示器枚举、单屏/完整虚拟桌面切换、工具栏可用性联动与 `WM_DISPLAYCHANGE` 刷新，双屏实机验证 |
| 可见会话录屏 | Verified (x64/x86) | 优先 Media Foundation MP4（H.264 视频 + AAC 音频，x64/x86 实测解码校验通过），Win7 无硬编自动回退 VFW `MSVC` AVI；含光标、磁盘余量检测与 UAC 帧保持 |
| 文件映射等价能力 | Verified | 本地窗口浏览对方授权根目录及子目录，支持免授权全盘直传与需授权安全模式 |
| 用户选择备份上传 | Verified core | 流式 `.rdsbackup`、范围/容量确认、现有 SHA-256 续传通道 |
| Relay 端点与常驻 | Verified | 启动自动上线、每用户登录启动、6 位临时/长期验证码（Windows 凭据管理器） |
| VS 远程调试 | Implemented / external verification required | 可构建目标、只读前置检查和断点/单步/变量工作流 |
| 公网双机与弱网实测 | Verified (ECS + 8 套仿真) | 公网 ECS `kturn`（TLS + UDP/KCP）下完成 Win7 ↔ Win11 实机互控：RTT `57–60 ms`、高动态 1080p 下行 `24–42 Mbps`、`95%+` 时段丢包 `0.0%–0.5%`、可见刷新 `10–18.9 fps`、回显 `58–278 ms`（4 分钟高负载峰值 `466 ms`）；8 套 KCP 仿真覆盖令牌桶限速、动态升降速、4 秒断流 `310 ms` 恢复与 C5 15% 随机丢包弱网 |

状态定义见 [需求追踪矩阵](docs/requirements-traceability.md)。只有实际运行过验收步骤的项目才标记为 Verified。

## 目录

- `desktop-win32/`：统一桌面端主程序 `remote_desktop.exe`（集主控/被控/工具栏/文件/终端/诊断于一体）。
- `common-win32/`：COM/BSTR、Relay 协议与 TLS 连接、KCP 拥塞控制适配（`kcp_adapter.cpp`）、AEAD 加密、回环桥接、录屏与原生 Win32 UI 公共模块。
- `server-win32/`：被控端 `IRDPSRAPISharingSession` 会话共享、16 位位图兼容回退、闭环采集节拍控制与独立 Server 入口。
- `client-win32/`：主控端 `IRDPSRAPIViewer` 嵌入、能力检测、连接详情遥测与独立 Client 入口。
- `relay-go/`：独立部署的 Go 中转服务端（`cmd/kturn` TLS 控制面 + UDP/KCP 数据面，`cmd/relay` 基础 TCP 中继）、协议、资源治理与单元测试。
- `third_party/kcp/`：固定版本的官方 `skywind3000/kcp`（C 源码，零侵入修改）。
- `deploy/`：Linux `systemd` 服务单元与 `kturn.env.example` 部署配置模板。
- `tools/`：发布打包（`package-release.ps1`）与端到端自动化联调脚本。
- `tests/`：核心/协议单元测试（`tests/protocol/`，共 35 项 CTest）、集成探针（`tests/integration/`）与本机回环验收探针（`tests/acceptance/`）。
- `docs/`：架构、协议、安全威胁模型、部署说明、兼容性记录、需求追踪矩阵与测试证据。

## 依赖清单（C2 / C3 工程约束）

- **Windows 桌面端**：100% 原生 Win32 API + 系统 COM（`IRDPSRAPI*`、Schannel、CNG、WinHTTP、`comctl32`），**零 Qt / MFC / DuiLib 等第三方 UI 库**；Release 采用静态 `/MT` CRT，目标子系统 `6.01`（Win7+ x86/x64），Win8+/Media Foundation/WASAPI 均通过运行期动态加载按需启用并自动降级，免装 VC++ 运行库。
- **第三方源码依赖**：仅 `third_party/kcp/`（纯 C 轻量级 ARQ 协议栈，零修改）。
- **Go 中转服务端（`relay-go/`）**：100% Go 标准库，**零外部 Go 第三方模块**。

## 构建 Relay / kturn

要求 Go 1.27.3 或兼容版本：

```powershell
cd relay-go
go test ./...
go vet ./...
go build ./cmd/kturn
go build ./cmd/relay
go run ./cmd/testcert -output-directory ../out/dev-tls
./kturn.exe `
  -control-address 127.0.0.1:50031 `
  -data-address 127.0.0.1:50033 `
  -data-public-address 127.0.0.1:50033 `
  -health-address 127.0.0.1:50034 `
  -tls-cert ../out/dev-tls/relay-test-cert.pem `
  -tls-key ../out/dev-tls/relay-test-key.pem
```

Relay/kturn 控制 listener 默认要求 TLS 证书和私钥，缺失时拒绝启动。Win32 端默认使用 Schannel
系统信任、主机名、有效期、服务器用途和撤销检查；上面的自签名证书只能用于本机测试，自动化脚本会通过
`RDS_RELAY_CERT_SHA256` 固定其精确 SHA-256 指纹。生产环境应使用受信任 CA 证书并配合 `deploy/linux/kturn.service` 常驻部署（详见 [部署说明](docs/deployment.md)）。

控制面使用 TLS，配对使用 256-bit 短期限次令牌；KCP payload 使用临时 ECDH 密钥，并由不可导出的长期
设备密钥签名。当前版本已有单进程连接、会话与 UDP Route 令牌桶配额，并在公网 ECS 上完成 Win7 ↔ Win11 实机互控与 8 套 KCP 弱网/限速仿真验证；独立第三方密码协议审计与跨实例分布式共享限流属于后续生产规模扩展项。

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

## 构建 Windows 桌面端

要求 Visual Studio 2022 C++ 桌面工具、Windows SDK 与 CMake 3.23+：

```powershell
cmake --preset windows-x64
cmake --build --preset windows-x64-release

cmake --preset windows-x86
cmake --build --preset windows-x86-release
```

运行统一桌面端主程序（集主控/被控于一体，支持 Win7+ x64/x86）：

```powershell
./out/build/windows-x64/desktop-win32/Release/remote_desktop.exe
./out/build/windows-x86/desktop-win32/Release/remote_desktop.exe
```

如需独立运行分离式探针或早期 M2 分离图形程序：

```powershell
./out/build/windows-x64/Release/rdp_loopback_probe.exe
./out/build/windows-x64/server-win32/Release/remote_server.exe
./out/build/windows-x64/client-win32/Release/remote_client.exe
```

`rdp_viewer_probe --connect-stdin` 可从标准输入接收 invitation；不要把 invitation 放到命令行、日志、截图或仓库中。

运行自动化验收（Release 单元测试 34/34，另有录屏媒体校验 `screen_recorder_tests`）：

```powershell
ctest --test-dir out/build/windows-x64 -C Release -E screen_recorder_tests --output-on-failure
ctest --test-dir out/build/windows-x86 -C Release -E screen_recorder_tests --output-on-failure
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

- Windows 11 (Microsoft Windows 10.0.26200, x64) 与 Windows 7 SP1 (x86/x64) 实机互控，公网阿里云 ECS Linux `kturn` 中继。
- Visual Studio Community 2022 17.14，MSVC 19.44（静态 `/MT`，PE 子系统 `6.01`，Release 0 警告）。
- Windows SDK 10.0.22621.0，CMake 3.28.1，Go 1.27.3。

更详细的系统兼容边界与限制见 [兼容性记录](docs/compatibility.md) 与 [已知限制](docs/known-limitations.md)。

## 文档入口

- [架构](docs/architecture.md)
- [控制协议](docs/protocol.md)
- [安全威胁模型](docs/security-threat-model.md)
- [架构对照与公网优化清单](docs/teacher-architecture-gap-and-optimization-checklist.md)
- [需求追踪矩阵](docs/requirements-traceability.md)
- [测试计划](docs/test-plan.md) / [测试报告](docs/test-report.md)
- [部署说明](docs/deployment.md)
- [VS 远程调试工作流](docs/vs-remote-debugging.md)

## License

MIT，详见 [LICENSE](LICENSE)。
