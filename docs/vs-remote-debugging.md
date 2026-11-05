# Visual Studio 远程调试工作流

状态：`Implemented / External verification required`。仓库提供可构建目标、前置检查和完整步骤，但当前单机环境不能冒充“两台机器已完成断点、单步、变量查看”。

## 前提

- 主控端 Visual Studio 与被控端 Microsoft Remote Tools 主版本一致。
- 仅从 Microsoft 官方安装介质部署 Remote Tools；本项目不自动下载或静默安装调试器。
- 两端使用受控实验网络，防火墙规则只限定到测试机地址和实际 `msvsmon` 端口。
- 被控端用户可见地启动 `msvsmon.exe` 并明确选择认证模式；不要使用“无身份验证”跨不可信网络。
- 调试用户拥有附加目标进程所需权限，测试结束后停止 `msvsmon` 并撤销临时防火墙规则。

前置检查（只读，不修改防火墙）：

```powershell
./tools/check-vs-remote-debug.ps1 -RemoteDebuggerPath 'C:\path\to\msvsmon.exe'
./tools/check-vs-remote-debug.ps1 -TargetHost 192.168.1.20 -Port 4026 -RemoteDebuggerPath 'C:\path\to\msvsmon.exe'
```

## 可复现验收步骤

1. 构建并在被控端启动最小目标：

```powershell
cmake --preset windows-x64
cmake --build --preset windows-x64-debug --target vs_remote_debug_target
./out/build/windows-x64/Debug/vs_remote_debug_target.exe
```

2. 被控端以前台方式启动匹配版本的 `msvsmon.exe`，记录其版本、认证方式、端口和允许连接的用户名。
3. 主控端 Visual Studio 选择 **Debug > Attach to Process**，连接到被控端限定地址，选择 `vs_remote_debug_target.exe`，代码类型为 Native。
4. 在 `AccumulateDebugValue` 内的 `value += index` 设置断点；确认命中后查看 `seed`、`index`、`value`，执行一次 Step Over，确认变量按预期变化。
5. Detach，回到被控端按 Enter 结束目标；停止 Remote Tools 并撤销测试防火墙规则。
6. 证据必须记录两端系统版本、程序架构、VS/Remote Tools 版本、网络范围、断点截图和变量变化。仅“文件已传输”或“端口可达”不算通过。

自动自检只证明目标程序可运行：

```powershell
./out/build/windows-x64/Debug/vs_remote_debug_target.exe --self-test
```

## 已知边界

远程调试复用 Microsoft 工具链，不通过本项目命令通道绕过授权。公网环境在 TLS、端点身份和最小权限完成前禁止使用。两机实测证据未提供前，追踪矩阵保持 `Implemented`，不得标记 `Verified`。
