# kturn/KCP 升级现状映射

## 目的

本文件把 V2 设计中的目标模块映射到当前仓库，避免把计划项误写成已实现项。

| V2 能力 | 当前实现 | 升级动作 | 初始状态 |
| --- | --- | --- | --- |
| 长期控制连接 | `RDSRelayConnection` + Go Relay | 保留并增加能力协商/TLS | Implemented, TLS pending |
| 128-bit session | C++/Go v1 固定头 | v2 保留 session 并增加 generation | Verified Local |
| TCP fallback | `TUNNEL_DATA` | 保持现有协议语义 | Verified Local |
| UDP Envelope | Go/C++ `RDU2` codec + golden vector | 保持 1200-byte datagram 上限 | Verified Local |
| UDP Route | Go route registry + `cmd/kturn` | 认证绑定、READY、撤销、超时和双向转发 | Verified Local |
| KCP Endpoint | Win32 Adapter/Channel/UDP Session | 单所有者线程、有界队列和 stream 语义 | Verified Local |
| TLS 控制面 | 无 | 单独选择 Schannel/兼容 TLS 后端 | Planned |
| E2E AEAD | P-256 commit/reveal + 人工 SAS + HKDF + AES-256-GCM | 每 session/方向独立密钥、AAD、epoch、nonce 和重放窗口 | Verified Local / external review pending |
| Loopback Bridge | 仅有回环可行性探针 | invitation Spike 后实现 | Planned |
| Direct COM Transport | `RDSRdpTransportStream` | TCP/KCP 双后端，单次会话只选一条路径 | Verified Local |
| 多 Viewer | Session route + participant map | 每 Viewer 独立 UDP/KCP Session | Implemented / external soak pending |
| 权限与任务 | M4-M6 控制和任务消息 | 继续走长期控制面 | Verified Local |
| 弱网/长稳 | 无完整证据 | KCP 闭环后执行 W0-W9 | Not Started |

## 已完成的当前切片

1. 冻结并回归当前 TCP 基线。
2. 完成 UDP Envelope、二进制 Data Offer、Route 和 READY 状态机。
3. 连接 Session Manager 与短时 UDP route 凭证发放。
4. 固定官方 KCP commit，并实现 Win32 stream adapter、channel 和 UDP worker。
5. 将 `IRDPSRAPITransportStream` 接到 KCP 后端；无 Data Offer 时继续使用 TCP。
6. 完成 x64/x86 Debug 全量测试和 Release 编译。
7. 完成带人工验证码核验的临时 ECDH、方向密钥、AES-GCM、nonce 唯一性和防重放；只有双方确认后才启动 KCP。

当前真实 UDP/KCP 测试会主动丢弃约 1/9 的数据报，并校验 128 KiB 双向字节流一致性。
该结果是本机工程证据，不替代公网、真实 RDP 画面和长稳实验。

## 下一阶段

1. 为控制面增加 TLS 和服务端身份验证。
2. 对端到端握手做独立密码协议评审，并增加长期设备身份或经过审查的 PAKE 方案。
3. 执行真实 Server/Client/kturn 三进程 RDP 画面验收与 TCP/KCP A/B。
4. 完成老师兼容 Loopback Bridge、弱网、长稳、指标和证据包。
