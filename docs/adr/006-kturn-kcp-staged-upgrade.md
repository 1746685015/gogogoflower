# ADR-006：分阶段引入 kturn/KCP 数据面

状态：Accepted for staged implementation（2026-11-05）

## 背景

当前系统使用单条 framed TCP 连接承载控制消息、RDP tunnel 和任务消息。该路径已经完成本机
M0-M6 验证，但与课程给出的 `srv / kturn / cli`、TCP 配对和 UDP/KCP 数据隧道流程不同。

升级必须复现课程流程，同时保留现有 TCP 路径作为可回退基线，避免一次性替换网络层导致已验证
的 Viewer、SharingSession、多人权限和任务通道全部失效。

## 决定

1. 控制连接保持为长期 TCP 会话；后续在独立阶段加入 TLS，不在 KCP 建立后关闭控制连接。
2. 新增 UDP route 数据面。kturn 认证端点、维护 route 并转发数据报，但不终止 KCP。
3. KCP 只在两个 Win32 端点终止；Go kturn 不运行第二套 KCP 状态机。
4. 现有 framed TCP tunnel 保留为明确的 fallback，不允许 KCP/TCP 同时写同一 RDP stream。
5. 先实现可独立测试的 UDP Envelope 和 Route 状态机，再选择并锁定 KCP 与 TLS 依赖。
6. Loopback Bridge 用于课程流程验收；当前 Direct COM Transport 保留为工程优化后端。

## 评审修正

- 控制协议 v2 必须保留 128-bit session ID，并增加 generation；两者不能互相替代。
- UDP 绑定使用 Relay 可验证的端点 MAC 密钥；端到端 RDP 数据使用另一套 E2E 密钥。
- 每次 KCP Output（包括重传）使用新的外层 packet sequence 和 AEAD nonce。
- ActiveX Viewer 不能在 RDP 握手前发送自定义本地 preface。Loopback Listener 改用随机临时
  端口、单次 accept、短超时和首包结构校验，并记录本地抢连的剩余风险。
- 第一阶段不把低熵配对码用于数据加密密钥派生，也不自行设计 PAKE。

## 第一纵向切片

- 定义有界、显式字节序的 UDP Envelope。
- 使用密码学随机 route ID、generation 和每端点绑定密钥。
- 使用 HMAC-SHA-256 验证 `DATA_HELLO`。
- A/B 两端认证后 route 才进入 Active。
- Active route 只在已绑定的两个 UDP 地址之间转发不透明 payload。
- 未认证、未知 route、错误 generation、超长和来源不匹配数据包直接丢弃。
- 使用本机 UDP 集成测试证明双向转发、隔离、撤销和超时。

后续同一阶段已经增加固定版本的 KCP 源码、Win32 KCP Adapter/Channel、真实 UDP worker、
`IRDPSRAPITransportStream` KCP 后端和 TCP 自动回退。本机测试已证明有丢包条件下的双向 KCP
字节流；但仍不宣称已完成 TLS、E2E AEAD、公网性能结论或真实 RDP 画面验收。

## 代价与风险

- 过渡期同时维护 TCP 和 UDP 两套数据路径，状态机和测试数量增加。
- Loopback Bridge 依赖目标 Windows 的 invitation 结构，必须先做脱敏样例 Spike。
- TLS、E2E 认证和 KCP 参数仍需单独 ADR 与依赖审查。
- UDP route 本身不能证明弱网性能收益，必须在真实 KCP/RDP 闭环后做同条件 A/B 测试。

## 回退

任何阶段失败时关闭 UDP route，并继续使用当前 framed TCP tunnel。升级代码不得删除或改变当前
TCP 协议语义，直到 KCP 路径通过完整回归和外部验收。

## 验证

- `go test ./...`
- `go vet ./...`
- UDP Envelope 单元测试和 fuzz seeds。
- Route 状态机单元测试。
- 两个真实 UDP socket 经 kturn 双向转发的集成测试。
- 现有 C++ x64/x86 CTest 回归。

