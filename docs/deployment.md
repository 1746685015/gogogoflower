# 部署与运行

运行 `tools/package-release.ps1` 可构建静态 CRT 的 x64/x86 客户端、Windows 中继与 Linux amd64 中继，
在 `out/releases` 生成 ZIP、源码版本、依赖许可证和 SHA-256 清单。Linux 二进制为交叉构建，需在 Linux 验证运行。

文件菜单提供后台传输和备份的取消入口。诊断请求经 Server 批准后，可选择一份日志、错误报告或已有截图作为附件，
由 Client 决定保存位置并复核。诊断附件和备份共用分块校验通道。

## 本机开发

1. 构建并测试 Relay：

```powershell
cd relay-go
go test ./...
go vet ./...
go build -o relay.exe ./cmd/relay
go run ./cmd/testcert -output-directory ../out/dev-tls
```

2. 仅监听回环地址：

```powershell
$env:RELAY_TLS_CERT = "../out/dev-tls/relay-test-cert.pem"
$env:RELAY_TLS_KEY = "../out/dev-tls/relay-test-key.pem"
$env:RDS_RELAY_CERT_SHA256 = (Get-Content ../out/dev-tls/relay-test-cert.sha256 -Raw).Trim()
./relay.exe -address 127.0.0.1:39090
```

`cmd/testcert` 只生成 24 小时本机测试材料，私钥不得提交、复制到公网主机或用于生产。生产 Relay 使用
受信任 CA 签发且 SAN 匹配用户输入域名的证书，不设置 `RDS_RELAY_CERT_SHA256`。可使用 `-tls-cert`、
`-tls-key`、`-pair-timeout` 和 `-idle-timeout` 调整配置；生产参数必须结合真实弱网测试。

Relay/kturn 缺少 TLS 材料时默认拒绝启动。`-allow-insecure-plaintext` 仅供显式回环测试且 Win32 客户端
不会降级连接，生产部署不得设置该选项。kturn 对应环境变量为 `KTURN_CONTROL_TLS_CERT` 和
`KTURN_CONTROL_TLS_KEY`。

kturn 的 `-data-address` 是 UDP 监听地址，`-data-public-address`（或 `KTURN_DATA_PUBLIC_ADDRESS`）
是发送给端点的可达 `host:port`。监听 `0.0.0.0` 或 `[::]` 时必须配置后者，例如监听
`0.0.0.0:50033`，对外填写 `relay.example.com:50033`。端口映射后填写映射的外部端口。
本机默认仍可使用 `127.0.0.1:50033`。系统会在启动时拒绝通配对外地址和无效端口。

默认未配对等待时间与 Win32 token 默认寿命均为 5 分钟；若调整 `*_PAIR_TIMEOUT` 或
`RDS_PAIRING_TOKEN_TTL_SECONDS`，未配对等待时间不应短于 token 寿命，否则连接会先于 token 到期关闭。

公网预备配置还必须按机器容量调整以下有界参数，不能直接删除上限：

- `RELAY_MAX_CONNECTIONS` / `KTURN_MAX_CONNECTIONS`：全局控制连接上限，默认 1024。
- `*_MAX_CONNECTIONS_PER_IP`：单源 IP 控制连接上限，默认 32。
- `*_MAX_NEW_CONNECTIONS_PER_MINUTE` / `*_NEW_CONNECTION_BURST`：单 IP 新连接令牌桶，
  默认 120 次/分钟、64 次突发。
- `*_MAX_SESSIONS`、`*_MAX_SESSIONS_PER_SERVER` 与 `*_MAX_SESSIONS_PER_IP`：全局/单 Server/
  单 Client IP 活跃会话（也即已签发 Route）上限，默认 4096/8/16。
- `*_AUTH_FAILURE_LIMIT`、`*_AUTH_FAILURE_WINDOW`、`*_AUTH_BACKOFF`：失败窗口和指数退避，
  默认 8 次/1 分钟/5 秒。
- `*_MIN_PAIRING_TOKEN_LIFETIME`、`*_MAX_PAIRING_TOKEN_LIFETIME`、`*_MAX_PAIRING_TOKEN_USES`：
  Relay 接受的 token 策略边界，默认 30 秒/15 分钟/8 次；Win32 正常模式仍默认申请 300 秒/1 次。
- `*_ALLOW_LEGACY_PAIRING`：默认 `false`；只允许在显式回环 listener 上为旧测试客户端开启，公网禁止。
- `KTURN_DATA_MAX_PACKETS_PER_SECOND`、`KTURN_DATA_MAX_BYTES_PER_SECOND` 及两个 burst 参数：
  单 UDP Route 令牌桶，默认 5000 包/s、10 MiB/s、1000 包和 2 MiB 突发。

单 IP 判断基于直接 TCP peer 地址；同一 NAT 后的用户共享连接和会话额度。若前置四层代理或负载均衡器，
不能盲目信任应用头中的来源地址，必须在完成可信代理设计后重新制定限流边界。当前限流状态只在单个
进程内，不是跨实例全局配额。

3. 用 Ctrl+C 停止；服务通过 Context 关闭 listener 和活动连接。

可使用 `config.example` 中的环境变量。示例不含真实 token、证书私钥或设备凭据。

## Windows 原型

```powershell
cmake --preset windows-x64
cmake --build --preset windows-x64-debug
./out/build/windows-x64/Debug/rdp_loopback_probe.exe
```

探针只用于开发验证，不应作为常驻服务。

启动真实 M3 UI 时，先启动 Relay，再启动 `remote_server.exe`。Server 自动生成一次性 token；从
**Pairing > Copy one-time token** 显式复制并通过可信渠道交给 `remote_client.exe`。Client 默认只有观看权限。
token 成功使用一次即失效；下一位 Viewer 连接前由 Server 选择 **Generate / rotate one-time token**。
只有被控端用户点击 **Grant control** 后，参与者才会升为键鼠交互权限；点击 **Pause control** 或
**Disconnect** 可立即撤回。

M5 授权任务通道的使用规则：

- Client 在命令输入框中提交命令后，Server 必须在前台确认对话框中明确批准；运行中可从 Client 取消。
- 两端可通过 **File > Send file** 发起文件传输；接收端必须明确选择保存位置，文件先写入 `.rds.part`，校验成功后才原子替换目标文件。
- 任务审计写入 `%LOCALAPPDATA%\RemoteDesktopCourseProject\task-audit.jsonl`，只记录会话、请求、状态和结果，不记录命令正文、输出或文件内容。
- `RDS_TASK_AUTO_APPROVE` 和 `RDS_TASK_RECEIVE_DIRECTORY` 只允许用于自动化测试，不得用于日常运行或生产部署。

自动化同机验收：

```powershell
./tools/test-rdp-transport-integration.ps1
./tools/test-task-channel-integration.ps1
./tools/test-ui-rdp-integration.ps1 -Iterations 3
./tools/test-ui-rdp-integration.ps1 -TestTasks
```

## 局域网阶段

在完成端点认证前，仅限受控实验网络：

- 显式绑定测试机局域网 IP，不默认绑定所有网卡。
- Windows 防火墙只开放 Relay TCP 端口。
- 保存系统版本、地址、commit 和测试时段。
- 测试结束后撤销防火墙规则并停止进程。

## 公网阶段的前置条件

当前版本禁止直接公网部署。必须先完成：

- 已完成 TLS 和 Relay 服务端身份校验；仍需真实公网证书续期、告警和双机验收。
- 已完成 Client/Server 本地设备身份固定与撤销；仍需独立密码审计、集中撤销/恢复策略和双机验收。
- 已有单进程速率/连接数/会话限制；仍需分布式配额、容量压测、告警和审计策略。
- 被控端授权 UI 和立即断开。
- 密钥与日志安全复核。

域名不替代公网主机、证书、认证或防火墙。
