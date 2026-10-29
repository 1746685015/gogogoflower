# 部署与运行

## 本机开发

1. 构建并测试 Relay：

```powershell
cd relay-go
go test ./...
go vet ./...
go build -o relay.exe ./cmd/relay
```

2. 仅监听回环地址：

```powershell
./relay.exe -address 127.0.0.1:39090
```

可使用 `-pair-timeout` 和 `-idle-timeout` 调整配对等待及连接空闲截止时间。生产参数必须结合真实弱网测试，不应通过无限放大超时掩盖失效连接。

3. 用 Ctrl+C 停止；服务通过 Context 关闭 listener 和活动连接。

可使用 `config.example` 中的环境变量。示例不含真实 KEY 或凭据。

## Windows 原型

```powershell
cmake --preset windows-x64
cmake --build --preset windows-x64-debug
./out/build/windows-x64/Debug/rdp_loopback_probe.exe
```

探针只用于开发验证，不应作为常驻服务。

启动真实 M3 UI 时，先启动 Relay，再分别启动 `remote_server.exe` 和 `remote_client.exe`。两端填写相同的非敏感测试配对 KEY；Client 默认只有观看权限。只有被控端用户点击 **Grant control** 后，参与者才会升为键鼠交互权限；点击 **Pause control** 或 **Disconnect** 可立即撤回。

自动化同机验收：

```powershell
./tools/test-rdp-transport-integration.ps1
./tools/test-ui-rdp-integration.ps1 -Iterations 3
```

## 局域网阶段

在完成端点认证前，仅限受控实验网络：

- 显式绑定测试机局域网 IP，不默认绑定所有网卡。
- Windows 防火墙只开放 Relay TCP 端口。
- 保存系统版本、地址、commit 和测试时段。
- 测试结束后撤销防火墙规则并停止进程。

## 公网阶段的前置条件

当前版本禁止直接公网部署。必须先完成：

- TLS 和服务端身份校验。
- Client/Server 身份认证、凭据轮换和撤销。
- 速率/连接数限制与审计。
- 被控端授权 UI 和立即断开。
- 密钥与日志安全复核。

域名不替代公网主机、证书、认证或防火墙。
