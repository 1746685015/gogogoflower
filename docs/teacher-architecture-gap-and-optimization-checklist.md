# 老师架构差距与公网工程化优化清单

状态：Implementation planning（2026-11-05）。

本文对照老师给出的 `srv / kturn / cli` 三方流程和当前仓库实现，记录仍需修正的缺口、可以借鉴
的设计，以及为了公网部署和课程高分应补充的工程证据。本文不把计划项写成已实现项；只有代码、
自动测试和对应环境验收全部完成后才能勾选。

关联文档：

- [kturn/KCP 工程化升级技术清单](kturn-kcp-engineering-checklist.md)
- [kturn/KCP 当前实现映射](kturn-kcp-current-mapping.md)
- [ADR-006：分阶段引入 kturn/KCP](adr/006-kturn-kcp-staged-upgrade.md)
- [ADR-007：带人工核验的端到端 KCP 加密](adr/007-authenticated-e2e-kcp-encryption.md)
- [安全威胁模型](security-threat-model.md)
- [测试计划](test-plan.md)

## 1. 结论

当前实现没有偏离老师方案的核心方向：两端通过公网 kturn 配对，桌面数据由两端 KCP 终止，kturn
只转发 UDP 数据报。主要差异发生在 RDP 接入层：老师通过本地 TCP 回环桥接和 invitation XML
改写把 RDP 接入 KCP，当前实现通过 `IRDPSRAPITransportStream` 直接把 RDP COM 字节流接入
KCP。

Direct COM Transport 路径更短、端口更少，也减少 XML 改写和本地抢连风险；但它不能替代老师
流程的课程验收价值，也受 Windows API 可用性限制。目标架构应保留 Direct COM 作为首选后端，
同时补充经过加固的 Loopback Bridge 兼容后端，而不是退回只有一种实现。

控制面已从明文 TCP 升级为 Go TLS + Win32 Schannel，pairing token、invitation、权限/任务消息和
TCP fallback 均在 TLS 内传输；一次性 token 和本地长期设备信任也已落地。当前公网阻塞项是独立密码
审计、跨实例限速/配额、证书运维和独立双机验收；这些完成前仍不得把控制端口直接暴露到不可信公网。

## 2. 当前基线：必须保留的优势

- [x] Go Relay/kturn 与 Win32 Client/Server 分工明确。
- [x] 长期 TCP 控制连接与 UDP/KCP 数据面分离。
- [x] 128-bit session ID、128-bit route ID、generation、KCP conv ID 分离。
- [x] UDP `DATA_HELLO`/`DATA_READY` 使用每端点绑定 HMAC，双方认证后才转发 DATA。
- [x] kturn 不终止 KCP、不解析 invitation、不读取 RDP payload。
- [x] 固定并记录官方 KCP 源码 commit、许可证和文件摘要。
- [x] `RDSRdpTransportStream` 同时支持 KCP 后端与现有 TCP 后端。
- [x] P-256 临时 ECDH、commit/reveal、人工 SAS、HKDF-SHA-256 和确认 MAC。
- [x] KCP DATA 使用方向分离的 AES-256-GCM 密钥。
- [x] 外层 header 作为 AAD，具有 key epoch、严格递增 sequence 和 128 包重放窗口。
- [x] 一个 Server 可维护多个独立 Viewer session，并执行唯一控制者仲裁。
- [x] x64/x86、Debug/Release 构建和自动测试基线。

后续优化不能删除这些能力，也不能用老师的简单 `channel_id`、固定端口或裸 UDP hello 取代现有
安全边界。

## 3. 老师方案值得借鉴的部分

### 3.1 明确、可演示的三层数据路径

老师方案把 RDP、Loopback Bridge、KCP 和 kturn 划成可观察的层，答辩时容易逐层抓包、注入故障
和解释责任。当前 Direct COM 路径更短，但 COM stream 与网络状态对非实现者不够直观。

- [ ] 在 UI/诊断页显示 `Control -> Data Binding -> KCP -> RDP Ready` 分阶段状态。
- [ ] 为每阶段记录匿名 session 前缀、开始时间、耗时、结果和错误码。
- [ ] 增加一张与老师 0-7 步逐项对应的运行时状态图和演示脚本。
- [ ] 提供控制面、UDP route、KCP、RDP 四层独立健康状态，不只显示“已连接”。

### 3.2 Loopback Bridge 兼容后端

Loopback Bridge 把 RDP API 当作普通本地 TCP 应用，可作为 Direct COM 不可用时的兼容路径，
也可用于严格复现老师第 5、6 步。它有借鉴意义，但不能照搬固定端口和两字节 `KR`。

- [ ] 定义统一 `IRDSTunnelBackend`，禁止 UI 和业务层直接依赖 KCP API。
- [ ] 将当前路径封装为 `RDSDirectTransportBackend`。
- [ ] 新增 `RDSLoopbackBridgeBackend`，只绑定 `127.0.0.1` 或 `::1`。
- [ ] 让系统分配临时端口，不扫描或固定使用 5001-5999。
- [ ] listener 只允许一次 accept，设置短超时，连接成功后立即关闭监听 socket。
- [ ] 使用结构化本地握手替代 `KR`：magic、version、session、role、随机 nonce 和 MAC。
- [ ] 本地握手校验失败立即断开，禁止把未知进程接入 RDP 字节流。
- [ ] XML 使用受约束解析器定位连接节点，禁止字符串替换和宽松正则改写。
- [ ] XML 改写前后检查节点数量、地址族、端口范围和未识别字段。
- [ ] invitation、改写后的 XML 和本地握手 nonce 在使用后清零，不写日志。
- [ ] Direct 与 Loopback 后端通过相同读写、关闭、取消、背压和错误测试。
- [ ] UI 可选择“老师兼容模式”，但默认仍使用已验证的 Direct COM 路径。

### 3.3 显式 Viewer-ready 屏障

老师的 `KR` 表达了一个正确意图：在 Viewer、本地桥和 Server RDP 端点都准备好之前，不应开始
无边界地转发字节。当前实现虽然通过 COM stream 生命周期隐式同步，但缺少跨层的明确 ready
状态和超时证据。

- [ ] 定义 `TRANSPORT_READY`、`VIEWER_READY` 和 `STREAMING` 状态，不复用普通 PING。
- [ ] ready 消息绑定 session、backend、generation 和 key epoch。
- [ ] Server 只有在数据后端 ready 后才创建/发送对应 invitation。
- [ ] Client 只有在 transport ready 后才调用 Viewer `Connect`。
- [ ] 任一阶段超时只关闭对应 session，不影响同一 Server 的其他 Viewer。
- [ ] 重复、乱序和旧 generation 的 ready 消息必须幂等拒绝。

### 3.4 数据平面独立于业务协议

老师方案中的 app socket 是清晰的字节流边界。当前 `RDSRdpTransportStream` 已接近这个目标，但
TCP/KCP 选择、恢复和指标仍散布在 session/controller 生命周期中。

- [ ] 将 transport 接口冻结为 `start/read/write/shutdown/cancel/state/metrics`。
- [ ] KCP、TLS/TCP fallback、Direct COM 和 Loopback Bridge 通过接口组合，不相互包含业务逻辑。
- [ ] 同一 RDP session 任意时刻只有一个 backend 能写入，切换必须经过明确状态点。
- [ ] 文件、终端和诊断不得进入 RDP KCP lane，避免交互流队头阻塞。

## 4. 当前实现的缺口和优化清单

### P0：公网部署阻塞项——应立即随实现修正

#### 4.1 控制面 TLS 与 Relay 身份

本阶段核心实现已完成；剩余项主要是更完整的证书故障注入、TLS 版本遥测和独立公网验收。

- [x] Go Relay/kturn 使用 `crypto/tls` 包装控制 listener。
- [x] 公网模式缺少证书或私钥时拒绝启动，不允许静默退回明文。
- [x] Win32 使用 Schannel 建立 TLS，并把实际 Relay DNS 名称作为 target name/SNI。
- [x] 生产模式校验证书链、有效期、服务器认证用途、撤销状态和 SAN/hostname。
- [x] 禁止“忽略证书错误继续连接”的生产开关；测试模式仅允许精确 SHA-256 叶证书固定。
- [x] TLS 成功前禁止发送 `REGISTER`、`CONNECT`、token 或 invitation。
- [x] TCP fallback 必须运行在 TLS 连接内，禁止 TLS 失败后降级为明文。
- [ ] 协议日志记录 TLS 版本和匿名证书指纹，不记录会话密钥或完整证书内容。
- [ ] 自动测试已覆盖正确证书、缺证书、错误指纹和 TLS 后帧；仍需错误主机名、过期证书、
      未知 CA、截断握手和极端 TLS 分片故障注入。
- [ ] 独立公网环境验证 TLS 1.3；如保留 TLS 1.2，单独记录兼容原因和配置边界。

验收门禁：抓包看不到 token、invitation、任务 payload 或 TCP fallback RDP 明文；错误证书全部
fail closed。

#### 4.2 公网配对凭证与设备身份

当前边界：短 KEY 已被 256-bit 短期 token 取代；长期设备身份使用不可导出的 CNG ECDSA P-256，并以首次
SAS 固定指纹。首次信任仍依赖用户真实核验，密码协议组合仍需独立评审。

- [x] 默认用 Windows CNG 生成 256-bit 一次性配对令牌，不再鼓励用户自选短 KEY。
- [x] 配对令牌包含有效期、最大使用次数和服务端绑定；默认 300 秒/1 次，消费与 session 创建原子完成。
- [ ] REGISTER/CONNECT 已按源 IP 与操作类型执行有界失败窗口和指数退避；设备和目标 Server 维度
      需在长期设备身份/不泄露 token 的目标标识设计完成后补充。
- [x] 首次 SAS 核验成功并建立 transport 后保存长期设备指纹，不保存 ECDH 临时私钥或会话密钥。
- [x] 后续连接验证长期设备签名并显示已知设备；未知或变化的指纹必须重新人工批准。
- [x] Pairing 菜单提供设备列表、最后连接时间、权限范围和撤销入口。
- [x] pairing token 不作为 AEAD、HMAC 或 HKDF 输入；数据密钥只来自临时 ECDH transcript。
- [ ] 评估经过独立审查的 PAKE；在评审完成前不自行设计口令协议。

验收门禁：离线抓包不能验证配对口令；在线猜测会被限速；被撤销设备不能恢复旧 session。

#### 4.3 Relay/UDP 抗滥用与资源边界

当前缺口：已有包长和 route TTL，但没有完整公网连接、带宽与无效包配额证据。

- [x] 限制每 IP 同时连接数和 REGISTER/CONNECT 失败次数。
- [x] 为每 IP 新建连接速率增加独立令牌桶，与同时连接上限分别生效。
- [x] 限制全局/每 Server session 数量和全局/每 IP control 连接数量。
- [x] 增加每 Client IP 的活动 session/route 上限；默认 16，同一 NAT 用户共享额度，且只信任直接 peer。
- [x] 为每 route 设置包速率、字节速率、突发桶和有界 limiter 状态。
- [ ] 如引入用户态 UDP 发送队列，必须设置每 Route 队列/内存上限；当前路径直接使用 UDP socket。
- [x] 无效 UDP 包只增加聚合指标，不逐包写日志。
- [x] 未认证 UDP 包不产生响应，不形成反射放大。
- [x] kturn 主循环不为每个数据包创建 goroutine 或线程。
- [x] Server 控制连接断开时批量撤销其 route；Client 断开只撤销自己的 route。
- [x] 进程优雅退出停止新连接、撤销 route、关闭 socket 并等待 worker 回收。
- [ ] 配置云安全组只开放 TLS/TCP 控制端口和 UDP 数据端口；管理端口不对公网开放。

验收门禁：流量压测期间内存、goroutine、线程和句柄有稳定上限，单一 session 不能饿死其他
session。

#### 4.4 安全降级与功能开关

已完成就绪失败/worker 错误后的受控 TLS/TCP 重建；持续无 ACK 和网络切换恢复仍待补齐。

- [x] 建立 `KcpConnecting -> KcpActive -> Recovering -> TlsTcpFallback` 状态机。
- [x] 绑定失败、ready/无 ACK 超时、socket 错误和 route 到期触发受控降级，恢复期限有上限。
- [x] 降级前停止 KCP 输出并关闭旧 stream，禁止 KCP/TCP 同时写同一 RDP session。
- [x] 降级通过控制消息协商，双方接收同一新 session 上下文后重建，旧 route 撤销。
- [x] UI 明确显示当前使用 KCP 还是 TLS/TCP，不允许“已连接”掩盖降级。
- [x] 生产模式禁止回退到未认证 UDP 或明文 TCP。
- [x] 提供禁用 KCP、强制 KCP 和自动选择三种可审计配置。

验收门禁：UDP 被防火墙完全阻断时仍可通过 TLS/TCP 建立 RDP；切换过程无重复、串流和权限继承。

### P1：公网 Beta 前完成

#### 4.5 NAT 重绑定、断线恢复与 route 生命周期

- [ ] DATA 包来源地址变化不能仅凭 route ID 接管，必须重新执行带 MAC 的绑定。
- [ ] NAT 重绑定绑定 session、role、generation、nonce 和控制连接状态。
- [ ] 短时网络切换保留有上限的恢复窗口，超时后创建新 generation 和新密钥。
- [ ] 不复用旧 KCP conv、packet sequence、nonce 前缀或绑定 nonce。
- [x] 在线控制心跳续租已激活 route，端点认证 HELLO 保活，断开撤销与过期后拒绝续租。
- [ ] 恢复失败只影响当前 Viewer，不关闭 Server 的其他 session。
- [ ] 测试 Wi-Fi/有线切换、端口映射变化、休眠唤醒和 Relay 短时不可达。

#### 4.6 密钥轮换与密码协议审查

- [ ] 定义基于时间、字节数、sequence 上限和恢复事件的 key epoch 轮换条件。
- [ ] 新旧 epoch 只允许有上限的短暂过渡窗口，随后清零旧密钥。
- [ ] 密钥轮换消息绑定完整 transcript、session、route、generation 和双方角色。
- [ ] 拒绝 epoch 回退、跳跃、重复 confirmation 和跨 session 消息。
- [ ] 崩溃转储默认不包含密钥材料；所有敏感临时缓冲区生命周期结束时清零。
- [ ] 对 commit/reveal + SAS + confirmation 组合做独立密码协议评审。
- [ ] 增加第二实现或测试工具的互操作向量，不只用同一套 C++ 代码自证。

#### 4.7 协议 v2 能力协商

- [x] 首帧 `HELLO` 包含协议版本、构建版本、角色、能力位、随机 nonce 和最大帧。
- [x] 已协商 `KCP_DATA`、`TLS_TCP_FALLBACK`、`DIRECT_STREAM`、`E2E_AEAD`、
      `DEVICE_IDENTITY_V2`、`MULTI_VIEWER` 和 `TASK_CHANNELS`。
- [ ] 为尚未实现的 `LOOPBACK_BRIDGE` 与 `KEY_ROTATION` 定义能力位和兼容状态机。
- [x] 版本或必要能力不兼容时返回结构化错误，不靠断开猜测原因。
- [ ] DATA_OFFER 明确列出可选 transport，双方 DATA_ACCEPT 后才签发 UDP route。
- [ ] 旧 v1 客户端只能在可信测试模式使用，公网 Relay 默认拒绝明文 v1。
- [ ] 协议字段保留长度和未知扩展跳过规则，避免每次加字段都破坏兼容。

#### 4.8 KCP 参数、MTU 和拥塞公平性

- [ ] 保持 UDP datagram 上限不超过 1200，或通过受控 Path MTU 探测调整。
- [ ] 从外层 header、AEAD tag 和 KCP header 反推 MTU，禁止独立魔法数字。
- [ ] 提供 `baseline`、`interactive`、`lossy` 参数档，并记录版本。
- [ ] 参数选择基于 RTT、丢包、乱序和 CPU 数据，不只凭主观流畅度。
- [ ] 对连续超时、过量重传和接收窗口停滞设置断路条件。
- [ ] 多 session 采用公平调度或配额，避免单个 Viewer 占满上行。
- [ ] RDP 与大文件使用独立 lane/队列；文件传输不得占用控制心跳和权限消息预算。
- [ ] 记录 KCP RTT、RTO、重传、快速重传、窗口、队列、吞吐和丢包指标。

#### 4.9 可观测性和可诊断性

- [ ] 为一次连接生成 correlation ID，贯穿 Client、Server 和 kturn，且不能作为认证凭证。
- [ ] 日志只记录匿名 session 前缀、角色、阶段、错误码和耗时。
- [ ] 禁止记录 KEY、token、完整 IP、invitation、ECDH 公钥组合、payload 和文件内容。
- [ ] 指标至少包括控制连接、活动 route、绑定成功率、KCP 建立率、降级率和断开原因。
- [ ] 诊断包由用户主动导出，默认脱敏并显示将要包含的字段。
- [ ] 健康检查区分进程存活、TLS listener、UDP data plane 和 route registry。
- [ ] UI 能导出一次 session 的状态时间线，而不是只有自由文本日志。

### P2：课程高分与产品完整性

#### 4.10 老师流程兼容性证据

- [ ] 保存老师兼容 Loopback 模式的 0-7 步截图、日志和抓包说明。
- [ ] 同一环境下对比 Loopback 与 Direct COM 的建连时间、CPU、内存和本地跳数。
- [ ] 证明两种后端使用相同 KCP/AEAD，不因兼容模式降低公网安全性。
- [ ] 解释为什么 Direct COM 是工程优化，而不是遗漏老师的本地桥接步骤。
- [ ] Loopback 失败时可显式切回 Direct，Direct API 不可用时可显式选择 Loopback。

#### 4.11 公网、弱网和长稳证据

- [ ] 至少两台独立 Windows 机器经公网 kturn 完成真实 RDP 画面和键鼠验收。
- [ ] 覆盖不同运营商、IPv4 NAT、UDP 可用和 UDP 完全封锁环境。
- [ ] 固定执行 0%、1%、5%、10% 丢包和 50/100/200/300 ms RTT 档位。
- [ ] TCP/TLS 与 KCP 在相同环境、相同画面操作下执行 A/B，不预设 KCP 一定更快。
- [ ] 至少 8 小时单 Viewer 和多 Viewer 长稳，记录内存、句柄、线程、route 和密钥轮换。
- [ ] 注入 Relay 重启、端点断网、证书错误、磁盘满、慢接收方和消息乱序。
- [ ] 测试报告记录失败和限制，不只保留成功截图。

#### 4.12 多 Viewer、权限和数据隔离

- [ ] 每个 Viewer 使用独立 invitation、session、route、conv、key epoch 和 KCP 队列。
- [ ] A 的 UDP、控制、任务或 key exchange 消息不能进入 B 的 session。
- [ ] 控制权仍由 Server 人工批准，同一时间最多一个 `INTERACTIVE`。
- [ ] 数据后端恢复或降级不能继承过期控制权。
- [ ] 单个 Viewer 慢、断开或被攻击不能阻塞其他 Viewer。
- [ ] 测试 2、4、8 个 Viewer 的资源曲线和拒绝上限。

#### 4.13 部署、更新和运维

- [ ] kturn 以低权限账户运行，证书私钥使用最小 ACL，禁止进入仓库和日志。
- [ ] 配置、证书、日志、审计和临时文件使用独立目录和权限。
- [ ] 提供证书续期、热加载或可控重启方案，并验证续期失败告警。
- [ ] 发布包包含版本、源码 commit、依赖清单、许可证和 SHA-256。
- [ ] 更新包进行代码签名和完整性验证，失败时保留可回滚版本。
- [ ] 备份配置不包含私钥、一次性令牌或活动 session 密钥。
- [ ] 建立容量告警、连接失败率告警、证书到期告警和 UDP 异常流量告警。
- [ ] 提供撤销全部 session、禁用新配对和紧急关闭公网入口的运维开关。

## 5. 不应照搬老师方案的部分

| 老师图中的简化 | 不直接照搬的原因 | 推荐替代 |
| --- | --- | --- |
| `channel_id` 同时用于房间和匹配 | 概念混用，容易跨 session 注入和错误复用 | KEY、session、route、generation、conv 分离 |
| 9 字节注册、14 字节响应 | 缺少版本、长度、请求关联和扩展能力 | 固定头 + 有界 payload + 结构化错误 |
| 配对后 TCP 不再传字节 | 失去权限、心跳、撤销、恢复和降级控制 | 长期 TLS 控制连接 |
| 返回对端公网地址 | Relay 模式不需要暴露对端地址，增加隐私面 | kturn 根据认证 UDP hello 绑定来源 |
| 裸 UDP hello | 可被伪造、抢占或放大 | 带角色/session/generation/nonce 的 HMAC hello |
| 固定扫描 5001-5999 | 端口冲突、可预测并扩大本地攻击面 | OS 分配回环临时端口 |
| 两字节 `KR` | 无 session、版本、角色或认证 | 结构化且带 MAC 的本地 ready 握手 |
| 直接字符串改 invitation XML | 结构变化、重复节点或编码可导致错误改写 | 受约束 XML 解析、结构验证和 fail closed |
| invitation 走 KCP 数据流 | 控制凭证与桌面字节混流，不利于授权和恢复 | invitation 走 TLS 控制面，RDP 走 KCP |
| 没有数据加密/重放说明 | 公网 Relay 可观察或篡改内容 | E2E AEAD、方向密钥、epoch 和重放窗口 |

## 6. 推荐目标架构

```text
Server Win32                                              Client Win32
SharingSession                                            Viewer ActiveX
      |                                                         |
      +-- Direct COM Transport -------- selectable -------------+
      |                                                         |
      +-- Hardened Loopback Bridge ---- selectable -------------+
                    |                         |
                 IRDSTunnelBackend / bounded byte stream
                    |                         |
              KCP + E2E AEAD  <---- UDP ----> KCP + E2E AEAD
                    \                         /
                     +------ public kturn ---+
                           route only

Server/Client ===== TLS control connection ===== public kturn
REGISTER / CONNECT / capabilities / DATA_OFFER / ECDH / invitation
permission / heartbeat / recovery / fallback / close / task metadata
```

约束：Direct 和 Loopback 只改变本机 RDP 接入方式，不改变公网 KCP、AEAD、route 和控制协议的
安全语义。

## 7. 推荐实施顺序

### Phase G0：冻结当前安全 KCP 基线

- [x] 已提交 `8741cfb`：临时 ECDH、SAS、HKDF、AES-GCM、epoch 和防重放。
- [ ] 为真实三进程 RDP/KCP 人工验收建立可重复脚本和证据模板。

### Phase G1：公网安全门禁

- [x] 完成 Schannel ↔ Go TLS、证书/hostname 验证和 TLS/TCP fallback 核心链路。
- [x] 完成随机一次性配对令牌、失败限速和单实例公网资源配额；跨实例配额仍待实现。
- [ ] 门禁：控制面抓包无明文，错误证书 fail closed，UDP 禁用时可安全 fallback。

### Phase G2：老师兼容后端

- [ ] 定义统一 tunnel backend，封装当前 Direct 路径。
- [ ] 实现加固 Loopback Bridge、XML 解析和结构化 ready 握手。
- [ ] 门禁：两种后端同一测试集合通过，运行时只能选择一条数据路径。

### Phase G3：恢复、轮换和观测

- [ ] NAT 重绑定、KCP 恢复、明确降级、key epoch 轮换和 session 时间线。
- [ ] 门禁：网络切换/故障注入不串流、不复用 nonce、不继承过期权限。

### Phase G4：公网 A/B 与长稳

- [ ] 独立双机、不同网络、弱网、8 小时长稳、多 Viewer 和资源曲线。
- [ ] 门禁：发布测试报告、已知限制和可复现证据包。

## 8. Definition of Done

只有同时满足以下条件，才可以声称“比老师方案更优秀且完整”：

- [ ] 能完整演示老师的三方 TCP 配对、UDP/KCP 和本地桥接流程。
- [ ] Direct COM 优化后端有同等功能，并用数据证明减少了本地跳数或资源消耗。
- [ ] 公网控制面通过可信 TLS 和服务器身份验证，任何证书错误 fail closed。
- [ ] UDP/KCP 数据端到端认证加密，具备 nonce 唯一性、重放防护和密钥轮换。
- [ ] 配对、设备身份、撤销、限速、配额和审计形成完整闭环。
- [ ] UDP 被阻断时只降级到 TLS/TCP，不降级到不安全链路。
- [ ] 多 Viewer 的数据、密钥、权限、恢复和资源完全隔离。
- [ ] x64/x86、Debug/Release、Go test/vet 和安全负向测试全部通过。
- [ ] 独立双机公网 RDP、弱网 A/B、长稳和故障注入都有证据。
- [ ] 未完成项在 README、测试报告和答辩材料中如实标注，不用 `Implemented` 替代 `Verified`。

## 9. 外部标准与实现参考

- Microsoft Schannel：服务器证书链、有效期、撤销、用途和主机名验证：
  <https://learn.microsoft.com/windows/win32/secauthn/manually-validating-schannel-credentials>
- Go `crypto/tls`：<https://pkg.go.dev/crypto/tls>
- TLS 1.3：RFC 8446，<https://www.rfc-editor.org/info/rfc8446/>
- HKDF：RFC 5869，<https://www.rfc-editor.org/info/rfc5869/>
- AES-GCM：NIST SP 800-38D，<https://csrc.nist.gov/pubs/sp/800/38/d/final>
- TLS 部署参考：NIST SP 800-52 Rev. 2，<https://csrc.nist.gov/pubs/sp/800/52/r2/final>

密码协议仍需独立审查；引用标准和通过单元测试不等于实现已经获得安全认证。
