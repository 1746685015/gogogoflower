# Windows 兼容性与虚拟机验收

## 2026-10-28 实测环境

| 项目 | 实测值 |
| --- | --- |
| Windows 版本与架构 | 10.0.26200，x64 |
| Visual Studio | Community 2022 17.14.42 |
| MSVC 与 SDK | 19.44.35229，Windows SDK 10.0.22621.0 |
| CMake 与 Go | CMake 3.28.1，Go 1.27.3 windows/amd64 |

该环境已有 x86 和 x64 的 Debug、Release 构建记录，以及 Debug 运行探针记录。整机兼容性仍需在各目标系统上记录。 [既有测试记录](test-report.md)

## Win7+（Windows 7 / 8 / 8.1 / 10 / 11）兼容路径

- 默认构建使用 VS 2022 的 v143 工具链和静态 MSVC 运行库（`/MT`），Windows 桌面程序的 PE 子系统目标为 `6.01`（x86/x64），嵌入式清单声明 `ComCtl32 v6` 与 Win7/8/8.1/10/11 全系 `<supportedOS>` GUID，**零静态依赖 `Shcore.dll`、`psapi.dll` 或任何 VC++ 运行库 DLL**。DPI 感知按运行系统动态升级：`PerMonitorV2`（Win10 1703+/Win11）→ `LoadLibraryW(Shcore.dll)`（Win8.1）→ `SetProcessDPIAware`（Win7/Win8）。 [VS 2022 平台目标](https://learn.microsoft.com/en-us/visualstudio/releases/2022/compatibility)
- Windows 10 以前（Win7 / 8 / 8.1）自动选择回环兼容模式，在 `Open()` 前一次性锁定 16-bit 色深 + `PortProtocol = AF_INET`（跳过 IPv6/Teredo 慢探测）+ `DrvConAttach = false`（单会话静态挂载镜像驱动，避免进出观看端反复卸载重载触发黑屏闪烁），并配合 **45 秒共享会话空闲复用冷却**、零广播极简窗口动画降噪（不修改阴影/客户区重绘项、切画质不反复调用 `SystemParametersInfoW`，且绝不调用 `DwmEnableComposition(0/1)`）与服务端 `2×16 KB` 防积压回环流水线 / `THREAD_PRIORITY_ABOVE_NORMAL` 数据泵线程、80 ms KCP 快速握手以及主界面「本机工具 → 配置本机防火墙放行」入口；Win10/11 默认启用 AVC 硬件编码、20 ms/48 ms 帧突发防抖与全画质选项。与 Win10／Win11 混用时，现代端使用「自动」或「回环兼容模式」。Direct COM 依赖 Windows 10／Windows Server 2016 起提供的接口。 [Microsoft 的 Direct COM 接口要求](https://learn.microsoft.com/en-us/windows/win32/api/rdpencomapi/nf-rdpencomapi-irdpsrapisharingsession2-connectusingtransportstream)
- 两端连接中继均需 TLS 1.2 或以上。Win7 SP1 虚拟机应安装适用的系统更新，检查时间和证书信任。握手失败时在测试机核对 Schannel 的 TLS 1.2 Client 策略、实际中继证书和双方支持的密码套件。Win7 默认客户端 TLS 1.2 状态与现代 Windows 不同。 [Schannel 协议表](https://learn.microsoft.com/en-us/windows/win32/secauthn/protocols-in-tls-ssl--schannel-ssp-) · [微软的 Win7 TLS 配置说明](https://support.microsoft.com/en-au/servicing/os/windows-server/2019/07/update-to-enable-tls-1-1-and-tls-1-2-as-default-secure-protocols-in-winhttp-in-windows)
- 若 RDP Sharing 或 ActiveX 依赖缺失（如精简版系统或 WinPE），桌面连接会自动降级为 **纯 TLS 终端／AI 排障与文件传输应急通道**（`RDS_RDP_DEGRADED_V1`），同时主界面也提供独立的 **「纯终端/AI」**（`RDS_TERM_ONLY_V1`）与 **「文件传输」** 入口，均无需 RDP 组件和 UDP 端口即可稳定工作。目录选择采用 Windows 文件对话框，并对可用的 Shell API 做回退。
- 诊断信息采集（B0）全部基于 Win7+ 原生系统 API（`ntdll!RtlGetVersion`、`GetNativeSystemInfo`、`GlobalMemoryStatusEx`、`GetDiskFreeSpaceExW`、`GetAdaptersAddresses`、`QueryServiceStatus`、`CreateToolhelp32Snapshot` + `PSAPI_VERSION=2` 内核 `K32GetProcessMemoryInfo`），无需外部命令或 PowerShell。
- PE、残缺系统服务、不同 Win7/Win8/Win8.1 SKU 与域策略需单独验收。安全软件拦截或旧系统画面异常时，可优先用「纯终端/AI」模式点「AI诊断」→「复制AI提示词」采集现场报告。

## Win7 SP1 和 Win10／Win11 验收

Win7 SP1 x64 VMware 实测通过程序启动、中继注册和双向桌面连接。被控方向的录屏仍可见大面积变化分批刷新。旧系统以 Windows 默认采集设置启动共享，运行中按系统属性的调用结果调整采集节奏。若连接失败，在被控控制台末尾记录 `[RDP Failed]` 行的步骤和 HRESULT。

1. 用干净的 Win7 SP1 32 位和 64 位虚拟机各做一轮。宿主机和虚拟机通过 Host-only 或实验局域网互通。中继运行在宿主机或同网段设备上，地址使用虚拟机可到达的中继网卡地址。宿主机和虚拟机分别复制匹配系统架构的 `remote_desktop.exe`，以标准用户启动。 [中继部署说明](deployment.md)
2. 在两端「中继设置」填同一地址、TCP 端口和证书信任配置。确认 Win7 显示上线，互换主控和被控测一次建连、首帧、点击、键盘、窗口缩放和全屏。查看会话日志确认采用回环后端，并记录协商的传输协议。
3. 测试 Win7 主控连接 Win10／Win11 被控，以及新系统主控连接 Win7 被控。每组都打开记事本，测试输入中文、最小化与还原，记录从被控窗口变化到主控渲染的时间。随后在项目「远程文件」里验证双向传输及 SHA-256。
4. 测标准用户启动与「本机工具 → 以管理员身份重新启动」。检查取消 UAC 后程序状态，批准后用新窗口显示的访问凭据重新连接。开启「登录 Windows 时启动」和长期验证码，注销后重新登录，验证可见启动和原验证码接入。
5. 验证批处理、录屏、双屏和工具传输。Win7 作为被控时，按步骤另测 VS 附加、断点和单步。 [VS 远程调试验收](vs-remote-debugging.md)
6. 用另一组 Win10／Win11 验证自动后端，回归标准用户、多人同连和文件功能。使用受限账户或缺失组件的隔离快照验证错误提示。弱网、公网切网和持续运行的结果与本地回环结果分别记录。 [需求验收矩阵](requirements-traceability.md)

每轮记录系统版本与架构、发布文件版本、角色、后端、TLS 协商结果、任务结果和耗时。截图应遮盖访问验证码、配对令牌、登录凭据及个人目录中的敏感信息。
