# 测试计划

## 自动化层级

### Protocol unit

- 消息头和 payload 往返。
- Magic、版本、未知类型和超长 payload 拒绝。
- 截断 payload 拒绝。
- 大 payload 写入限制。
- HELLO 请求编码以及任意字段顺序的 HELLO_OK 解析。
- application version、必要能力、nonce 回显、最大帧、未知/重复字段和尾随 JSON 拒绝。

### Session unit

- 注册、配对、随机 session ID 和双向 peer 查找。
- 重复 token/旧 KEY 拒绝。
- 不存在 Server 的配对失败。
- 任一端移除后双方关系清理。

### Relay integration

- HELLO 必须是首帧，角色必须与 REGISTER/CONNECT 一致。
- Relay 可降低最大帧；普通 Relay 与 kturn 分别要求 TCP fallback 与 KCP data capability。
- REGISTER / CONNECT / PAIR_OK。
- Client → Server 与 Server → Client 数据帧。
- session ID 不匹配时不转发。
- 两个并发 session 之间不串线。
- 最大允许 payload 完整转发。
- PING/PONG、配对超时和空闲超时。
- TCP 半关闭通知对端。
- 连续 20 轮注册、配对、关闭与清理。
- 重复注册和不存在 Server 的明确错误。
- Context 取消后 listener、连接和 goroutine 回收。

### Windows feasibility

- x64/x86 Debug/Release 构建。
- Viewer COM 对象创建。
- SharingSession 创建、`Open()`、invitation 非空。
- invitation 不输出的同机 Viewer `Connect()` 调用。

### M3 RDP integration

- RDP transport buffer 的待定读取、缓冲读取、异步完成和关闭契约。
- Server-only invitation 转发和 Client 伪造拒绝。
- 两个独立进程经 Go Relay 交换真实 RDP 握手和会话字节。
- Client 主窗口存在 `AtlAxWin` Viewer 子窗口。
- Server 能看到已认证参与者，显式授权为 `INTERACTIVE`，再暂停为 `VIEW`。
- 完整 UI 会话连续三轮创建、断开并再次建立。

### M4 multi-client integration

- 同一注册 Server 接受两个 Client，并为其产生不同 session ID。
- Client/Server 按 session 定向转发，错误 session 不得串线。
- 两个独立 Viewer ActiveX 同时完成 RDP 认证。
- A 获得控制时 B 的冲突请求收到明确拒绝。
- A 主动释放后 B 可经 Server 审批获得控制。
- 当前控制者退出只清理自己的 route/transport，另一 Viewer 保持连接并可重新申请控制。
- Server 可撤销 B，两个 Client 最终均恢复只读。
- 测试配置将控制租约缩短到 2 秒，超时后 Server 自动降权并通知控制者。
- 上述完整 UI 生命周期连续三轮通过。

### M5 task channel

- 命令 payload 正常、超长、畸形 UTF-8 与无效超时。
- Client 提交后 Server 明确批准/拒绝；输出和退出码关联同一 request ID。
- 命令完成、1 秒超时和主动取消；取消终止 Job Object 子进程树。
- 空文件、小文件、200 KiB、1.5 MiB 和双向 Relay 传输。
- 错误偏移、完全重复块、损坏内容、取消与 `.rds.part` resume。
- 接收方选择路径、覆盖提示、SHA-256 一致后提交。
- 任务审计不含命令、输出或文件内容；文件/命令失败不关闭 Relay/RDP session。

### kturn/KCP authenticated encryption

- RFC 5869 HKDF-SHA-256 官方向量和输出长度上限。
- AES-256-GCM 独立字节向量；完整外层头 AAD、ciphertext、tag 和 key epoch 篡改拒绝。
- 每方向 nonce 单调性、重复 sequence 拒绝、重放窗口内乱序接受和窗口外旧包拒绝。
- P-256 commitment/reveal transcript、双方相同 SAS、confirmation HMAC 和方向密钥对应关系。
- 持久化 CNG ECDSA P-256 设备公钥稳定性、签名成功/篡改拒绝、重算 commitment 后替换设备公钥仍拒绝、
  64 位十六进制指纹。
- 首次设备信任写入、查找、按最后连接排序、显示时间和撤销后拒绝命中。
- commitment/confirmation 篡改和任一端人工拒绝时，不启动 KCP、不释放数据密钥。
- Go Relay 对四种密钥交换消息只做方向/会话/长度检查并原样转发。
- 本机真实 UDP Relay 上执行 128 KiB 双向 KCP 字节流，并周期性丢弃 DATA 包验证恢复。

### TLS control plane

- Relay/kturn 缺少证书、只提供证书或只提供私钥时必须拒绝启动。
- `-allow-insecure-plaintext` 只允许显式回环地址，非回环地址必须拒绝。
- Win32 Schannel 使用正确的短期测试证书指纹完成注册、配对和双向帧。
- 错误 SHA-256 指纹必须在发送 REGISTER/CONNECT 前失败，不能回退明文。
- kturn 的 TLS 控制 listener 与 UDP 数据 listener 必须能同时启动和完成配对。
- 后续故障注入补充错误主机名、过期证书、未知 CA、截断握手和极端 TLS record 分片。

### Admission and resource limits

- 全局与单 IP 控制连接上限拒绝超额连接，释放后容量恢复。
- REGISTER/CONNECT 失败达到窗口阈值后触发指数退避，成功认证清理对应操作桶。
- 认证失败跟踪表有硬上限和空闲清理，随机来源不能造成无界内存增长。
- 全局、单 Server 与单 Client IP session 上限返回结构化 `CAPACITY_LIMIT`，断开后名额恢复；
  session 配额同时约束其 UDP Route 签发。
- 每 UDP Route 的包/字节令牌桶相互隔离，超额包只计数并丢弃，不影响其他 Route。
- x64/x86、Debug/Release 使用同一测试集合，避免仅在开发架构通过。

### One-time pairing tokens

- CNG 生成 128 枚 256-bit token，验证长度、字符集和本次运行内无重复。
- 注册 token 的有效期和最大次数必须在 Relay 配置边界内，未知字段、错误长度和 CONNECT 自报策略拒绝。
- 默认 token 成功配对一次后立即失效；同一 Server 控制连接轮换 token 后可接受下一 Viewer。
- token 过期和重用返回统一不可用；轮换不关闭已有 session。
- 旧 `Key` 默认拒绝，仅在显式回环兼容配置中接受；公网 listener 配置旧模式必须启动失败。

Protocol decoder 已加入 fuzz 入口与种子语料；普通 `go test` 会执行种子，长时间 fuzz 作为后续专项测试。

## 下一批测试

- 连续 1,000 次注册/配对/断开和资源曲线。
- 慢头、慢 payload 与写阻塞。
- 持续 fuzz protocol decoder。
- Relay 进程终止与重启。
- 三个以上 Client 的规模/压力测试、局域网双机与公网中转。
- 100 MiB/1 GiB 文件、断网后跨连接 resume、磁盘配额/磁盘满故障注入。
- 人工核对画面持续刷新和真实鼠标/键盘输入。
- 两端人工比对 SAS 后的真实 RDP 画面、拒绝路径和恶意 Relay/错误码注入。
- 生产 CA 的证书主机名/续期验收、TLS 截断/过期/未知 CA 故障注入与密钥轮换。
- W0-W5 弱网档位、资源增长和干净环境复现。

每次正式测试记录日期、commit、系统、架构、命令、退出码和未通过项，不只保存成功截图。

## 第三节功能的实机验收路线

用 Win7 SP1 x86 和 x64 虚拟机与 Windows 10/11 宿主机，检查 [Win7 兼容配置](compatibility.md)。两端使用同一受信任的 `kturn`。先在实验网验证，再换公网中继和不同出口复测。每组记录界面状态、结果与复现条件。

| 功能 | 实机操作与通过条件 |
| --- | --- |
| 原生界面、画面、键鼠 | 两种 Win7 架构分别当主控和被控。标准用户打开主界面并上线，窗口和全屏都能看清完整桌面。打开 QQ 或记事本，验证点击、中文输入、拖动和滚动。撤销控制后键鼠停止，观画仍可用。 |
| 固定 KEY、常驻、多人 | 启用长期验证码和登录启动。注销再登录，识别码与长期验证码保持有效。两个主控同时连接验证独立断开和单控制者交接。点击「停止接收连接」并再登录，确认仍处于停止状态。 |
| 权限切换 | 标准用户先连接。本机工具选择管理员重启，分别取消和同意 UAC，检查旧会话释放、新权限指示与重连后的行为。使用不同 Windows 账户提权时，根据新窗口显示的凭据重新连接。 |
| 侧信道 | 两端运行同一版，经远程文件把测试 BAT 传入被控端。在主控命令栏输入 `call "C:\测试\hello.bat"`，再点「工具 → 执行命令栏中的 RDP 批处理」。分别在等待时取消、在本机拒绝、在本机批准。前两次脚本无输出，批准后核对输出和退出码。审批框出现时远端键鼠暂停。撤销控制后旧请求失效。 |
| 工具下发与 VS | 用独立远程文件模式传官方 Remote Tools 安装包与样例 EXE。被控确认安装，从本机工具启动微软签名的调试器。按 [VS 验收步骤](vs-remote-debugging.md) 取得断点、单步和变量变化证据。 |
| 远程终端和 AI | 打开交互终端，在高延迟或画面刷新变慢时运行 `ver`，观察输出与取消。申请诊断，先拒绝再同意并选择无敏感信息的附件。主控用自己的 AI 分析并在被控确认后执行一条无害建议。 |
| 文件传输和映射等价功能 | 选择授权根目录。快速切换目录后核对最后选中的内容，分别通过按钮和目标栏拖放上下传小文件与多级含空目录的文件夹。传大文件时断线，连接后续传并比较 SHA-256。核对未授权目录不可浏览，同名文件未经本机批准不覆盖。 |
| 双屏和录屏 | 用两个不同缩放比例的显示器，分别共享主屏、副屏、全部显示器，并检查鼠标和白板笔迹的坐标。缩小控制窗口或切换全屏后复查工具栏。录一段包含测试账户界面的会话，结束后回放 AVI 验证画面完整。 |
| 目录备份 | 主控在本机工具配置接收目录，被控从连接详情的「文件 → 创建并上传备份」选择无敏感数据的目录。确认后观察扫描、归档与传输，核对文件数量与 SHA-256。用网络共享目录再做一轮，验证无权限时有错误，已有文件须单独确认才可替换。 |
| 系统镜像与恢复 | 给可还原快照的测试虚拟机增加一个空白备份卷，或准备可写 SMB 目录。以管理员身份运行，打开「本机工具 → 系统镜像备份」并在本机确认。等待 Windows Backup 完成，核对应用提示和 `WindowsImageBackup`。网络目标重复两次，确认两个镜像目录均存在。从快照克隆的测试虚拟机进入 Windows 恢复环境，选取镜像，恢复后核对系统可启动及测试文件。 |
| 差环境 | 标准权限和受限测试镜像下检查启动、TLS、桌面和文件模式。记录组件缺失、绑定失败或策略拒绝的可见信息。受限镜像仍需具备相应 Windows 组件才能使用这些功能。 |
| 弱网和换网 | 记录往返延迟、丢包、限速与当前传输协议。对照正常网络，在 5 Mbps 高延迟和 1 Mbps 带丢包档验收建连、键鼠、文件与明确失败提示。最小化 QQ 或滚动 Word 各五次，记录首帧与最慢更新。切宽带到热点，记录同设备重新上线、重连首帧和文件续传。 |
