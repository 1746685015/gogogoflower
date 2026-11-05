# ADR-008：Go TLS 与 Win32 Schannel 控制面

## 状态

Accepted，2026-11-06。

## 背景

KCP 数据面已经端到端加密，但配对 KEY、DATA_OFFER、invitation、权限、任务消息和 TCP fallback
原先仍运行在明文 TCP 上。公网 Relay 还必须证明服务端身份，并在配置错误时 fail closed。

## 决策

1. `relay` 与 `kturn` 使用 Go `crypto/tls` 包装控制 listener，最低 TLS 版本为 1.2。
2. 两个公开命令默认必须同时提供 PEM 证书和私钥；缺失、只提供一项或加载失败时拒绝启动。
3. 明文只保留为显式的回环单元测试入口，不能绑定非回环地址；Win32 产品连接不实现明文回退。
4. Win32 使用 Schannel，并以用户填写的 Relay 主机名作为 target name/SNI。生产模式使用系统信任、
   主机名、有效期、服务器认证用途和撤销检查。
5. 自动化测试使用运行时生成的短期自签名证书。只有设置 `RDS_RELAY_CERT_SHA256` 时才进入精确叶证书
   SHA-256 固定模式；该模式仍检查有效期和服务器认证用途，不提供“忽略证书错误”。
6. TLS 握手成功前不发送任何 Relay 帧。TLS 失败不会回退明文，TCP tunnel fallback 也在 TLS 内运行。
7. 测试私钥只写入被 `.gitignore` 排除的 `out/` 目录，不进入仓库、日志或发布包。

## 结果

- 控制帧和 TCP fallback 获得传输机密性、完整性与 Relay 服务端认证。
- Relay/kturn 启动配置错误会立刻暴露，不会产生“看似运行、实际明文”的状态。
- 本机自签名测试不需要污染 Windows 根证书存储。
- TLS 不解决长期端点身份、在线猜测、一次性配对、限速/配额和独立密码审计；这些仍是公网发布门禁。

## 验证

- Go secure transport 单元测试覆盖证书加载、TLS 1.2 下限、不完整材料和回环明文边界。
- C++ 单元测试覆盖严格 SHA-256 指纹解析。
- Relay 集成覆盖正确证书、缺证书拒绝启动、错误指纹拒绝以及 TLS 后双向帧。
- kturn 集成覆盖 TLS 控制 listener 与 UDP 数据 listener 同时运行。
