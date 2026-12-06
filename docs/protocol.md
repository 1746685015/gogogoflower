# Relay 控制协议：frame v1 / application v2

固定二进制帧格式保持 version 1；TLS 建立后的首条应用消息必须是 `HELLO`，并协商 application
protocol version 2。这样新增能力不会改变 36 字节固定头，同时旧端点不能静默降级或直接进入配对。

## 传输与字节序

- TLS 1.2 或更高版本承载的 TCP 字节流；应用层不允许在 TLS 握手成功前发送任何帧。
- Go Relay/kturn 缺少证书或私钥时默认拒绝启动。仅测试可显式允许回环明文，Win32 正式连接不提供明文回退。
- Win32 默认由 Schannel 使用实际 Relay 主机名完成 SNI、系统证书链、有效期、服务器用途、撤销和
  SAN/hostname 校验。本机自动化可通过 `RDS_RELAY_CERT_SHA256` 精确固定短期测试证书；该模式不用于生产。
- 所有多字节整数使用网络字节序（big endian）。
- 每条消息由 36 字节固定头和 payload 组成。
- 当前最大 payload 默认 65,536 字节，启动参数可降低或调整。

## 固定头

| 偏移 | 长度 | 字段 | 说明 |
| ---: | ---: | --- | --- |
| 0 | 4 | Magic | ASCII `RDS1` |
| 4 | 2 | Version | 当前为 1 |
| 6 | 2 | Type | 消息类型 |
| 8 | 4 | Length | payload 字节数 |
| 12 | 8 | Request ID | 请求/响应关联 |
| 20 | 16 | Session ID | 配对前全零，配对后必须匹配 |

读取端使用完整读取语义。错误 Magic、版本、类型、超长 payload 和截断 payload 都会拒绝；不会把不完整消息交给业务层。

## 消息类型

| 数值 | 类型 | 方向 | Payload |
| ---: | --- | --- | --- |
| 1 | REGISTER | Server → Relay | JSON `{"Token":"...","ExpiresInSeconds":300,"MaximumUses":1}`；已注册 Server 可发送新令牌完成原子轮换 |
| 2 | REGISTER_OK | Relay → Server | 空 |
| 3 | CONNECT | Client → Relay | JSON `{"Token":"..."}`；不得自行声明有效期或使用次数 |
| 4 | PAIR_OK | Relay → 两端 | session ID 在头中；可选 1 字节 RDP 后端 |
| 5 | PAIR_FAILED | Relay → Client | 错误 JSON |
| 6 | PING | Endpoint → Relay | 空 |
| 7 | PONG | Relay → Endpoint | 空 |
| 8 | TUNNEL_DATA | 已配对端点 ↔ Relay | 不透明字节 |
| 9 | CLOSE | 双向 | 空；Server 指定非零 session 时仅关闭该 Viewer，零值仍关闭整个控制连接 |
| 10 | ERROR | Relay → Endpoint | 错误 JSON |
| 11 | INVITATION | Server → Relay → Client | 不透明 UTF-8 invitation；禁止记录 |
| 12 | CONTROL_REQUEST | Client → Relay → Server | 空；申请控制 |
| 13 | CONTROL_GRANTED | Server → Relay → Client | 空；批准唯一控制者 |
| 14 | CONTROL_DENIED | Server → Relay → Client | 空；冲突或拒绝 |
| 15 | CONTROL_RELEASE | Client → Relay → Server | 空；主动释放 |
| 16 | CONTROL_REVOKED | Server → Relay → Client | 空；Server 撤销 |
| 17-22 | COMMAND_* | Client 提交；Server 决策/输出/结果 | 超时、UTF-8 命令、输出块或退出状态 |
| 23 | FILE_OFFER | 双向 | 文件名、64 位长度、SHA-256 |
| 24 | FILE_ACCEPT | 双向 | 已确认的 64 位续传偏移 |
| 25 | FILE_CHUNK | 双向 | 64 位偏移 + 最多 48 KiB 数据 |
| 26 | FILE_ACK | 双向 | 接收端已持久写入的 64 位偏移 |
| 27 | FILE_FINISH | 双向 | 空；发送端声明完成 |
| 28 | FILE_VERIFY | 双向 | 校验状态 + SHA-256 |
| 29 | FILE_CANCEL | 双向 | UTF-8 原因 |
| 30 | TASK_ERROR | 双向 | UTF-8 错误摘要 |
| 31-32 | DIAGNOSTIC_* | Client 请求；Server 响应 | 与命令/文件类型分离的诊断载荷 |
| 33-39 | TERMINAL_* | Client 开启/输入/关闭；Server 决策/输出/结果 | 1-3600 秒会话、UTF-8 输入、OEM 输出块、退出状态 |
| 40 | FILE_LIST_REQUEST | Client → Relay → Server | 授权根目录内的 UTF-8 相对目录；空表示根 |
| 41 | FILE_LIST_RESULT | Server → Relay → Client | 最多 256 项的有界相对列表 |
| 42 | FILE_PULL_REQUEST | Client → Relay → Server | 授权根目录内的 UTF-8 相对文件路径 |
| 43 | DATA_OFFER | Relay → Endpoint | 可选 kturn 模式的版本化二进制 UDP/KCP Route 参数；在 `PAIR_OK` 前发送 |
| 44 | KEY_COMMIT | Endpoint → Relay → Peer | 临时 ECDH reveal 的 session-bound SHA-256 commitment |
| 45 | KEY_REVEAL | Endpoint → Relay → Peer | v2：角色、epoch、256-bit nonce、P-256 临时公钥、长期设备公钥与签名 |
| 46 | KEY_CONFIRMATION | Endpoint → Relay → Peer | 用户核验后发送的 transcript confirmation HMAC |
| 47 | KEY_REJECT | Endpoint → Relay → Peer | 空；拒绝端到端验证码或终止握手 |
| 48 | HELLO | Endpoint → Relay | 严格 JSON；application version、build、role、capabilities、256-bit nonce、最大帧 |
| 49 | HELLO_OK | Relay → Endpoint | 严格 JSON；协商版本、Relay build、能力交集、nonce 回显、协商最大帧 |
| 50 | TRANSPORT_READY | Endpoint → Relay → Peer | 52 字节；KCP 激活后发送，request ID 固定为 2 |
| 51 | VIEWER_READY | Client → Relay → Server | 52 字节；实际 RDP 认证事件后发送，magic=`RVR2` |
| 52 | STREAMING | Server → Relay → Client | 52 字节；确认该 attendee 已获 VIEW，magic=`RSS2` |
| 53 | TRANSPORT_RESTART | Endpoint → Relay | 4 字节：version=1、TLS/TCP=1、reason=1..4、reserved=0；头部为旧 session |
| 54 | SESSION_RESET | Relay → 两端 | restart 的 4 字节 + 新 session ID 16 字节；随后发送新 `PAIR_OK` |
| 55 | DATA_LEASE | Relay → 两端 | 32 字节，route ID 16、generation BE64、到期 Unix 秒 BE64，关联当前 session |

错误 JSON 当前包含 `Code` 和 `Message`。错误内容不得回显 token、invitation 或 tunnel payload。

### HELLO application v2

`HELLO` 必须是 TLS 后的第一帧，request ID 非零且 session ID 全零。Relay 严格拒绝未知字段、重复字段、
尾随 JSON、错误角色、错误 nonce、缺少必要能力或不支持的 application version。`HELLO_OK` 必须回显
相同 request ID 和 nonce；端点验证 Relay build 格式、必要能力和不高于本端报价的最大帧，并在后续收发中
执行该限制。协商失败返回 `HELLO_REQUIRED`、`INCOMPATIBLE_HELLO`、`ROLE_MISMATCH` 或
`INCOMPATIBLE_CAPABILITY`，随后关闭未认证连接。

| Bit | 能力 | 当前语义 |
| ---: | --- | --- |
| 0 | `KCP_DATA` | 支持认证 UDP/KCP data plane |
| 1 | `TLS_TCP_FALLBACK` | 支持 TLS 控制连接上的 `TUNNEL_DATA` fallback |
| 2 | `DIRECT_STREAM` | 支持直接 COM transport stream |
| 3 | `E2E_AEAD` | 支持端到端 AES-256-GCM data plane |
| 4 | `DEVICE_IDENTITY_V2` | 支持带长期设备签名的 `KEY_REVEAL` v2 |
| 5 | `MULTI_VIEWER` | 支持一个 Server 的多 session |
| 6 | `TASK_CHANNELS` | 支持命令、文件、终端和诊断消息族 |
| 7 | `TRANSPORT_READY` | 双方确认 KCP 就绪后才能启动 RDP；支持单 session 关闭 |
| 8 | `STREAM_STARTUP` | Viewer 实际认证与 Server 观看权限确认屏障 |
| 9 | `TRANSPORT_RESTART` | 撤销旧 KCP route，以新 session 重建 TLS/TCP RDP |
| 10 | `DATA_LEASE` | 控制心跳续租当前 KCP route，双方更新有效期 |
| 11 | `LOOPBACK_BRIDGE` | 支持受限 invitation 改写与本地 TCP bridge |
| 12 | `KEY_ROTATION` | 支持会话内双向 traffic-key 更新与认证确认 |
| 13 | `BACKEND_AGREEMENT` | 支持由 Relay 在 `PAIR_OK` 选择 RDP 后端 |
| 14 | `BACKEND_DIRECT` | 当前连接允许 Direct COM |
| 15 | `BACKEND_LOOPBACK` | 当前连接允许 Loopback |

端点必须至少提供 bits 2、3、4、7、8，三个程序需同步升级。普通 Relay 配对要求双方提供 `TLS_TCP_FALLBACK`；配置 UDP data
registry 的 kturn 优先选择双方共有的 `KCP_DATA`，否则选择共有的 `TLS_TCP_FALLBACK`；无共同 transport
时不消费一次性 token。`RDS_TRANSPORT_MODE=auto|kcp|tcp` 决定 Win32 端实际报价，默认 `auto`。
未定义 bit 不会被 Relay 回显；当前 JSON schema 不允许
未知字段，新增字段必须提升 application version 或先定义兼容规则。

双方都提供 bit 13 时，Relay 在共有后端中优先选 Loopback。`PAIR_OK` 的后端字节 `1` 为 Direct COM，
`2` 为 Loopback。没有共同后端时返回 `INCOMPATIBLE_BACKEND`，配对令牌保持可用。任一端或 Relay 版本
缺少该扩展时沿用空 payload，两端需使用相同的本地后端设置。旧 bit 2、11 继续用于基础兼容性。

### 受控 TLS/TCP 降级

仅已有 KCP route 且双方均允许 TLS/TCP 与 restart 时接受 `TRANSPORT_RESTART`，每个会话链只允许一次。
端点先停止旧 KCP/COM stream；Relay 原子替换 session ID、撤销旧 UDP route，并在双方新 `PAIR_OK`
之前发送 `SESSION_RESET`，保持原 RDP 后端。同一 Viewer 的转发与重建串行，其他 Viewer 独立。旧 session 消息全部拒绝。
两端清理旧权限/任务，新 Viewer 重新经过认证和 `VIEWER_READY/STREAMING`，控制权必须重新批准。
恢复等待有 15 秒上限；强制 KCP 或协商拒绝则关闭该 Viewer。此过程会重建桌面会话，不保证无感迁移。

双方提供 `DATA_LEASE` 时，Client 的当前 session 心跳可在半个 TTL 后续租已激活 route。
心跳间隔按初始 TTL 的三分之一计算，范围为 1–30 秒。Relay 向双方发送同一 route/generation 的
新期限。端点拒绝错误上下文、过期值和已停止 worker 的续租。UDP 数据不能续租，控制连接断开仍撤销 route。
续租不改变密钥。双方协商 `KEY_ROTATION` 后，时间、字节或包数阈值可触发独立的 epoch 更新。
KCP worker 默认每五秒重发当前认证 HELLO。READY 保活响应不会重置发送侧 ACK 进展计时。
来源变化必须先完成五秒有效期的随机挑战与 HMAC 证明，验证前保留旧映射；拒绝重放和错误来源。

### DATA_OFFER v1 payload

`DATA_OFFER` 使用网络字节序，固定头 80 字节，随后是有界的 ASCII `host:port`：

| 偏移 | 长度 | 字段 |
| ---: | ---: | --- |
| 0 | 4 | Magic `RDO2` |
| 4 | 1 | 版本 1 |
| 5 | 1 | 角色：Server=1，Client=2 |
| 6 | 2 | 地址长度 |
| 8 | 2 | 最大 UDP datagram（当前 1200） |
| 10 | 2 | Flags：bit 0 为已协商的 traffic-key 更新，其他位必须为 0 |
| 12 | 4 | KCP `conv_id` |
| 16 | 8 | Route generation |
| 24 | 8 | 过期 Unix 秒 |
| 32 | 16 | Route ID |
| 48 | 32 | 仅用于端点绑定/READY 的 HMAC key |
| 80 | N | Relay UDP 地址 |

kturn 模式先发送 `DATA_OFFER`，再发送 `PAIR_OK`，让两端在创建 RDP transport 前启动 UDP
绑定。PAIR 后两端先完成 `KEY_COMMIT -> KEY_REVEAL -> 人工核验六位码 -> KEY_CONFIRMATION`。
`DATA_HELLO` 和 `DATA_READY` 使用 Relay 绑定 HMAC；只有双方确认端到端验证码后才启动 KCP。
KCP DATA 使用 AES-256-GCM，完整 `RDU2` 头为 AAD，`flags` 承载 key epoch，nonce 为每方向
32-bit 前缀加严格递增的 64-bit sequence。每次 KCP output（包括重传）分配新的外层 sequence。

UDP type 4/5 为绑定密钥认证的挑战/证明，payload 为 role(1)、nonce(16)、HMAC(32)。
type 6/7 为 AEAD 保护的 `KEY_UPDATE`/`KEY_UPDATE_ACK`。每个方向以当前 key/prefix、route、generation
和相邻 epoch 经 HKDF 派生后继密钥；发送方收到认证确认后切换，接收方在首个有效新 epoch 包后提交。
旧接收 epoch 最多保留三秒，跨 epoch 仍保持 sequence 单调且拒绝重放。更新每 250 ms 重试，15 秒失败关闭。
具体向量和边界见 `key_exchange_tests`、`kcp_channel_tests` 与 ADR-007。

KCP 激活后通过 TLS 控制面发送 `TRANSPORT_READY`：`RTR2`(4)、version=1(1)、RDP 流类型=1(1)、
发送方 role(1)、保留零(1)、key epoch(2)、保留零(2)、generation(8)、session(16)、route(16)。整数均为网络序。
双方必须同时满足本地激活和对端上下文匹配，Server 才创建 invitation，Client 才调用 Viewer Connect。
重复匹配消息不重置状态；错误角色、旧 generation/epoch、跨 session/route 或错误长度均拒绝。等待上限 15 秒，
失败撤销对应 route 并关闭该 Viewer。Viewer 通过连接点的实际认证事件发送 `VIEWER_READY`；Server 确认
对应 attendee 已获得 VIEW 后返回 `STREAMING`。两者沿用 ready 上下文，request ID=2，等待上限 30 秒。
TLS/TCP 使用 route=0、generation=1、epoch=0 的独立上下文。重复确认不重置期限，Streaming 前禁止控制和任务授权。

### 纯 TLS 终端／AI 模式与 RDP 缺失自动降级（2026-12-05）

- 在常规设备码会话完成 SPAKE2-P256 v4 与 `KEY_CONFIRMATION` 双向身份认证后，若主控端显式选择「纯终端/AI」模式，或在桌面建连阶段任一端检测到系统缺失 Windows RDP Sharing/Viewer 组件（`REGDB_E_CLASSNOTREG`、`CO_E_DLLNOTFOUND` 等），端点可跳过 UDP/KCP 绑定与 `IRDPSRAPI*` 会话创建，直接在已认证的 TLS 控制通道上握手：
  - 主控端发送 `VIEWER_READY`（载荷为 ASCII 标记 `RDS_TERM_ONLY_V1`）。
  - 被控端收到该标记或在本地打开 RDP Sharing 失败且判定组件缺失时，清理待建 KCP/RDP 资源，初始化 `fileTasks` 与纯 TLS 任务会话，并回复 `STREAMING`（显式模式载荷为 `RDS_TERM_ONLY_V1`，自动降级载荷为 `RDS_RDP_DEGRADED_V1`）。
- 中继按既有不透明任务帧转发，**无需修改或重启 Go 中继**；进入纯 TLS 模式后，交互终端（`TERMINAL_*`）、单条命令（`COMMAND_*`）、AI 诊断摘要（`DIAGNOSTIC_*`）及双向文件传输（`FILE_*`）均立即可用，权限模型（每次终端/命令/诊断均须被控端本机明确确认，键鼠控制权禁用）与常规会话一致。

### KEY_REVEAL v2 与长期设备身份

- 每个 Windows 用户首次使用时由 Microsoft Software Key Storage Provider 创建 ECDSA P-256 设备密钥；
  私钥策略禁止导出且只允许签名，握手只发送 72 字节 CNG 公钥 blob。
- `KEY_REVEAL` 的设备签名覆盖 session、route、generation、conversation、epoch、角色、随机 nonce、
  临时 ECDH 公钥和设备公钥；Relay 只能转发，不能替换临时密钥而不触发验证失败。
- 完整已签名 reveal 进入 commitment 和 ECDH transcript，因此设备身份、SAS、确认 HMAC 与方向数据密钥
  绑定到同一会话。
- 首次 SAS 被双方用户批准且 KCP 会话启动后，Credential Manager 保存公开指纹、显示名、最后连接时间和
  权限范围；不保存 ECDH 私钥、会话密钥或一次性 token。
- 后续连接必须验证同一设备签名并显示已知指纹。未知或变化的指纹回到首次 SAS 流程；用户可在 Pairing
  菜单查看或撤销信任。撤销会关闭当前角色的活动连接，Server 同时轮换 token；设备信任只允许建立加密
  transport，不继承键鼠、命令、文件或终端授权。
- v2 端点拒绝未携带设备签名的旧 `KEY_REVEAL` v1；升级时 Client 与 Server 必须同步更新，不静默降级。

## 一次性配对令牌

- Win32 Server 使用 CNG 系统随机源生成 32 字节随机数，并编码为 64 个十六进制字符。
- 默认有效期 300 秒、最多使用 1 次；Relay 允许的策略边界默认为 30-900 秒、最多 8 次。
- Relay 在 Session Manager 锁内创建 session 并原子扣减次数；最后一次成功配对后立即删除 token 索引。
- 已有 session 与 Server 控制连接不依赖 token 生命周期；Server 可再次发送 `REGISTER` 轮换下一枚 token。
- 同一 token 不能同时绑定两个 Server；过期、重用和未知 token 对 Client 统一返回不可用，避免枚举状态。
- `{"Key":"..."}` 旧协议默认关闭，只能通过显式配置在回环 listener 上用于兼容测试，禁止公网启用。
- token 只负责引导配对，不作为 AEAD、HMAC 或 HKDF 输入；数据密钥仍来自临时 ECDH + 人工 SAS。

## 状态

Server：

```text
Connected -> HELLO -> HELLO_OK -> REGISTER(token N) -> Waiting -> PAIR_OK -> REGISTER(token N+1) -> ...
```

Client：

```text
Connected -> HELLO -> HELLO_OK -> CONNECT -> PAIR_OK or PAIR_FAILED -> Paired -> CLOSE/EOF
```

配对后所有 tunnel、invitation 和控制帧的 session ID 必须属于发送端，否则返回 `SESSION_MISMATCH`，且消息不会转发。`INVITATION` 与控制决定仅允许 Server 发送；控制请求/释放仅允许 Client 发送。Client 断开只删除自己的 route 并通知 Server；Server 断开会关闭全部关联 Client。

## 多人和控制状态

- 一个 Server 控制连接可轮换多枚一次性 token，并为每个 Client 产生互不相同的 session ID；轮换不影响既有 Viewer。
- 每个 Client 只能使用自己的 session ID；Server 使用头中的 session ID 选择目标 Client。
- 默认参与者为 `VIEW`。`CONTROL_REQUEST` 只创建待审批状态，不自动提升权限。
- 已存在控制者时，其他请求立即收到 `CONTROL_DENIED`。
- Server 批准后设置指定 RDP attendee 为 `INTERACTIVE` 并发送 `CONTROL_GRANTED`。
- `CONTROL_RELEASE`、`CONTROL_REVOKED`、默认 300 秒租约到期或控制者断开都会清空唯一控制者状态。

## M5 任务状态与权限

- `COMMAND_OFFER` 只允许 Client 发起；Server 必须逐次显示命令并批准或拒绝。批准不继承键鼠控制权。
- 命令最长 4096 UTF-8 字节，执行超时 1-300 秒；输出分块回传，结果包含完成/超时/取消/失败和退出码。
- `COMMAND_CANCEL` 会终止 Windows Job Object 中的整棵任务进程树。
- 文件名拒绝路径分隔符、控制字符、Windows 设备名和尾随点/空格别名，目标路径由接收方选择。
- `FILE_ACCEPT` 的偏移用于 `.rds.part` 断点续传；隐藏 `.meta` 将部分文件绑定到 offer 摘要，不同 offer 会从零开始。错误/交叠偏移拒绝，完整文件经 SHA-256 校验后才原子提交。
- 相同命令请求 ID 会拒绝；重复文件 offer 返回当前确认偏移。断线会取消活动任务，重新连接后必须重新授权。
- Relay 只校验消息方向、session 和长度，不解析命令或文件内容。
- 文件通道的发送窗口和接收队列各为 512 KiB；Relay 按 session 轮转有界队列。写盘失败回滚到已确认偏移，
  回滚失败则使部分文件失效。未授权覆盖时，即使目标在准备后才出现，提交也不会替换它。

## M6 高级任务边界

- 交互终端必须由 Server 逐次批准；默认 900 秒，最长 3600 秒，总输出限制为 16 MiB，关闭/超时会终止 Job Object 进程树。
- 诊断请求用位掩码选择系统容量、显示器几何和应用会话计数。Server 可另外明确选择日志、错误报告或已有截图，
  经文件通道作为附件回传；不自动截屏或将材料提交第三方 AI。
- 文件列表和拉取只允许 Client 发起。Server 为每个 session 选择独立授权根目录；绝对路径、`.`/`..`、控制字符和重解析点拒绝。
- 拉取文件仍走新的 `FILE_OFFER` 请求，因此接收端必须选择保存位置并完成 SHA-256 校验。
- Server 的管理员重启入口先停止全部会话与任务，再交由本机 Windows UAC 确认；新进程生成新令牌，
  不传递旧 token、invitation、命令行或权限。取消 UAC 后旧窗口保持断开，可用新令牌重新注册。

## 心跳与超时

- 已注册或配对的端点可发送 `PING`，Relay 使用同一 Request ID 返回 `PONG`。
- 未注册端点发送 `PING` 返回 `NOT_REGISTERED`。
- Server 注册后必须在 `RELAY_PAIR_TIMEOUT` 内完成配对，否则收到 `PAIR_TIMEOUT` 并断开。
- 任意连接超过 `RELAY_IDLE_TIMEOUT` 没有完整消息时收到 `IDLE_TIMEOUT` 并断开。
- 每次写入也有独立截止时间，避免慢接收方永久占用 goroutine。

## 当前限制与后续版本

- 默认 Relay 仍让控制和 tunnel 数据共用分帧 TCP；kturn 模式把 RDP 数据切到 UDP/KCP。
- 当前支持一个 Server 与多个独立 Client session；已自动验证两个 Viewer。
- Relay 和 C++ Client/Server 已支持主动 PING/PONG。
- `INVITATION` 与 `TUNNEL_DATA` 已接入 M3 RDP transport；Relay 不记录或解析其内容。
- kturn 只解析外层 Route，不终止 KCP、不解析 RDP 字节流。
- kturn KCP payload 已使用经临时 P-256 ECDH、commit/reveal、人工 SAS 和确认 MAC 建立的
  E2E AES-256-GCM；绑定 HMAC 仍只用于 UDP Route 绑定，未复用为数据密钥。
- 控制协议已由 TLS 1.2+ 保护，并在证书错误时 fail closed；一次性 token、长期设备签名和本地撤销已完成。
  独立密码审计、跨实例限速/配额、生产证书运维与公网双机验收仍未完成，因此当前版本仍不能直接作为
  公网产品部署。
