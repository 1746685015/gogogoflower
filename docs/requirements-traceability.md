# 需求追踪矩阵

状态定义：

- Not Started：尚未开始。
- In Progress：已有部分代码或原型，但未满足完整验收。
- Blocked：有明确外部阻塞。
- Implemented：代码已实现，但未按完整验收标准实测。
- Verified：已在记录的环境执行验收并通过。

| 验收 ID | 需求 | 当前状态 | 实现位置 | 当前证据 / 下一验收 |
| --- | --- | --- | --- | --- |
| A1 | 三端跑通 | Verified on this machine | `relay-go`、`remote_client`、`remote_server` | 三轮独立进程 UI + Relay + RDP 闭环；未做双机公网 |
| A2 | 远程看桌面 | Implemented | hosted Viewer + RDP transport | ActiveX 与已认证参与者已自动验证；仍需人工画面截图 |
| A3 | 远程键鼠 | In Progress | Server attendee permission | `VIEW`/`INTERACTIVE` 授权与暂停已验证；实际键鼠事件待人工验收 |
| A4 | 侧信道批处理 | 本机 x64、x86 已验证 | RDP `RDSOpt` 虚拟通道、命令审批与执行 | `-TestRdpBatch` 实际下发 BAT，验证拒绝、批准、输出和退出码。Win7 及公网双机待验收 |
| A5 | 工具下发 | 双向传输已验证 | 独立远程文件、VS 工具启动入口 | 分块、续传与 SHA-256。用官方 Remote Tools 安装包实际走一遍传输、安装和运行 |
| B0 | 远程终端 | Verified on this machine | `RDSTerminalTaskRunner` / terminal frames | 正式版 UI 通过审批、持续输入、输出和退出；另有超时及进程树清理测试 |
| B0 | VS 远程调试 | 入口及样例已实现 | 本机工具、`vs_remote_debug_target`、[调试步骤](vs-remote-debugging.md) | 目标自检和官方调试器前置检查通过。双机附加、断点、单步待验收 |
| B0 | 远程 AI 辅助 | Verified summary on this machine | consent diagnostics workflow | 正式版审批、摘要回传及复核提示通过；附件选择流程待验收 |
| B1 | 文件传输 | Verified on this machine | `RDSFileTaskController` / file primitives | 双向 Relay、校验、续传、取消与异常块测试 |
| B1 | 文件映射 | Implemented / boundary confirmation required | authorized remote browser / ADR-005 | 根目录授权、相对列表、穿越拒绝和校验下载；非盘符映射 |
| B1 | 备份上传 | 目录归档与传输已验证，系统镜像目标校验已验证 | 被控文件菜单、主控的备份接收目录、本机工具的系统镜像备份 | 数据目录经确认后后台归档并上传。系统镜像由 Windows Backup 写入另一个本地卷或 SMB 共享，备份与恢复需在测试虚拟机验收 |
| B1 | 权限切换 | UAC 入口已实现 | 统一程序的本机工具、独立被控端 | 标准用户先连，在本机批准或取消提权，核对退出、重注册、重连及系统权限边界 |
| B2 | 录屏 | Implemented / core verified | `RDSScreenRecorder` | 显式确认、可见状态、AVI 生成/终止/磁盘检查；人工回放待验收 |
| B2 | 多人同连 | Verified on this machine | Relay route / RDP transport / Permission | 两 Client 同时认证、单控制者切换和断开隔离三轮通过 |
| B2 | 双屏 | Implemented / multi-monitor test pending | Sharing `SetDesktopSharedRect` | 枚举、单屏/虚拟桌面切换与显示变化刷新；当前机器缺双屏证据 |
| B2 | 固定 KEY 和常驻 | 已实现 | 长期验证码、Windows Credential Manager、登录启动 | 重新登录后验收识别码、长期验证码和暂停接收状态是否恢复 |
| C1 | Windows 7+、x86/x64 | 兼容构建通过，Win7 待验证 | 静态运行库、PE 6.01、回环后端、[兼容说明](compatibility.md) | 用 Win7 SP1 32 位和 64 位 VM，分别作为主控和被控跑全流程 |
| C2 | 少依赖 | Verified | 标准库、Windows SDK、Go 标准库 | 无第三方运行库 |
| C3 | 原生 UI | Verified on this machine | `remote_client`、`remote_server` | 纯 Win32 控件、菜单、状态和日志；x64/x86 UI 烟测通过 |
| C4 | 差环境 | Verified on this machine | 标准权限联调、UDP 阻断 | 无管理员权限的桌面和任务通过；阻断 UDP 后重建 TLS/TCP 会话 |
| C5 | 弱网 | KCP 数据面与本机画面已验证 | `test-kcp-weak-network.ps1`、`test-rdp-transport-integration.ps1` | 双架构各 24 个样本。x64 在 5 Mbps / 单向 40 ms 的本机模拟链路中测得四次文档画面更新，约 83 至 111 ms。真实双机交互弱网待验收 |
| C6 | 兼容说明 | Implemented | `compatibility.md` | 随新环境持续更新 |
| C7 | 异常可感知 | 已实现错误状态 | Relay 状态日志、系统 RDP 组件缺失提示、文件模式 | 使用残缺系统或禁用共享组件的 VM，验证桌面错误与文件模式的行为 |
| C8 | 中转规模 | 本机已覆盖小规模 | Relay / UI 集成 | 本轮两种架构均验证两个主控同时在线及控制权交接。公网多人待验收 |

## M0 追踪

| 工作项 | 状态 | 证据 |
| --- | --- | --- |
| DOC-001 需求矩阵 | Verified | 本文件 |
| ARCH-001 架构/状态机 | Verified | `architecture.md`、`protocol.md` |
| SPIKE-001 RDP Sharing 最小原型 | Verified on this machine | x64/x86 回环 probe exit 0 |
| BUILD-001 Go/C++ 构建骨架 | Verified | Go test/vet；四种 Windows 构建 |
| SEC-001 初始威胁模型 | Verified | `security-threat-model.md` |

## M1 追踪

| 工作项 | 状态 | 证据 |
| --- | --- | --- |
| 协议分帧、版本与长度检查 | Verified | protocol unit/fuzz seeds |
| 注册、配对与随机 session ID | Verified | session/relay tests |
| 双向 tunnel 与会话隔离 | Verified | 双向、最大帧、并发隔离测试 |
| 心跳、配对/空闲超时 | Verified | PING/PONG、PAIR_TIMEOUT、IDLE_TIMEOUT |
| EOF、半关闭和重复清理 | Verified | CloseWrite 与 20 轮生命周期测试 |
| Race 检查 | Verified | CI run 40699132150 |
| 长稳与 1,000 轮资源增长 | In Progress | 1,000 轮配对/关闭通过，长期资源增长曲线待验收 |

## M2 追踪

| 工作项 | 状态 | 证据 |
| --- | --- | --- |
| Client/Server 原生窗口与 `.rc` | Verified on this machine | 四种构建；`test-ui-smoke.ps1` |
| 地址、端口和配对凭证输入 | Implemented | 原生 EDIT 控件与输入校验 |
| 状态、错误和活动日志 | Implemented | 后台事件经 `PostMessage` 投递到 UI |
| 后台 Winsock 生命周期 | Verified on this machine | 双端 Relay 集成探针与窗口关闭烟测 |
| C++/Go 协议兼容 | Verified on this machine | `relay_protocol_tests` 和真实 TCP 配对 |
| x64/x86 Debug/Release | Verified on this machine | 2026-10-28 本机构建矩阵 |
| 可视截图 | Verified on this machine | `docs/evidence/`；token 已遮蔽，ActiveX 像素表面受 `PrintWindow` 限制 |

## M3 追踪

| 工作项 | 状态 | 证据 |
| --- | --- | --- |
| invitation 经控制通道传递 | Verified on this machine | `INVITATION` 仅允许 Server；Go/C++ 测试 |
| RDP 字节经 Relay 双向传输 | Verified on this machine | `test-rdp-transport-integration.ps1` |
| Client 内嵌 Viewer | Verified on this machine | UI 脚本检查 `AtlAxWin` 子窗口 |
| 观看/控制分离 | Verified on this machine | 默认只读，Server 授权后可交互，再暂停为只读 |
| 连续重连与资源释放 | Verified on this machine | `test-ui-rdp-integration.ps1 -Iterations 3` |
| 局域网/公网双机 | Not Started | 需要独立机器和安全传输前置项 |

## M4 追踪

| 工作项 | 状态 | 证据 |
| --- | --- | --- |
| 一个 Server 对多个 session route | Verified | Go session/relay 多 Client 测试 |
| tunnel session 隔离 | Verified | 双 Client payload 定向与错误 session 拒绝 |
| 两个 Viewer 同时认证 | Verified on this machine | `test-ui-rdp-integration.ps1 -ClientCount 2` |
| 唯一控制者与冲突拒绝 | Verified on this machine | A 获权时 B 明确被拒 |
| 释放后控制权切换 | Verified on this machine | A 释放，B 经 Server 批准后获权 |
| 参与者断开隔离 | Verified on this machine | 当前控制者退出后另一 Viewer 与 Server 连接保持，并可重新申请控制 |
| Server 撤销控制 | Verified on this machine | B 收到 `CONTROL_REVOKED` 并回到只读 |
| 连续生命周期 | Verified on this machine | 双 Client 完整流程连续三轮通过 |
| 时间租约 | Verified on this machine | 测试配置 2 秒后自动降为只读；生产默认 300 秒 |

## M5 追踪

| 工作项 | 状态 | 证据 |
| --- | --- | --- |
| 命令提交与逐次授权 | Verified on this machine | `test-ui-rdp-integration.ps1 -TestTasks` 与 M5 截图 |
| 输出、退出码、超时和取消 | Verified on this machine | `command_task_runner_tests`；Job Object 进程树终止 |
| 被控端停止执行任务 | Implemented | 本地 Tools 菜单可请求停止命令或终端，观察方仍可收到终止结果 |
| 任务审计 | Verified on this machine | `%LOCALAPPDATA%/RemoteDesktopCourseProject/task-audit.jsonl`；不含任务内容 |
| 文件消息与方向权限 | Verified | Go Relay 方向测试、C++ payload round-trip |
| 分块、偏移、重复块与损坏拒绝 | Verified on this machine | `file_transfer_tests` |
| 双向 Relay 文件传输 | Verified on this machine | `test-task-channel-integration.ps1`，覆盖空文件、1.5 MiB、100 MiB 与 x86 每方向 1 GiB |
| SHA-256 完整性 | Verified on this machine | 双向 probe 对源文件和接收文件重新计算摘要 |
| 断点续传与取消 | Verified on this machine | `.rds.part` resume 单元测试；取消清理/保留测试 |
| 文件覆盖授权 | Implemented / UI acceptance pending | 选定文件后单独确认覆盖，未授权时原子提交拒绝新出现的目标；冲突分支由 `file_transfer_tests` 验证 |

## M6 追踪

| 工作项 | 状态 | 证据 |
| --- | --- | --- |
| 交互终端 | Implemented / core verified | `command_task_runner_tests` 覆盖持续输入、输出与退出；Relay 方向测试 |
| VS 远程调试 | Implemented / external verification required | `vs_remote_debug_target --self-test`、`docs/vs-remote-debugging.md` |
| 同意式诊断 / AI 辅助 | Implemented / UI acceptance pending | 逐次确认摘要，明确选择日志/错误文件/已有截图，经文件通道回传，人工分析与逐条任务批准 |
| 多显示器 | Implemented / external verification required | `EnumDisplayMonitors`、`SetDesktopSharedRect`、显示变化刷新 |
| 可见录屏 | Implemented / core verified | `screen_recorder_tests` 生成并完成 AVI；授权/停止 UI 已实现 |
| 文件映射等价能力 | Implemented / boundary confirmation required | `remote_file_browser_tests` 路径穿越拒绝、ADR-005 |
| 备份上传 | Verified core | 后台扫描/估算/批准/打包/上传，取消、逐文件摘要、截断/篡改拒绝；真实 Relay 验证 |
| 一次性 token / 可见启动 | Implemented / sign-in test pending | CNG token 不落盘、Credential Manager 只保存端点、HKCU Run 启停 |
| 长期设备身份与撤销 | Verified core | CNG ECDSA P-256 签名临时 ECDH、首次 SAS 固定指纹、信任列表/最后连接/权限范围/撤销 |

## kturn/KCP 工程化升级追踪

| 工作项 | 状态 | 证据 |
| --- | --- | --- |
| 认证 UDP route | Verified on this machine | `data_plane_auth_tests`、Go dataplane tests |
| 两端 KCP、Relay 只转发 | Verified on this machine | `kcp_channel_tests`、`kcp_udp_session_tests`、ADR-006 |
| 老师兼容 Loopback 后端 | Verified core | 受限 XML、进程归属、单次回环监听、可取消 pump；真实 RDP 的 TLS/TCP、KCP 和 ACK 超时降级通过 |
| 每会话 RDP 后端协商 | Verified on this machine | 同一 Server 同时接入 Direct COM 和 Loopback Viewer，控制权切换及任务验证通过；冲突配置拒绝且保留令牌 |
| 临时 P-256 ECDH 与人工 SAS | Verified core / UI acceptance pending | `key_exchange_tests`、ADR-007 |
| HKDF 方向密钥与 AES-256-GCM | Verified on this machine | RFC 5869/独立 AEAD 向量、篡改测试 |
| nonce 唯一性与防重放 | Verified on this machine | reuse、duplicate、out-of-order、old-window tests |
| 丢包下加密双向流 | Verified on this machine | 真实本机 UDP Relay、1/9 DATA 丢包、128 KiB 双向 |
| KCP 失败后受控 TLS/TCP 降级 | Verified core | 新 session/旧 route 撤销、方向与隔离测试、真实 RDP 就绪失败及无 ACK 后重建；网络切换待补 |
| Relay 异常断线后的注册恢复 | Verified on this machine | 实际重启 kturn 后 Server 自动注册，旧 Viewer 断开且旧令牌失效。Go 回归验证新令牌配对及旧 UDP 路由无效 |
| KCP ACK 检测与路由续租 | Verified core | UDP DATA 丢弃后降级，持续 RDP 经在线续租、key epoch 轮换和代理 NAT 映射切换通过；公网切网待验收 |
| UDP NAT 重绑定 | Verified core | 五秒 MAC 挑战/应答、来源/nonce/上下文/过期/重放拒绝；本机代理切换映射后真实 KCP/RDP 保持原 session |
| 会话内 key epoch 轮换 | Verified core | 双向 HKDF 更新、AEAD 确认、三秒过渡、时间/字节/包数上限；CNG/Python/Go 独立向量，真实 RDP 连同续租与 NAT 重绑定通过 |
| 控制面 TLS 与 Relay 身份 | Verified on this machine | Go `crypto/tls`、Schannel、缺证书/错误指纹 fail closed；公网 CA 双机验收待完成 |
| 长期端点身份与本地撤销 | Verified core | `device_identity_tests`、`trusted_device_store_tests`、ADR-011 |
| PAKE 评估与独立密码审计 | Not Started | 当前设备签名 + SAS 组合仍需外部评审和第二实现互操作 |
| 真实双机 RDP/KCP 与弱网长稳 | Not Started | 需要外部环境验收 |
