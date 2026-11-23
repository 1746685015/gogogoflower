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
- `KTURN_DATA_GLOBAL_MAX_PACKETS_PER_SECOND`、`KTURN_DATA_GLOBAL_MAX_BYTES_PER_SECOND` 及对应的
  `KTURN_DATA_GLOBAL_PACKET_BURST`、`KTURN_DATA_GLOBAL_BYTE_BURST` 限制整个实例的 UDP 转发。
  默认 20,000 包/s、16 MiB/s、4000 包和 4 MiB 突发，可按 ECS 带宽调整。

单 IP 判断基于直接 TCP peer 地址；同一 NAT 后的用户共享连接和会话额度。若前置四层代理或负载均衡器，
不能盲目信任应用头中的来源地址，必须在完成可信代理设计后重新制定限流边界。当前限流状态只在单个
进程内，不是跨实例全局配额。

3. 用 Ctrl+C 停止；服务通过 Context 关闭 listener 和活动连接。

kturn 可用 `-health-address 127.0.0.1:50034` 开启本地 `/livez`、`/readyz` 和 `/stats`。默认关闭，
只允许绑定回环 IP。`/readyz` 同时检查 TCP 与 UDP 服务，`/stats` 只返回汇总计数。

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
Server 可在 **Session > Retry registration after Relay loss** 启用本次运行的有限重注册。异常断开会结束旧会话，
每次通过 TLS 重试注册时生成新令牌，Viewer 需重新配对并授权。主动断开会取消重试。

需要管理员权限时，由被控端用户选择 **Tools > Restart Server as administrator**。系统提示 UAC 前会
停止旧会话和任务；取消后旧窗口保持断开，批准后新进程须使用新令牌重新配对并授权。
窗口标题显示实际进程权限，普通 Client 与已提升的 Server 不提供再次提升入口。完整 UAC 流程仍需人工验收。

M5 授权任务通道的使用规则：

- Client 在命令输入框中提交命令后，Server 必须在前台确认对话框中明确批准。运行期间两端均可停止任务，
  Server 使用 **Tools > Stop active command / terminal**。
- 两端可通过 **File > Send file** 发起文件传输。接收端选择保存位置后，已有文件需要另行确认覆盖；文件先写入 `.rds.part`，校验成功后才提交。
- 任务审计写入 `%LOCALAPPDATA%\RemoteDesktopCourseProject\task-audit.jsonl`，只记录会话、请求、状态和结果，不记录命令正文、输出或文件内容。
- 命令与文件操作需在正式程序逐次确认。文件自动批准和测试保存目录只编译进集成探针。

自动化同机验收：

```powershell
./tools/test-rdp-transport-integration.ps1
./tools/test-task-channel-integration.ps1
./tools/test-ui-rdp-integration.ps1 -Iterations 3
./tools/test-ui-rdp-integration.ps1 -TestTasks
powershell.exe -NoProfile -File ./tools/test-ui-rdp-integration.ps1 -Iterations 1 -TestM6 -TestRelayRecovery
```

## 公网双机联调

建议使用一台带公网 IPv4 的 Linux amd64 ECS 运行 `kturn`，两台 Windows 10/11 运行被控端与主控端。
Windows 7 只用于单独验收 Loopback 兼容性。两端均主动连接中继，无需在 Windows 端开放入站 RDP 端口。

1. 用 DNS A 记录将域名解析到 ECS 公网 IPv4。仅部署 IPv4 时，避免同名 AAAA 指向未开通的入口。
   准备该域名的受信任证书全链与私钥。安全组和系统防火墙入站放行
   `50031/TCP`、`50033/UDP`。来源可先限制为两台测试机的公网出口 IP。
   若另用端口转发，两种协议都须映射到由同一个 `kturn` 实例监听的端口，TLS 走四层透传。
   [阿里云公网接入](https://help.aliyun.com/zh/ecs/user-guide/best-practices-for-configuring-public-bandwidth/) ·
   [安全组规则](https://help.aliyun.com/zh/ecs/user-guide/security-group-rules)
2. 上传发布包中的 `linux-amd64/kturn`，以普通用户运行。把示例域名和证书路径换成实际值。

   ```sh
   chmod +x kturn
   ./kturn -control-address 0.0.0.0:50031 \
     -data-address 0.0.0.0:50033 -data-public-address relay.example.com:50033 \
     -tls-cert /path/fullchain.pem -tls-key /path/privkey.pem
   ```

3. 两台自有测试机用同一版本的 `remote_server.exe` 和 `remote_client.exe`，填写中继域名与 TCP 端口 `50031`。
   使用系统证书校验，保留默认自动协商后端。两端可先各执行 `$env:RDS_TRANSPORT_MODE = 'kcp'`，再从同一
   PowerShell 启动应用。配对时人工比对首次验证码，确认 Viewer 进入只读 KCP Streaming，再验证被控端批准和撤销键鼠控制。
   另用 `tcp` 重连验证 TCP，再用 `auto` 验证默认配置。`Test-NetConnection 域名 -Port 50031` 只检查 TCP，
   UDP/KCP 以强制 KCP 的实际连接结果为准。
4. 记录发布 commit、两端系统及网络、实际传输类型、画面、授权键鼠与主动断开结果。此项需实际公网中继
   和两台 Windows，宜使用不同的接入网络。局域网联调可使用同样流程，把中继地址和证书改为局域网测试配置。

公网双机仍待实测。生产证书运维、容量压测和安全审查见 [已知限制](known-limitations.md)。

## Linux 常驻与回滚

1. 在解压目录运行 `sha256sum -c SHA256SUMS`。创建专用系统用户和组 `kturn`，以 `0755` 安装
   `linux-amd64/kturn` 到 `/opt/kturn/releases/<commit>/kturn`。把 `<commit>` 换成 `build-info.json` 中的源码版本。
2. 将 `linux-amd64/kturn.env.example` 保存为 `/etc/kturn/kturn.env`，填入实际域名和 CA 证书路径。证书和私钥须可由
   `kturn` 读取，私钥可设为 `root:kturn`、`0640`。从发布目录复制 `kturn.service` 到 `/etc/systemd/system/`，
   用 `sudo ln -sfnT "/opt/kturn/releases/$version" /opt/kturn/current` 切到已校验的版本，`version` 为对应源码版本。
   运行 `sudo systemctl daemon-reload` 和 `sudo systemctl enable --now kturn`。
3. 用 `curl --fail http://127.0.0.1:50034/readyz` 检查 TCP/UDP。升级时保留上一版目录及其配置，切换 `current` 后重启服务。
   升级失败时把 `current` 切回上一版，恢复对应配置并执行 `sudo systemctl restart kturn`，再检查 `/readyz` 和双机配对。
