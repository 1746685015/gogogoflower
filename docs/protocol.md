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
Connected -> REGISTER -> Waiting -> PAIR_OK -> Paired -> CLOSE/EOF
```

Client：

```text
Connected -> CONNECT -> PAIR_OK or PAIR_FAILED -> Paired -> CLOSE/EOF
```

配对后 `TUNNEL_DATA` 和 `INVITATION` 的 session ID 必须完全一致，否则返回 `SESSION_MISMATCH`，且数据不会转发。`INVITATION` 仅允许 Server 发送；Client 伪造该消息会收到 `NOT_AUTHORIZED`。任何一端断开会移除双方会话并关闭对端连接。

## 心跳与超时

- 已注册或配对的端点可发送 `PING`，Relay 使用同一 Request ID 返回 `PONG`。
- 未注册端点发送 `PING` 返回 `NOT_REGISTERED`。
- Server 注册后必须在 `RELAY_PAIR_TIMEOUT` 内完成配对，否则收到 `PAIR_TIMEOUT` 并断开。
- 任意连接超过 `RELAY_IDLE_TIMEOUT` 没有完整消息时收到 `IDLE_TIMEOUT` 并断开。
- 每次写入也有独立截止时间，避免慢接收方永久占用 goroutine。

## 当前限制与后续版本

- 控制和 tunnel 数据目前共用一条分帧连接。
- 当前是一对一配对；多人会话尚未实现。
- Relay 和 C++ Client/Server 已支持主动 PING/PONG。
- `INVITATION` 与 `TUNNEL_DATA` 已接入 M3 RDP transport；Relay 不记录或解析其内容。
- 协议未提供 TLS；公网部署必须先增加服务身份验证与加密。
