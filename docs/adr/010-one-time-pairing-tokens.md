# ADR-010：短期限次配对令牌与在线轮换

## 状态

Accepted，2026-11-06。

## 背景

用户自选的 8-128 字符 KEY 只适合作为课程原型的查找值。即使外层已有 TLS，短 KEY 仍容易被重复使用、
错误保存或在线猜测；直接把 KEY 改为“一次使用后删除”又会破坏一个 Server 同时服务多个 Viewer 的架构。

## 决策

1. Win32 Server 使用 `BCryptGenRandom` 生成 32 字节随机数，编码为 64 字符十六进制 token。
2. `REGISTER` 携带 token、有效秒数和最大使用次数；正常 UI 默认 300 秒、1 次。`CONNECT` 只携带 token，
   不能由 Client 自报策略。
3. Session Manager 在同一互斥临界区内校验有效期、创建随机 session、扣减次数，并在最后一次成功配对后
   删除 token 索引，避免并发双花。
4. token 生命周期与 Server 控制连接、已有 session 分离。Server 可在同一连接上再次发送 `REGISTER`，
   原子替换未消费 token，不中断现有 Viewer。
5. Relay 默认只接受 30-900 秒、最多 8 次；大于 1 次只用于明确的多人演示/自动化，产品 UI 默认仍为 1 次。
6. Credential Manager 只保存 Relay 地址和端口，不保存 token；可见登录启动每次生成新 token。
7. 旧 `Key` JSON 默认禁用，只允许显式回环兼容模式，且不能在公网监听地址开启。

## 结果与剩余风险

离线观察者不能从 TLS 流量获得 token，已使用 token 不能建立第二个 session，Server 可为下一位 Viewer
安全轮换新 token。token 仍不是长期设备身份：首次 SAS 后保存设备公钥、设备列表、撤销和跨实例失败限速
仍需后续实现；剪贴板由用户显式触发，分享后应主动清除。
