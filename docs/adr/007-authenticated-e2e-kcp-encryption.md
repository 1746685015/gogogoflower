# ADR-007：带人工核验的端到端 KCP 加密

状态：Accepted and implemented locally（2026-11-05）

## 背景

UDP Route 的绑定 HMAC 只能证明数据报来自持有 Relay 签发凭证的端点。Relay 本身知道两端的绑定
密钥，因此该凭证不能用作端到端数据密钥。现有配对 KEY 最短只有 8 个字符，也不能直接作为
HKDF 输入，否则会把在线配对口令变成可离线猜测的数据密钥。

本 ADR 决策时还没有控制面 TLS；后续 ADR-008 已完成。即使两端分别通过 TLS 连接同一个 Relay，
恶意 Relay 仍可替换临时 ECDH 公钥，所以仅有 TLS 也不能证明两个远端端点的身份。

## 决定

1. 每个 session 在 Win32 两端生成一次临时 P-256 ECDH 密钥对和 256-bit 随机 nonce。
2. 双方先发送绑定 session、route、generation、KCP conversation、协议版本、datagram 上限和
   key epoch 的 SHA-256 commitment，再公开 nonce 和 SEC1 未压缩公钥。
3. 收到 reveal 后必须验证先前 commitment。transcript 固定按 Server、Client 顺序编码，避免两端
   角色歧义。
4. CNG 先用 SHA-256 KDF 处理 ECDH 共享秘密，再用 RFC 5869 HKDF-SHA-256 从共享秘密和完整
   transcript 派生方向分离的 AES-256-GCM 密钥、nonce 前缀和确认密钥。
5. 两端显示同一个六位 Short Authentication String。用户必须通过可信的带外渠道比较；默认按钮
   是拒绝。任一端拒绝即不释放数据密钥、不启动 KCP。
6. 用户确认后发送由握手确认密钥计算的 HMAC。只有本地确认和对端确认都完成，密钥材料才可移动
   到 `RDSKcpUdpSession`。
7. `RDU2` DATA 包的 16-bit `flags` 在本版本承载非零 key epoch；完整 44-byte 外层头作为 GCM
   AAD。96-bit nonce 为每方向 32-bit HKDF 前缀加 64-bit 网络字节序 packet sequence。
8. 每次 KCP output（包括 KCP 重传）使用严格递增的新 sequence。发送端拒绝回退或复用 sequence；
   接收端在 AEAD 验证成功后才提交 128 包滑动重放窗口。

## 协议消息

| Type | 名称 | 内容 |
| ---: | --- | --- |
| 44 | `KEY_COMMIT` | `RKC2`、版本、角色、epoch、SHA-256 commitment |
| 45 | `KEY_REVEAL` | `RKR2`、版本、角色、epoch、256-bit nonce、P-256 公钥 |
| 46 | `KEY_CONFIRMATION` | `RKA2`、版本、角色、epoch、transcript confirmation HMAC |
| 47 | `KEY_REJECT` | 空；用户拒绝或主动终止验证 |

Relay 只校验 frame 方向、session 和长度并原样转发这些消息，不解析 ECDH、SAS 或数据密钥。

## 安全边界

- commitment 使主动中间人必须在看到对端 reveal 前固定自己的候选握手，不能在看到公钥后反复
  搜索一个匹配的六位码。
- 安全性仍依赖用户真实比较两端验证码。用户在未比较时直接点击“是”，不能获得端点身份保证。
- 六位码用于首次人工带外核验；ADR-011 已增加长期设备签名，但它仍不替代 Relay 证书或经过审查的 PAKE。
- Relay 仍可看到 session、route、包长、时间和流量关系，也可丢包或阻断连接，但在用户正确核验
  后不能解密或无痕篡改 KCP payload。
- 控制面后续由 ADR-008 升级为 TLS，ADR-010/011 增加一次性 token 和长期设备签名；独立密码审计、
  跨实例限速/配额和公网验收仍未完成，因此不能仅凭本机测试结果直接宣布可公网部署。

## 兼容性

实现只使用 Windows CNG 的 P-256、SHA-256、HMAC 和 AES-GCM。相关 API 的系统最低版本覆盖
Windows Vista SP1/Server 2008，但当前只在仓库记录的 Windows 10 x64/x86 构建环境中验证；不能
据此声称 Windows 7 运行验收已经完成。

## 验证

- RFC 5869 SHA-256 官方向量。
- 独立 AES-GCM 字节向量、header AAD 篡改、payload 篡改和错误 epoch。
- nonce 复用拒绝、重复包拒绝、乱序接受和窗口外旧包拒绝。
- commitment 篡改、confirmation MAC 篡改和用户拒绝。
- 经真实本机 UDP Relay、每 9 个 DATA 包丢 1 个包的 128 KiB 双向加密 KCP 字节流。
- Go Relay 对四种握手消息的双向不透明转发测试。

# 会话内 traffic-key 更新补充

`KEY_ROTATION` 经 HELLO 双向协商后写入 DATA_OFFER 的 flags bit 0，并纳入 ECDH commitment 上下文。
UDP 6/7 为 AEAD 保护的 update/ack，payload 为两字节目标 epoch。发送端收到匹配 ACK 后更新自己的方向密钥，
接收端只准备相邻 epoch，首个新 epoch 包通过认证后提交。包序号跨 epoch 单调递增。

HKDF-SHA-256 以当前方向 key 为 IKM、nonce prefix 为 salt，info 为
`gogogoflower-kcp-traffic-update-v1 || route || generation_be64 || epoch_be16`，输出 32 字节 key 与 4 字节 prefix。
每 30 分钟、1 GiB 或 2²⁰ 包触发更新，每 250 ms 重试，15 秒失败终止该数据通道。旧接收 key 最多保留三秒，
只保留一个旧 epoch；发送旧 key 在切换后销毁。初始密钥仍来自设备签名的 ECDH 握手。

设计参考 traffic-secret 更新和数据报过渡原则，项目协议仍需独立评审。
[RFC 8446 §7.2](https://www.rfc-editor.org/rfc/rfc8446.html#section-7.2)，
[RFC 9001 §6](https://www.rfc-editor.org/rfc/rfc9001.html#section-6)。
