# kturn/KCP 工程化升级技术清单

本页保留设计阶段的目标清单。最新实现与验收状态以
[需求追踪矩阵](requirements-traceability.md) 和 [测试报告](test-report.md) 为准，历史未勾选项不代表当前代码缺失。

本文以老师给出的 `srv / kturn / cli` 三方连接流程为主线，结合当前仓库已经完成的
Go Relay、Win32 UI、RDP Sharing、自定义 Transport Stream、多人权限、任务通道和 M6
能力，规划一条可回退、可测试、可观测且不推倒重来的升级路线。

老师图片逐步差异、当前缺口和公网优先级见
[老师架构差距与公网工程化优化清单](teacher-architecture-gap-and-optimization-checklist.md)。

## 1. 目标与原则

### 1.1 总体目标

- [ ] 保留老师方案的 TCP 注册/配对与 UDP/KCP 桌面数据隧道。
- [ ] 将控制面和数据面物理分离，避免桌面或文件流量阻塞权限、心跳和关闭消息。
- [ ] 控制连接在配对后继续保持，不在 KCP 建立后立即断开。
- [ ] kturn 只负责认证后的路由和转发，不解析 RDP、终端或文件内容。
- [ ] 保留当前 TCP framed tunnel，作为 UDP 不可用时的自动降级路径。
- [ ] 支持一个 Server 对多个 Client，每个 Viewer 使用独立 session 和数据隧道。
- [ ] 任何优化结论都由基线、弱网和故障注入数据支撑，不预先宣称低延迟。

### 1.2 工程原则

- [ ] 不重写现有 UI、RDP、权限、命令、文件、终端、诊断、录屏和备份业务层。
- [ ] 用传输接口隔离 TCP、KCP、直接 COM Transport Stream 和本地桥接实现。
- [ ] 新路径使用功能开关逐步启用；任一步失败都能切回已验证的 TCP 路径。
- [ ] 配对码、session ID、KCP conv ID、授权令牌和加密密钥使用不同概念和生命周期。
- [ ] 不把 channel ID、端口号或 KCP conv ID 当作身份认证凭证。
- [x] 不自行设计密码算法；数据面只组合 CNG ECDH、HKDF-SHA-256 和 AES-256-GCM 标准原语。
- [ ] 所有队列、帧、会话、超时、重试、日志和资源使用均有明确上限。
- [x] `Implemented`、`Verified on this machine`、`Externally Verified` 分开记录。

## 2. 当前能力基线

以下能力直接复用，升级时必须保持回归通过。

- [x] Go TCP Relay、REGISTER/CONNECT、随机 session ID、心跳、超时和半关闭。
- [x] C++/Go 固定头协议、消息方向检查、长度上限和 session 隔离。
- [x] Win32 Client/Server 原生 UI 与后台网络线程。
- [x] `IRDPSRAPISharingSession2::ConnectUsingTransportStream` Server 接入。
- [x] Viewer 自定义 Transport Stream 接入。
- [x] 一个 Server 对多个 Viewer、唯一控制者和权限撤销。
- [x] 命令、文件、终端、诊断、远程浏览、备份和录屏工作流。
- [x] x64/x86、Debug/Release 构建和现有 CTest/Go 测试。
- [x] ADR、需求追踪、测试报告、已知限制和安全威胁模型。
- [ ] 独立双机、局域网、公网、弱网、长稳和完整故障注入基线。

## 3. 目标拓扑

```text
Server Win32                                      Client Win32
SharingSession / Viewer-independent state         Viewer / UI
        |                                                |
        | IRDSTunnelBackend                              | IRDSTunnelBackend
        |                                                |
        +-- direct COM stream ---------------------------+
        |        or teacher-compatible loopback bridge   |
        |                                                |
        +-- KCP endpoint ===== encrypted UDP ===== KCP endpoint
                         \                       /
                          \ UDP 50033           /
                           +---- Go kturn ------+
                           | session router      |
                           | NAT binding         |
                           | quotas / metrics    |
                           +---------+-----------+
                                     |
                           TLS/TCP 50031 control
                                     |
                      REGISTER / CONNECT / INVITE
                      permission / heartbeat / close
                      task metadata / fallback negotiation
```

### 3.1 三层职责

- [ ] 控制面：TLS/TCP，负责注册、配对、能力协商、invitation、权限、心跳和关闭。
- [ ] 交互数据面：UDP/KCP，负责每个 Viewer 的 RDP 字节流。
- [ ] 大数据面：独立 bulk lane 或现有 TCP 文件通道，避免抢占 RDP 交互队列。
- [ ] 降级面：UDP 受阻或 KCP 建立失败时，切换为现有 framed TCP tunnel。

### 3.2 两种 RDP 接入后端

- [ ] `DirectTransportBackend`：复用当前 COM Transport Stream，减少本地端口和 XML 改写。
- [ ] `LoopbackBridgeBackend`：实现老师图中的本地 Listener、invitation 映射和桥接线程。
- [ ] 验收演示默认可选择 `LoopbackBridgeBackend`，明确对应老师流程图。
- [ ] 工程运行可根据系统能力优先选择直接后端，并保留桥接后端作为兼容路径。
- [ ] 两种后端必须通过相同的 `IRDSTunnelBackend` 接口和一致的状态机测试。

## 4. 必须先完成的架构决策

- [ ] ADR-K01：控制面与数据面分离，以及为什么控制连接必须长期保持。
- [x] ADR-K02：KCP 端到端终止在两个 Win32 端点，kturn 只转发 UDP 数据报。
- [ ] ADR-K03：直接 COM Transport 与本地 TCP Bridge 的选择、兼容性和回退关系。
- [ ] ADR-K04：UDP 失败时回退到 TCP 的触发条件、用户提示和审计规则。
- [x] ADR-K05：端到端加密、Relay 可见信息和密钥生命周期。
- [ ] ADR-K06：RDP、文件和控制消息的 QoS 与独立队列策略。
- [ ] ADR-K07：协议 v1/v2 兼容期和旧客户端拒绝/降级行为。
- [ ] 更新威胁模型：UDP 欺骗、放大攻击、重放、NAT 重绑定、令牌泄漏和资源耗尽。
- [ ] 画出单 Viewer、多 Viewer、重连、降级和 Server 下线五张时序图。

## 5. 控制协议 v2 清单

### 5.1 连接与能力协商

- [ ] TCP 默认端口为 50031，但允许配置，不在业务代码硬编码。
- [ ] 公网控制面使用 TLS 1.3，并校验服务端证书和主机名。
- [x] 首帧增加 `HELLO`：协议版本、角色、能力位、构建版本、随机 nonce 和最大帧。
- [ ] 控制帧继续携带 128-bit session ID；`generation` 不能替代 session 路由标识。
- [x] 已协商 `KCP_DATA`、`TCP_FALLBACK`、`DIRECT_STREAM`、`E2E_ENCRYPTION`、
      `DEVICE_IDENTITY_V2`、`MULTI_VIEWER` 和 `TASK_CHANNELS`。
- [ ] `LOOPBACK_BRIDGE` 与 key rotation 能力待对应实现完成后加入。
- [x] 不兼容版本返回结构化错误，不直接静默断开。
- [x] REGISTER/CONNECT 使用限速和失败退避，不在日志中记录配对 token；细粒度审计仍待补充。

### 5.2 session 与数据通道协商

- [ ] Relay 为每个 Client 生成独立 128-bit 随机 session ID。
- [ ] 每个 session 分配独立 KCP conv ID；conv ID 只负责复用，不负责认证。
- [ ] 配对完成后发送 `DATA_OFFER`，包含可用传输、kturn UDP 地址和有效期。
- [ ] 两端分别返回 `DATA_ACCEPT`，再由 Relay 发放短时 UDP 绑定凭证。
- [ ] 每个端点获得独立 UDP 绑定 MAC 密钥；它与端到端数据加密密钥严格分离。
- [x] 通过控制通道交换端点临时 ECDH 公钥，派生端到端数据密钥。
- [ ] UDP 绑定凭证与角色、session、端点、有效期和控制连接绑定。
- [ ] invitation 继续通过控制通道传输，禁止写入普通日志。
- [ ] 数据隧道建立失败不能破坏控制会话，应允许重试或 TCP 降级。

### 5.3 控制状态机

- [ ] `Disconnected -> TlsConnected -> Registered/Connected -> Paired`。
- [ ] `Paired -> DataBinding -> Streaming`。
- [ ] `Streaming -> Recovering -> Streaming` 支持短时网络恢复。
- [ ] `DataBinding/Recovering -> TcpFallback -> Streaming` 支持自动降级。
- [ ] 任意状态可进入 `Closing -> Closed`，关闭操作必须幂等。
- [ ] 数据隧道断开不能自动继承旧控制授权；恢复后复核 session 与租约。
- [ ] Server 控制连接断开时关闭其全部 session；单个 Client 断开不影响其他 Viewer。

## 6. UDP 绑定与 kturn 清单

### 6.1 kturn 服务边界

- [ ] 新增 `relay-go/cmd/kturn`，或将现有 Relay 拆为明确的 control/data 子模块。
- [ ] UDP 默认端口为 50033，可配置并支持 IPv4/IPv6 监听策略。
- [ ] kturn 不终止 KCP、不重组 RDP 流、不解析 invitation 和业务消息。
- [ ] kturn 只维护 session、A/B 端点地址、绑定状态、最后活动时间和配额。
- [ ] 同一 Server 的多个 Client 使用独立 route，禁止跨 session 转发。
- [ ] Server 控制连接消失时批量撤销对应 UDP route。

### 6.2 UDP 握手

- [ ] 定义固定大小 `DATA_HELLO`，包含 magic、版本、session、role、nonce 和 MAC。
- [ ] 未通过控制面签发凭证的 UDP 包一律丢弃且限频记录。
- [ ] A/B 两端均认证后才发送 `DATA_READY`，禁止提前形成反射放大。
- [ ] 每个 session 只接受当前绑定端点；地址变化必须重新认证。
- [ ] NAT 重绑定支持短时窗口，但不能仅凭来源 IP 或 conv ID 接管会话。
- [ ] 使用有上限的 keepalive 保持 NAT 映射；无活动 route 自动过期。
- [ ] 握手包和错误响应设置严格放大系数上限。

### 6.3 并发与资源

- [ ] UDP 主循环不为每个数据包创建 goroutine。
- [ ] route 表使用明确的并发模型，避免全局锁覆盖实际转发热路径。
- [ ] 每个 endpoint/session 设置包速率、带宽、队列长度和内存上限。
- [ ] Relay 按 session 做公平调度，单个大流量会话不能饿死其他会话。
- [ ] 超额数据包有指标和限频日志，不打印 payload。
- [ ] 优雅退出时停止接收、通知控制面、清理 route，并等待工作线程退出。

## 7. KCP 端点清单

### 7.1 依赖选择

- [ ] 优先让两个 Win32 端点使用同一份固定版本 KCP C/C++ 实现。
- [ ] Go kturn 只转发 KCP 数据报，避免 C++/Go 两套 KCP 状态机互操作风险。
- [ ] 固定依赖版本或 commit、校验下载哈希、记录许可证并生成依赖清单。
- [ ] 禁止未经审查的二进制静态库直接进入仓库。
- [ ] 为 KCP 输入、输出、时钟、分配器和日志提供项目封装层。

### 7.2 参数与分片

- [ ] 初始 UDP datagram 目标不超过 1200 字节，避免常见公网路径 IP 分片。
- [ ] 从外层协议头、AEAD tag 和 KCP header 反推 KCP MTU，不使用拍脑袋常量。
- [ ] 参数使用 `baseline`、`interactive`、`lossy` 等配置档，不散落魔法数字。
- [ ] `nodelay`、interval、fast resend、window 和拥塞控制参数通过测试数据确定。
- [ ] 发送/接收窗口与内存预算联动，禁止无界增长。
- [ ] 定时更新使用单调时钟，处理系统时间跳变和 32-bit tick 回绕。

### 7.3 数据流与背压

- [ ] KCP 输出通过单一 UDP 发送队列，处理短写、暂时不可写和关闭竞态。
- [x] 每次 KCP Output（包括重传）分配新的外层 packet sequence，再执行一次 AEAD 封装。
- [x] KCP 输入先验证外层包，再交给 KCP；非法长度和未知 session 直接拒绝。
- [ ] KCP 流对上提供完整读写、取消、半关闭和错误传播语义。
- [ ] 所有缓冲区有上限；慢消费者触发背压、降级或明确断开。
- [ ] RDP 交互与 bulk 文件传输使用独立 lane/conv，防止文件流造成交互队头阻塞。
- [ ] 控制消息永远不进入 KCP 大数据队列。

## 8. 数据安全清单

- [ ] TCP 控制面启用 TLS 1.3，开发环境明示测试证书，生产环境禁止跳过校验。
- [x] 端点通过控制面交换临时 ECDH P-256 公钥，并以 commit/reveal 固定临时密钥候选。
- [x] 使用 HKDF-SHA-256 从共享秘密、session 和握手 transcript 派生方向密钥。
- [x] UDP 内层 KCP 数据使用 AES-256-GCM 加密和认证。
- [x] 上行、下行使用不同密钥；不同 session 和 key epoch 不复用密钥。
- [x] 外层包包含 key epoch 和单调 packet sequence，接收端维护 128 包重放窗口。
- [ ] 每次重新配对或超过密钥寿命后轮换密钥；旧 epoch 只保留短暂过渡窗口。
- [x] kturn 能路由但不能读取 KCP/RDP 明文；Relay 日志不包含密钥、payload 或 invitation。
- [x] 一次性配对 token 不落盘；Credential Manager 保存 Relay 端点与公开信任记录，CNG 私钥不可导出。
- [ ] 敏感缓冲区在生命周期结束时清零；崩溃转储策略明确。
- [ ] 密码协议实现必须经过独立代码审查和互操作测试，不能仅靠单元测试宣称安全。

## 9. Win32 公共传输层清单

### 9.1 接口抽象

- [ ] 定义 `IRDSTunnelBackend`：start、read、write、shutdown、cancel、metrics 和 state。
- [ ] 实现 `RDSTcpRelayBackend`，封装当前 framed TCP 路径。
- [ ] 实现 `RDSKcpTunnelBackend`，封装 UDP、KCP、AEAD、keepalive 和恢复。
- [ ] 实现 `RDSDirectTransportAdapter`，连接现有 `RDSRdpTransportStream`。
- [ ] 实现 `RDSLoopbackBridgeAdapter`，连接老师流程中的本地 TCP socket。
- [ ] UI、SharingSession 和 Viewer 不直接依赖 KCP API 或 UDP socket。
- [ ] 后端切换只发生在明确状态点，不允许两个数据后端同时向同一 RDP stream 写入。

### 9.2 生命周期与线程

- [ ] 网络 I/O、KCP update 和桥接 pump 不在 UI STA 线程执行。
- [ ] 每个 session 的取消源、线程、socket、KCP 对象和队列有单一所有者。
- [ ] 关闭顺序固定：停止新写入、取消等待、关闭 socket、join 线程、释放 COM。
- [ ] 回调不在持锁状态调用外部对象，避免重入和死锁。
- [ ] 多字段状态使用互斥或串行执行器维护，不用多个 atomic 拼凑不变量。
- [ ] 退出、降级、重连和窗口关闭路径执行相同的幂等清理逻辑。

## 10. Server（被控端）清单

- [ ] Server 经 TLS/TCP 注册，保持控制连接并处理多个 Client session。
- [ ] 每个 Client 创建独立 invitation、参与者名、权限状态和 tunnel backend。
- [ ] KCP 建立成功后才把对应 Transport Stream 接入 SharingSession。
- [ ] 直接模式复用当前 `ConnectUsingTransportStream`。
- [ ] 桥接模式通过可取消 pump 连接本地 RDP socket 与 KCP stream。
- [ ] 默认 Viewer 权限为只读，KCP 建立不等于获得键鼠控制权。
- [ ] Client 数据隧道断开只清理该参与者，不影响其他 Viewer。
- [ ] 控制授权、终端、文件和诊断仍经持久控制连接或独立任务 lane。
- [ ] Server UI 显示当前传输类型、RTT、丢包、降级状态和连接者数量。

## 11. Client（主控端）清单

- [ ] Client 经 TLS/TCP CONNECT 配对，保持控制连接直到用户结束会话。
- [ ] 收到 invitation 后先建立数据 backend，再启动 Viewer 连接。
- [ ] 直接模式设置当前 Viewer Transport Stream，不改写 invitation 网络节点。
- [ ] 桥接模式只绑定 `127.0.0.1`/`::1`，优先让系统分配临时端口。
- [ ] 若课程要求 5001--5999 范围，使用可配置范围并处理端口竞争。
- [ ] 本地 Listener 只接受一个预期连接，设置超时并拒绝额外连接。
- [ ] invitation 使用 XML DOM 安全解析和修改，不用字符串替换或正则表达式。
- [ ] XML 解析禁用 DTD、外部实体和网络访问，保留未知节点以兼容系统版本。
- [ ] Viewer 失败、Listener 超时和 KCP 失败都回到可重试状态并给出明确提示。
- [ ] UI 显示 `KCP`、`TCP fallback`、`Recovering` 等真实状态，不显示虚假成功。

## 12. invitation 与本地桥接清单

- [ ] 先做独立 Spike，验证老师图中的 invitation 节点与目标 Windows 实际格式一致。
- [ ] 保存脱敏后的结构样例和 Windows 版本，不提交真实 invitation。
- [ ] 解析后只修改明确的地址/端口节点，不破坏认证、组名和版本字段。
- [ ] 改写前后执行结构校验；不认识的格式立即停止并回退直接 Transport 模式。
- [ ] Listener 建立成功后再把 invitation 交给 Viewer，避免连接竞态。
- [ ] accept 成功后关闭监听 socket，只保留已接受连接。
- [ ] 双向 pump 正确处理半关闭、短读写、取消、超时和 Viewer 主动断开。
- [ ] ActiveX Viewer 无法在 RDP 握手前发送自定义 preface；不得设计不可实现的本地 token 前导。
- [ ] 使用随机临时回环端口、单次 accept、短超时和首包 RDP 结构校验降低抢连风险。
- [ ] 将同一用户上下文中恶意本地进程抢连列为 Loopback 模式的剩余风险。
- [ ] bridge 不记录 RDP 字节，不在崩溃日志中转储 payload。

## 13. 恢复、降级与兼容性清单

- [ ] KCP 建立有明确超时；超时后询问或自动降级到 TCP。
- [ ] UDP 连续不可达、重传超限或 keepalive 丢失触发 `Recovering`。
- [ ] 短断网允许在有限窗口内重新绑定；超过窗口需要重新认证。
- [ ] 降级前停止旧 KCP 写入并清空/关闭旧 backend，避免双流和乱序。
- [ ] TCP 降级不继承过期控制授权，权限状态由 Server 重新确认。
- [ ] 恢复结果、原因、次数和耗时进入指标与任务审计，但不记录敏感数据。
- [ ] 支持 v1 TCP-only 端点与 v2 Relay 的明确兼容矩阵。
- [ ] Windows 7、Windows 10/11、x86/x64 分别记录直接/桥接模式可用性。
- [ ] 不把编译通过当作目标 Windows 运行兼容性证据。

## 14. 性能与 QoS 清单

- [ ] 建立当前 TCP 实现的 W0 基线：建连时间、RTT、吞吐、CPU、内存和资源增长。
- [ ] KCP 使用相同机器、相同网络档位、相同场景进行 A/B 对比。
- [ ] 分别统计控制面 RTT、数据面 RTT、KCP 重传、丢包、乱序和队列长度。
- [ ] 报告中位数、P95、失败率和样本数，不只报告最佳结果。
- [ ] RDP interactive lane 优先于 file/backup bulk lane。
- [ ] 单 session 和全局带宽均可配置；Relay 实施公平调度和上限。
- [ ] 动态调参只能在预设安全范围内执行，并记录切换原因。
- [ ] CPU 或队列超过阈值时先降级参数或限速，不允许内存无界增长。
- [ ] 长稳测试观察 socket、handle、thread、heap 和 route 数量趋势。

## 15. 可观测性清单

- [ ] 日志使用 UTC、事件 ID、匿名 session 前缀、角色、结果和错误码。
- [ ] 指标至少包含活动控制连接、活动 UDP route、绑定成功率和降级次数。
- [ ] 指标至少包含 KCP RTT、RTO、重传、丢包、乱序、发送/接收队列和吞吐。
- [ ] 指标至少包含建连阶段耗时：TCP、TLS、配对、UDP 绑定、KCP ready、Viewer ready。
- [ ] 为一次连接生成 correlation ID，贯穿 Client、Server 和 kturn 脱敏日志。
- [ ] 健康检查区分进程存活、控制 listener 就绪和 UDP data plane 就绪。
- [ ] 诊断导出由用户主动触发，并默认去除 KEY、token、IP、invitation 和 payload。
- [ ] 错误码稳定、可检索，并映射为用户可理解的 UI 提示。

## 16. 测试清单

### 16.1 单元和协议测试

- [x] 控制协议 application v2 HELLO 编解码、未知版本/字段、缺少必要能力、nonce 和最大帧拒绝。
- [ ] UDP hello、MAC、过期 token、错误角色、错误 session 和重放窗口。
- [ ] route 创建、双端绑定、NAT 重绑定、超时、撤销和并发隔离。
- [ ] KCP adapter 短写、重复包、乱序、丢包、取消和队列上限。
- [ ] AEAD tamper、错误 epoch、重复 sequence 和密钥轮换。
- [ ] invitation XML 合法、缺节点、未知节点、恶意 DTD 和不支持版本。
- [ ] 后端状态机、关闭幂等、降级和权限复核。
- [ ] C++/Go 协议 golden vectors 和 fuzz corpus。

### 16.2 集成测试

- [ ] 本机三个独立进程完成 TCP 控制 + UDP/KCP 双向字节传输。
- [ ] Server 同时连接两个 Client，每个 KCP route 互不串流。
- [ ] 一个 Client 退出，另一个 Viewer 与控制授权不受影响。
- [ ] UDP 禁用时自动回退到 framed TCP。
- [ ] KCP 建立后控制权申请、撤销、心跳和关闭仍可工作。
- [ ] RDP 交互和文件传输并发时控制消息不被阻塞。
- [ ] Direct 与 Loopback 两种后端完成相同的 Viewer 闭环。

### 16.3 弱网和故障注入

- [ ] W0 正常网络。
- [ ] W1 RTT 150--250 ms。
- [ ] W2 丢包 1%--3%。
- [ ] W3 限速 1--2 Mbps。
- [ ] W4 短断网后恢复。
- [ ] W5 长断网后超时和清理。
- [ ] kturn 进程停止/重启，控制连接与数据连接分别观察。
- [ ] TCP 控制连接中断但 UDP 尚存时，停止敏感操作并进入受控恢复。
- [ ] UDP 端口被防火墙阻断。
- [ ] NAT 地址变化、乱序、重复、截断和伪造数据包。
- [ ] Relay 高连接数、单 session 大流量和全局限额。
- [ ] 8 小时及更长 soak，记录 handle、thread、heap、route 和队列趋势。

### 16.4 安全测试

- [ ] 错误证书、过期证书、主机名不匹配和协议降级攻击。
- [x] 错误/过期/重用 token、暴力连接、重复 REGISTER 和 session 猜测核心路径；持续 fuzz/压测仍待补充。
- [ ] UDP 反射/放大、源地址欺骗、token 重放和 route 劫持。
- [ ] 跨 session 注入、错误 role 注入和未授权控制消息。
- [x] invitation、token、数据密钥和 RDP payload 不进入普通日志或审计；崩溃转储策略仍待补充。
- [ ] 本地 Listener 被其他进程抢占或抢先连接时安全失败。

## 17. CI、依赖与发布清单

- [ ] CI 构建 Go、Win32 x64/x86、Debug/Release 和 KCP 依赖。
- [ ] CI 执行协议、状态机、route、KCP adapter 和回退测试。
- [ ] 网络仿真与长稳测试放入可重复的 nightly/job，不拖慢每次提交。
- [ ] 固定编译器、SDK、Go 和 KCP 版本；升级走独立 PR。
- [ ] 生成第三方依赖、许可证和 SHA-256 清单。
- [ ] kturn 提供最小权限部署用户、配置样例、日志轮转和优雅停止方式。
- [ ] 防火墙只开放配置的 TCP 50031 和 UDP 50033；管理端口不暴露公网。
- [ ] 密钥和证书通过部署环境注入，不进入镜像、仓库或默认配置。
- [ ] Release 包含版本、commit、协议版本、兼容矩阵、已知限制和回滚步骤。
- [ ] 从干净机器复现部署，并保存脱敏后的日志、截图和演示视频。

## 18. 分阶段实施清单

### Phase K0：冻结基线与设计

- [ ] 为当前 TCP-only M6 状态打可回退 tag。
- [ ] 跑完现有 Go、CTest、x64/x86 Debug/Release，保存基线报告。
- [ ] 完成 ADR-K01 至 ADR-K07、威胁模型和五张时序图。
- [ ] 与老师确认“直接 COM Transport + 老师兼容桥接双后端”是否接受。

### Phase K1：控制面 v2

- [ ] TLS、HELLO/capabilities、数据通道协商和兼容状态机。
- [ ] 不接 KCP，先用测试 UDP echo 验证绑定凭证和 route 生命周期。
- [ ] 门禁：控制面 v1/v2 回归通过，UDP route 不串 session。

### Phase K2：KCP 核心

- [ ] C++ KCP adapter、AEAD、队列、计时器和指标。
- [ ] 本机两端经 kturn 完成独立 KCP 流测试。
- [ ] 门禁：弱网注入下无崩溃、无越界、无跨 session 数据。

### Phase K3：RDP 接入

- [ ] 先接现有 Direct Transport Backend，快速形成真实 RDP/KCP 闭环。
- [ ] 再实现老师图中的 Loopback Bridge 与 invitation 安全改写。
- [ ] 门禁：两种后端至少连续三轮成功，失败能回退 TCP。

### Phase K4：多人、任务和 QoS

- [ ] 两个 Viewer 独立 KCP route、唯一控制者和断开隔离。
- [ ] RDP 与 bulk lane 分离，文件并发不阻塞控制面。
- [ ] 门禁：多人、文件、终端和权限全量回归。

### Phase K5：弱网、安全与发布

- [ ] W0--W5、故障注入、长稳、受限环境和双机公网测试。
- [ ] 安全复核、依赖复核、干净环境部署和演示证据。
- [ ] 门禁：P0/P1 项 Verified，未完成项有老师认可的替代边界。

## 19. 最终 DoD

- [ ] 连接流程与老师给出的 srv/kturn/cli 图逐步对应，并有真实时序证据。
- [ ] 控制面持续在线，KCP 数据面建立/失败/恢复/降级状态明确。
- [ ] UDP/KCP 与 TCP fallback 均完成真实 RDP 闭环。
- [ ] 两个 Viewer 同时在线且数据、权限和资源完全隔离。
- [ ] 所有公网控制消息加密，UDP 数据端到端认证加密。
- [ ] 弱网报告证明 KCP 的收益和代价；没有收益时如实保留 TCP。
- [ ] 失败不会导致 UI 卡死、权限泄漏、跨 session 串流或资源无界增长。
- [ ] x64/x86、Debug/Release、CI、依赖、许可证和回滚资料完整。
- [ ] README、架构、协议、部署、测试、威胁模型和已知限制同步更新。
- [ ] 最终答辩能说明：老师方案如何落地、当前系统如何复用、工程化增强解决了什么风险。

## 20. 明确禁止事项

- [ ] 禁止为了展示 KCP 删除已验证的 TCP fallback。
- [ ] 禁止把 UDP hello 或 conv ID 当成身份认证。
- [ ] 禁止在公网使用明文控制连接或明文 RDP 数据。
- [ ] 禁止用字符串替换修改 invitation XML。
- [ ] 禁止在 UI 线程运行 socket、KCP update、文件哈希或 bridge pump。
- [ ] 禁止无界缓存、无限重试、无限日志和无限 session 生命周期。
- [ ] 禁止把本机回环成功写成双机、公网或弱网验证成功。
- [ ] 禁止仅凭“采用 KCP”宣称低延迟；必须提供同条件 TCP/KCP 对比数据。

