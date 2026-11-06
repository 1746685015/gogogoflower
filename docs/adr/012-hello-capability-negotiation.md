# ADR-012：TLS 后 HELLO 与能力协商

## 状态

Accepted，2026-11-06。

## 背景

原固定头能拒绝未知 frame version，却不能在 REGISTER/CONNECT 前表达端点角色、数据后端、端到端加密、
设备身份版本和最大帧。随着 TCP fallback、KCP、多人和任务通道共存，只靠连接断开会把版本不兼容、
部署错误和攻击混成同一种故障，也可能让旧端点意外进入新握手。

## 决策

- 36 字节 frame 继续使用 version 1；TLS 建立后第一帧必须是 `HELLO`（type 48）。
- `HELLO` 使用 application protocol version 2，携带 build、server/client role、64-bit capability 位图、
  CNG 生成的 256-bit nonce 和端点最大 payload。
- Relay 严格解析单个 JSON object，拒绝未知/重复字段、错误角色、尾随内容、不支持版本和缺少必要能力。
- `HELLO_OK`（type 49）回显 request ID 与 nonce，返回能力交集和双方最大 payload 的较小值；Win32
  再验证空 session ID、build 格式、必要能力和 payload 上界。
- `DIRECT_STREAM`、`E2E_AEAD`、`DEVICE_IDENTITY_V2` 是基线必要能力。普通 Relay 配对要求双方支持
  `TLS_TCP_FALLBACK`，kturn 配对要求双方支持 `KCP_DATA`。
- 协商完成后 C++ 与 Go 的读写路径都执行协商后的 payload 上限。不兼容端点收到稳定结构化错误后关闭。

## 结果

- 旧 Client/Server 不会跳过能力检查进入 REGISTER/CONNECT；版本与部署问题有明确错误码。
- nonce、request ID 和空 session ID 关联请求/响应，减少错误响应、重放或跨状态消息被接受的空间。
- 新增字段不再能偷偷进入当前 schema；需要先定义兼容规则或提升 application version。
- 本 ADR 不等于完整 transport 协商。`DATA_OFFER/DATA_ACCEPT`、自动恢复/TCP 降级、Loopback Bridge
  和 key epoch rotation 仍是独立后续工作。
