# Relay 控制协议 v1

## 传输与字节序

- TCP 字节流。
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
| 1 | REGISTER | Server → Relay | JSON `{"Key":"..."}` |
| 2 | REGISTER_OK | Relay → Server | 空 |
| 3 | CONNECT | Client → Relay | JSON `{"Key":"..."}` |
| 4 | PAIR_OK | Relay → 两端 | 空；session ID 在头中 |
| 5 | PAIR_FAILED | Relay → Client | 错误 JSON |
| 6 | PING | Endpoint → Relay | 空 |
| 7 | PONG | Relay → Endpoint | 空 |
| 8 | TUNNEL_DATA | 已配对端点 ↔ Relay | 不透明字节 |
| 9 | CLOSE | 双向 | 空 |
| 10 | ERROR | Relay → Endpoint | 错误 JSON |
| 11 | INVITATION | Server → Relay → Client | 不透明 UTF-8 invitation；禁止记录 |
| 12 | CONTROL_REQUEST | Client → Relay → Server | 空；申请控制 |
| 13 | CONTROL_GRANTED | Server → Relay → Client | 空；批准唯一控制者 |
| 14 | CONTROL_DENIED | Server → Relay → Client | 空；冲突或拒绝 |
| 15 | CONTROL_RELEASE | Client → Relay → Server | 空；主动释放 |
| 16 | CONTROL_REVOKED | Server → Relay → Client | 空；Server 撤销 |

错误 JSON 当前包含 `Code` 和 `Message`。错误内容不得回显 KEY、invitation 或 tunnel payload。

## KEY 约束

- 8 至 128 字节。
- 只允许 Unicode 字母、数字、连字符和下划线。
- 不允许首尾空白。
- 同一时刻不能重复注册。
- KEY 只用于当前原型的配对查找，不是公网安全认证机制。

## 状态

Server：

```text
Connected -> REGISTER -> Waiting -> {PAIR_OK(session N)}* -> CLOSE/EOF
```

Client：

```text
Connected -> CONNECT -> PAIR_OK or PAIR_FAILED -> Paired -> CLOSE/EOF
```

配对后所有 tunnel、invitation 和控制帧的 session ID 必须属于发送端，否则返回 `SESSION_MISMATCH`，且消息不会转发。`INVITATION` 与控制决定仅允许 Server 发送；控制请求/释放仅允许 Client 发送。Client 断开只删除自己的 route 并通知 Server；Server 断开会关闭全部关联 Client。

## 多人和控制状态

- 一个 Server 注册 KEY 后保持可配对，可产生多个互不相同的 session ID。
- 每个 Client 只能使用自己的 session ID；Server 使用头中的 session ID 选择目标 Client。
- 默认参与者为 `VIEW`。`CONTROL_REQUEST` 只创建待审批状态，不自动提升权限。
- 已存在控制者时，其他请求立即收到 `CONTROL_DENIED`。
- Server 批准后设置指定 RDP attendee 为 `INTERACTIVE` 并发送 `CONTROL_GRANTED`。
- `CONTROL_RELEASE`、`CONTROL_REVOKED`、默认 300 秒租约到期或控制者断开都会清空唯一控制者状态。

## 心跳与超时

- 已注册或配对的端点可发送 `PING`，Relay 使用同一 Request ID 返回 `PONG`。
- 未注册端点发送 `PING` 返回 `NOT_REGISTERED`。
- Server 注册后必须在 `RELAY_PAIR_TIMEOUT` 内完成配对，否则收到 `PAIR_TIMEOUT` 并断开。
- 任意连接超过 `RELAY_IDLE_TIMEOUT` 没有完整消息时收到 `IDLE_TIMEOUT` 并断开。
- 每次写入也有独立截止时间，避免慢接收方永久占用 goroutine。

## 当前限制与后续版本

- 控制和 tunnel 数据目前共用一条分帧连接。
- 当前支持一个 Server 与多个独立 Client session；已自动验证两个 Viewer。
- Relay 和 C++ Client/Server 已支持主动 PING/PONG。
- `INVITATION` 与 `TUNNEL_DATA` 已接入 M3 RDP transport；Relay 不记录或解析其内容。
- 协议未提供 TLS；公网部署必须先增加服务身份验证与加密。
