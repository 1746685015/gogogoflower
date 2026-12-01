# Visual Studio 远程调试验收

被控端以标准权限运行远程协助程序，在「本机工具 → Visual Studio 远程调试」选择已安装的 `msvsmon.exe`。本机确认后校验 Microsoft 签名并在前台启动。主控端的 Visual Studio 使用 Microsoft Remote Debugger 独立连接被控端。远程桌面和文件传输继续走项目中继。

## 准备环境

1. 在受支持的 64 位开发机上准备 Visual Studio 2022 及 C++ 桌面开发工具。将 Remote Tools for Visual Studio 2022 安装在被控机上。安装包按被控 Windows 的架构选，32 位 Win7 选 x86，64 位 Win7 选 x64。微软将 Windows 7 列在此系列 Remote Tools 的支持系统中。 [Microsoft 系统要求](https://learn.microsoft.com/en-us/visualstudio/releases/2022/system-requirements#remote-tools-and-intellitrace-standalone-collector-for-visual-studio-2022-system-requirements)
2. 用 Host-only 虚拟网卡或实验局域网连通宿主机和被控机。准备一个有权附加测试进程的 Windows 账号，调试器使用 Windows 身份验证。防火墙入站规则限定在宿主机的实验网卡地址和调试器实际监听端口。 [Microsoft 安装及网络配置](https://learn.microsoft.com/en-us/visualstudio/debugger/remote-debugging?view=vs-2022)
3. 用项目的「远程文件」把官方完整安装包及匹配架构的样例 EXE 传到被控机，由被控用户确认接收和安装。在主控保留同一次构建生成的 PDB。验收截图及日志应遮盖访问验证码、配对令牌和 Windows 登录凭据。

发布包的 `windows-x64` 和 `windows-x86` 目录已含样例 EXE 和同一次构建的 PDB。需要从源码构建时，在仓库根目录运行以下命令。32 位改用 `windows-x86` 和 `windows-x86-debug`。

```powershell
cmake --preset windows-x64
cmake --build --preset windows-x64-debug --target vs_remote_debug_target
```

源码构建的生成物位于 `out/build/windows-x64/Debug`。被控端可检查调试器签名、实际架构和版本。主控端以调试器窗口显示的实际地址和端口执行 TCP 检查，例如以下命令。

```powershell
# 被控端，在已复制前置检查脚本的目录运行
./tools/check-vs-remote-debug.ps1 -RemoteDebuggerPath 'C:\Remote Tools\msvsmon.exe'

# 主控端，将示例地址和端口替换成被控机的实验网地址和监听端口
./tools/check-vs-remote-debug.ps1 -SkipDebuggerCheck -TargetHost 192.168.56.20 -Port 4026
```

## 附加和断点测试

1. 被控端运行 `vs_remote_debug_target.exe`。控制台显示 PID 后等待输入。保持窗口打开。
2. 通过「本机工具 → Visual Studio 远程调试」选择安装目录中的 `msvsmon.exe` 并确认。打开调试器的「工具 → 选项」和「工具 → 权限」，核对 Windows 身份验证、实际监听端口和允许的调试账号。
3. 在主控端 Visual Studio 中选择 **Debug → Attach to Process**。使用 **Remote (Windows Authentication)**，填写被控地址及端口，按 PID 选中 `vs_remote_debug_target.exe`，代码类型选 **Native**。如断点未绑定，在 **Debug → Windows → Modules** 检查该进程是否已加载同一次构建的 PDB。
4. 在 [样例源码](../tests/manual/vs_remote_debug_target.cpp) 的 `value += index` 行设置断点。在被控控制台按 Enter。继续到 `index == 1` 时，观察 `seed == 7`、`value == 7`。用 F10 单步确认 `value` 变成 8。继续后控制台应输出 `result=17`。可再次按 Enter 复现。
5. 分离调试器。在被控控制台输入 `q` 退出样例，关闭 Remote Debugger 并撤销临时防火墙规则。
6. 记录两端系统、架构、VS 与 Remote Tools 版本、调试账号是否匹配，以及实际断点和单步前后的变量值。

命令 `vs_remote_debug_target.exe --self-test` 校验样例计算。实际附加、断点和变量值需在两台机器或宿主机与 Win7 虚拟机之间验证。
