# 测试报告

## 2026-12-02 界面响应与目录读取复测

| 环境 | 结果 |
| --- | --- |
| Windows x64、x86 Release | CTest 各 33/33。录屏停止后成功回读最后一帧。原生文件页测试覆盖快速切换目录、701 行显示、按名称查找、隐藏页更新和空闲控件刷新 |
| 本机 TLS 中继 | 两种架构均通过短码与长期码会话、多人观看和控制权交接、缩窄窗口、全屏白板和退出控制。另通过侧信道批处理、交互终端和获准诊断摘要 |
| 文件与目录备份 | 两种架构均经本机 TLS 中继完成 8 MiB 双向传输和后台目录归档上传，使用独立 SHA-256 核对接收内容 |
| 独立文件窗口 x64 | 本机 TLS 中继经过真实目录授权，使用两个页签的目标栏拖放上传和下载，上传后只刷新一次目录并保留队列状态。24 MiB 下载中断后从 245,760 字节续传，最终长度和 SHA-256 一致。文件夹层级及空目录保留 |
| 模拟链路 x64 | KCP/UDP，代理限速 5 Mbps，每个方向增加 40 ms。1152×900 源桌面滚动 24 次后隐藏窗口，以源端隐藏到主控首次显示该变化计时。五次为 620–917 ms，中位数 772 ms。 [原始样本](evidence/rdp-scroll-hide-5mbps-20261202-x64.csv) |
| 已有公网中继 | 客户端使用原有地址和 TCP 端口。已实际建立 TLS 并核对内置证书指纹。画面、键鼠和换网回连的公网端到端验收仍使用独立两台电脑 |
| Win7 兼容构建 | 两种 EXE 的 PE 子系统版本均为 6.01。Win7 SP1 的安装、两端启动和功能需实际来宾环境 |

公网和虚拟机的复测步骤见 [实机验收路线](test-plan.md#第三节功能的实机验收路线)。对照需求逐项查看 [需求追踪矩阵](requirements-traceability.md)。

## 2026-12-02 审计修正后复测

| 测试 | 结果 |
| --- | --- |
| Windows x64、x86 Release | 两种架构构建通过，CTest 各 32/32 通过，包含录屏、VS 样例及系统镜像目标校验。两种 EXE 均声明 PE 子系统 6.01 |
| Go 中继 | `go test -count=1 ./...` 通过 |
| 本机图形联调 | x64、x86 各通过一次双主控 Loopback 联调，覆盖控制权交接、RDP 批处理取消、拒绝与批准，以及交互终端和诊断摘要 |
| 文件任务与目录备份 | 两种架构均经本机 TLS Relay 完成 8 MiB 双向文件任务、后台归档及上传，独立 SHA-256 校验通过 |
| KCP 弱网 | x64、x86 分别通过 24 项可复现 UDP/KCP 样本 |
| 模拟链路画面更新 | 5 Mbps、单向附加延迟 40 ms，1152×900 源画面到 640×480 Viewer，每种架构各观测 4 次文档画面更新。x64 为 83 至 123 ms，x86 为 110 至 120 ms。样本分别在 `out/test-results/audit-visual-20261202` 和 `out/test-results/audit-visual-20261202-x86` |
| VS 前置检查 | Windows PowerShell 5.1 验证了本机微软签名的 x64 Remote Debugger 17.14 的版本和架构 |

系统镜像测试覆盖目标校验。镜像写入、Windows 恢复环境还原、Win7 SP1 启动、跨机 VS 调试、混合 DPI 与真实公网数据仍需对应环境。实机步骤见 [第三节验收路线](test-plan.md#第三节功能的实机验收路线)。

## 2026-12-02 第三节功能回归

| 测试 | 结果 |
| --- | --- |
| Windows x64、x86 Release | 两种架构构建通过，各 31/31 CTest 通过，含录屏与 VS 样例自检 |
| Win7 兼容构建检查 | 两种架构的统一 EXE 声明 PE 子系统 6.01，运行库静态链接。Win7 来宾系统运行待验收 |
| Go 中继 | `go test -count=1 ./...` 通过 |
| 本机图形联调 | 回环 RDP、同一被控并发两个主控、控制权交接、批处理拒绝及批准、命令与终端、诊断摘要。x64 连续两轮通过，x86 通过 |
| 临时码与固定码 | 两种架构均通过本机真实 TLS `kturn`，验证设备码、KCP/AEAD、单控制者约束及长期码重连 |
| 文件与备份 | 本机真实 TLS Relay 完成双向文件和后台生成备份，接收与独立 SHA-256 校验通过 |
| 可复现 KCP 弱网 | x64、x86 各 24 个样本通过。x64 以 5 Mbps、单向延迟 40 ms 模拟链路，观测到四次文档场景更新，约 83 至 111 ms |
| VS 前置检查 | 识别本机微软签名的 VS 2022 Remote Debugger 17.14。真实 Windows 身份验证、跨机附加和单步待验收 |

早期并行桌面测试记录到 x64 Windows Viewer 初始化退出，WER 异常码为 `0xc06d007f`，另一次画面探针未识别基准标记。分开运行桌面测试后，基础图形联调、完整双主控套件与画面采样均通过。若在实机复现，记录 WER、系统版本及当时运行的桌面会话。

实机操作与通过条件见 [第三节验收路线](test-plan.md#第三节功能的实机验收路线)。

## 历史测试

测试日期：2026-11-16，2026-11-23 补回归（Asia/Shanghai）。

## 环境

- Microsoft Windows 运行时版本 10.0.26200，x64。
- Visual Studio Community 2022 17.14.42。
- MSVC 19.44.35229，Windows SDK 10.0.22621.0。
- CMake 3.28.1。
- Go 1.27.3 windows/amd64；官方 ZIP SHA-256 已校验。

## 已执行

| 测试 | 结果 | 说明 |
| --- | --- | --- |
| `go test ./...` | PASS | protocol、session、relay、securetransport |
| `go test -count=3 ./...` | PASS | 新增生命周期测试连续执行三轮 |
| Protocol fuzz 10s | PASS | 约 155 万次执行，无崩溃 |
| Protocol / UDP fuzz 30s | PASS | 两路各 30 秒，357,117 / 14,541 次执行，无崩溃 |
| `go vet ./...` | PASS | 无报告 |
| `go build ./cmd/relay` | PASS | 生成物已由 `.gitignore` 排除 |
| `go test -race ./...`（本机） | NOT RUN | 当前便携 Go 的 CGO_ENABLED=0，命令明确拒绝执行 |
| `go test -race ./...`（Linux CI） | PASS | [CI run 43742582075](https://github.com/1746685015/gogogoflower/actions/runs/43742582075)，含有界转发队列与 EOF 排空 |
| x64 Debug build | PASS | probes、协议/连接库、Client/Server UI |
| x64 Release build | PASS | probes、协议/连接库、Client/Server UI |
| x86 Debug build | PASS | probes、协议/连接库、Client/Server UI |
| x86 Release build | PASS | probes、协议/连接库、Client/Server UI |
| x64 Debug CTest | PASS | 27/27；含 Viewer 事件和 transport/restart 上下文校验 |
| x86 Debug CTest | PASS | 27/27；与 x64 相同测试集合 |
| x64 Release CTest | PASS | 27/27；与 Debug 相同测试集合 |
| x86 Release CTest | PASS | 27/27；与 Debug 相同测试集合 |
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
| Relay 1,000 pair/close cycles | PASS | `go test ./internal/relay -run '^TestRepeatedPairAndClose$' -count=50`，测试 HELLO 缓存按轮清理 |
| C++ Relay protocol unit tests | PASS | 正常帧、错误 magic/version/type/length、截断帧 |
| HELLO application v2 negotiation | PASS | 首帧/角色、版本、能力、nonce、request/session 关联、动态最大帧和严格 JSON 拒绝 |
| Connection/KCP observability | PASS | 结构化阶段顺序、耗时/错误码、匿名 session 前缀及 UDP 包/字节/拒绝计数 |
| KCP transport readiness | PASS | x64 Debug/x86 Release 真实 kturn + AEAD + RDP 探针；缺 ready 不启动 RDP；单会话关闭隔离 |
| Viewer startup barrier | PASS (x64 Debug) | 实际 RDP 认证事件、VIEWER_READY/STREAMING、KCP/TLS 正向链路和缺 ready 的 30 秒超时 |
| Controlled TLS/TCP restart | PASS | x64 Debug/x86 Release 缺 KCP ready 后替换 session、停止 KCP、重新完成真实 RDP 认证与双向字节；强制 TCP/KCP 正向通过 |
| KCP ACK timeout / UDP fault proxy | PASS | 四构型覆盖绑定超时、空闲保持、无 ACK 超时与指标；x64 Debug/x86 Release 真实 kturn DATA 丢弃后降级并完成 RDP 认证 |
| kturn public UDP address | PASS | IPv4/IPv6/DNS 配置与通配/无效端口拒绝；0.0.0.0 监听配合独立对外地址完成 ACK 故障与 RDP 降级 |
| Active route lease | PASS | 四构型覆盖续租、空闲保活及超时；x64 Debug/x86 Release 12 秒 route 持续 26 秒后完成真实 RDP；拒绝跨 session/伪造/过期/撤销后的续租 |
| KCP weak-network matrix | PASS | x64/x86 Release 各 24 个样本，8 个 DATA 延迟/周期丢包组合各 3 次，128 KiB 逐字节校验与反向回复 |
| Restart/token isolation | PASS | 拒绝不兼容配对不耗 token；重建旧 route 撤销、旧数据/旧 CLOSE 拒绝、第二 Viewer 保持、强制 KCP/畸形/伪造 reset 拒绝 |
| C++ ↔ Go Relay TLS integration | PASS | x64/x86 双端真实 TLS 注册/配对/双向帧；缺证书与错误指纹 fail closed |
| C++ ↔ Go kturn TLS control | PASS | x64/x86 TLS 控制 listener 与 UDP 数据 listener 同时运行并完成配对 |
| Client/Server UI smoke | PASS | x64/x86 Debug/Release 窗口创建和优雅关闭；权限指示及管理员重启入口的角色/权限限制 |
| RDP transport unit | PASS | buffer、待定/缓冲读取、异步完成和关闭契约 |
| Loopback backend | PASS | XML/DTD/端口校验、拒绝其他进程抢连、150 KiB 桥接、幂等关闭；真实 RDP 的 TLS/TCP、KCP、无 ACK 降级 |
| RDP resource limits | PASS | 1 MiB 单 buffer、2 MiB 接收/待发队列、32 个待处理请求，超额拒绝或关闭对应 stream |
| Relay invitation authorization | PASS | Server 转发；Client 伪造返回 `NOT_AUTHORIZED` |
| RDP transport integration | PASS | 独立进程双向交换真实 RDP 会话字节并优雅关闭 |
| Client/Server RDP UI integration | PASS | Viewer ActiveX、参与者、授权/暂停、连续三轮重连 |
| UI visual screenshot | PASS | UI 集成脚本生成 Server 权限与 Client Viewer 截图；配对凭证已遮蔽 |
| Relay one-to-many session unit/integration | PASS | 同一 Server 两个 session、双向定向、单 Client 清理隔离 |
| Two-Viewer RDP UI integration | PASS | 两个 Viewer 同时认证并保持独立 transport |
| Single-controller arbitration | PASS | A 获权、B 拒绝、A 释放、B 获权、Server 撤销 |
| Participant disconnect isolation | PASS | 当前控制者退出后另一 Viewer 保持 RDP/Relay 连接，并成功重新取得控制 |
| Control lease timeout | PASS | 测试配置 2 秒，超时自动撤销并通知 Client；默认 300 秒 |
| M4 repeated lifecycle | PASS | 双 Client 完整仲裁与退出流程连续三轮 |
| M4 visual screenshot | PASS | Server 双参与者日志与 Client 权限状态；配对凭证已遮蔽 |
| M5 task payload codec | PASS | 命令、文件 offer/chunk/offset/verify 正常与超限/畸形拒绝 |
| Command task runner | PASS | 输出、退出码、1 秒超时、取消；Job Object 终止子进程树 |
| Authorized command UI | PASS | Client 提交、Server 显式测试批准、输出与 exit 0 回传 |
| File transfer state machine | PASS | 空/小/200 KB、重复块、错误偏移、resume、元数据隔离、损坏、取消、目标路径不可用 |
| File commit collision | PASS | 准备后出现的目标文件保持原样；重新明确允许覆盖后才提交，支持保留部分文件重试 |
| Bidirectional Relay file task | PASS | Client→Server 1.5 MiB、Server→Client 空文件，SHA-256 相同 |
| Large bidirectional TLS file task | PASS | x64 Release 每方向 100 MiB，67.6 秒、峰值工作集 13.3 MiB。x86 Release 每方向 1 GiB，693.7 秒、峰值工作集 12.3 MiB。完成后独立复算 SHA-256 |
| Task audit | PASS | JSONL 记录角色/session/request/result，不记录命令或文件内容 |
| Interactive terminal core | PASS | 持续 shell 输入、分块输出、exit 0、超时/中断基础设施 |
| Backup archive | PASS | 两文件/嵌套目录流式归档，文件数与字节结构复核 |
| Backup content validation | PASS | 截断/篡改/取消拒绝，归档位于源目录时排除输出自身，独占随机临时文件与原子提交 |
| Background file/backup tasks | PASS | 真实 Relay 后台扫描、批准、归档与上传；准备期间取消后重新传输；50 ms 慢接收方与 512 KiB 发送窗口 |
| Slow Viewer isolation | PASS | 阻塞 net.Pipe Viewer 时健康 Viewer 仍能收包；按 session 轮转，限额和旧 session 排队数据丢弃 |
| Per-session RDP backend | PASS | x64 Debug 同一 Server 同时接入自动选择 Direct COM 和从 Session 菜单指定 Loopback 的两个 Viewer；退出隔离、权限切换和命令结果通过 |
| Release approval and four Viewers | PASS | x64 Release 标准权限，四个 Viewer 同时在线。命令逐次批准与拒绝、控制权切换、独立退出通过；发布程序未编译测试审批开关 |
| M6 UI and Relay restart | PASS | x64 Release 两轮交互终端输入、输出、退出码和诊断摘要经确认为可用。实际重启 kturn 清理旧 Viewer、Server 自动重新注册、旧令牌被拒绝。Go 回归验证新令牌配对及旧 UDP 路由失效 |
| TCP tunnel burst backpressure | PASS | 在容量上限内等待队列腾空，按序发送；无进展时继续终止对应会话。原 TCP 突发断开已定位为队列满，修复后两轮正式版端到端通过 |
| Four-Viewer parallel hold | PASS (Loopback) | 本机 KCP 长稳进行时，四个 Loopback Viewer 两轮通过权限切换及退出隔离。改为默认自动协商后，四人、终端、诊断和中继重启再通过一轮。Direct COM 并发时曾在 Windows 原生控件内异常退出 |
| RDP with concurrent files | PASS | x64 Debug 持续 KCP/RDP 与双向各 100 MiB 文件并行；同时经过续租、密钥轮换和 NAT 重绑定，独立复算文件摘要 |
| Loopback Release recovery | PASS | x64 Release 90 秒认证 Streaming，换钥、重绑定和双向各 20 MiB SHA-256 校验通过。[CPU 和资源样本](evidence/loopback-90s-x64-release.csv) |
| RDP TCP/KCP W0 建连对照 | PASS | 同机 x64 Release、同一 kturn 配置、Direct COM，各三轮。Client 配对至 Streaming 且完成双向字节交换的中位数为 TCP 1,906 ms、KCP 2,267 ms。[原始样本](evidence/rdp-startup-w0-x64-release.csv) |
| RDP W0 回归复测 | PASS | 初轮 TCP 有一次提前断开，复测 TCP/KCP 各三轮均通过。Client 从连接开始至认证 Streaming 的中位数为 TCP 2,090 ms、KCP 2,619 ms。[复测样本](evidence/rdp-startup-w0-20261123-x64-release.csv) |
| Loopback accelerated rotation hold | PASS | x64 Debug 连续 300 秒认证 Streaming，五秒换钥与在线续租；[资源原始记录](evidence/loopback-rotation-300s-x64-debug.csv)。八小时长稳仍待验收 |
| Portable release package | PASS | 静态 CRT x64/x86 独立目录构建，独立解压校验及 GUI 启停。Linux CI 原生验证环境配置、systemd 单元语法、TLS 和就绪检查。生产部署与代码签名待验收 |
| Remote browser confinement | PASS | 合法子路径解析；绝对路径与 `..` 穿越拒绝；有界列表 |
| Visible AVI recorder core | PASS | 64×64、5 FPS 录制；进程唯一临时文件使四构型并行执行不冲突 |
| VS debug target self-test | PASS | 可附加最小目标计算与 `--self-test`；不等于双机调试通过 |
| RFC 5869 HKDF vectors | PASS | SHA-256 case 1/case 3 与最大输出长度边界 |
| AES-256-GCM codec | PASS | 独立字节向量、方向密钥、AAD/payload 篡改、错误 epoch、nonce 复用拒绝 |
| KCP replay protection | PASS | 重复包拒绝、窗口内乱序接受、窗口外旧包拒绝 |
| ECDH + manual SAS | PASS | 双端同码/同密钥、commitment/confirmation 篡改、用户拒绝 |
| Persistent device identity | PASS | 不可导出/仅签名 CNG ECDSA P-256、稳定公钥/指纹、签名篡改及重算 commitment 后身份替换拒绝 |
| Trusted device lifecycle | PASS | 首次固定、查找/列表、最后连接与权限范围、撤销后不再命中 |
| Device identity UI integration | PASS | x64 双 Viewer 与 x86 单 Viewer 均完成签名验证、信任更新和真实 RDP/KCP 闭环 |
| Encrypted KCP UDP integration | PASS | 本机真实 UDP Relay；每 9 个 DATA 包丢 1 个，128 KiB 双向流一致 |
| Go key-exchange forwarding | PASS | `KEY_COMMIT/REVEAL/CONFIRMATION/REJECT` 双向不透明转发 |
| One-time pairing token | PASS | CNG 256-bit 生成、策略边界、原子单次消费、过期/重用拒绝、同连接轮换和旧 KEY 回环限制 |
| Control admission limits | PASS | 全局/单 IP 同时连接、新连接令牌桶、失败窗口、指数退避、跟踪表硬上限 |
| Session capacity limits | PASS | 全局/单 Server/单 Client IP session 上限、`CAPACITY_LIMIT`、断开后恢复 |
| UDP per-route rate limits | PASS | 包/字节双令牌桶、Route 隔离、状态上限、超额丢弃统计 |
| Authenticated NAT rebinding | PASS | Go/C++ 与 Python HMAC 向量一致，证明包必须来自被挑战地址；旧来源/重放/过期/撤销拒绝。真实 UDP 代理换端口后仍通过原 KCP session 完成 RDP 认证 |
| In-session key rotation | PASS | CNG/Python/Go 更新向量一致；时间/字节阈值、确认丢失重试、超时、epoch 跳跃/回退/伪造/重放拒绝、三秒旧 key 过渡、协商兼容与防降级。真实 KCP/RDP 经多次双向轮换、续租和代理换端口后通过 |

## 结果解释

弱网原始测量保存在 [x64 CSV](evidence/kcp-weak-network-x64-release.csv) 和
[x86 CSV](evidence/kcp-weak-network-x86-release.csv)。可用 `tools/test-kcp-weak-network.ps1` 重现。
延迟仅施加于 DATA，丢包采用固定周期，每个组合三次采样。`tools/test-rdp-transport-comparison.ps1`
另行复现 W0 对照，使用测试密钥，不计真实密钥协商和人工 SAS。该数据衡量协议就绪时间，公网弱网、首帧和输入反馈仍待实测。

M3-M5 UI 集成证明当前机器上的两个独立 Client 与一个 Server 能经 Go Relay 同时完成 RDP 认证。Server 保证最多一个 attendee 为 `INTERACTIVE`，任务授权与键鼠授权相互独立。M5 另外以真实 Relay 验证双向文件和命令结果；文件失败只取消对应 task，不关闭 RDP session。由于没有人工视觉录像和实际输入事件，本报告不把“持续画面质量”或“键鼠动作效果”标为完全验收；也不把同机 Relay 误写成双机或公网结果。

## 未执行

- Windows 7/其他机器。
- GUI Viewer 的人工画面持续性与真实键鼠事件。
- 四个以上 Viewer 和长时间多人压力。
- 本机 Go race（Linux CI 已通过）、八小时长稳、规模压力和长时 fuzz。
- 真实 RDP 交互弱网、TCP/KCP 弱网对照及公网网络切换。
- 局域网/公网 Relay + RDP 端到端，以及人工 SAS 对屏验收。
- 生产 CA 公网证书/续期、密码协议独立审计、第二实现互操作和集中设备恢复/撤销。
- 真实磁盘满、跨连接断网续传与大文件并行 RDP 弱网压力。
- 双物理显示器切换、重新登录后的可见启动、录屏人工回放及诊断附件选择。
- Windows UAC 同意/取消、管理员重启后的重新配对与授权；未自动操作系统认证界面。
- Visual Studio + Remote Tools 双机附加、断点、单步和变量查看。

这些项目在完成前不得标记为 Verified。
