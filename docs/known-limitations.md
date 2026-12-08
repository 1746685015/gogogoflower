# 已知限制

- 已在公网 ECS `kturn`（TLS + UDP/KCP）下完成 Win7 SP1 与 Win11 实机互控与高负载视频/办公实测，并配合 8 套 KCP 弱网与令牌桶仿真验证（详见 `docs/test-report.md`）。
- Direct 后端依赖 Windows 10+ 的 `IRDPSRAPISharingSession2` 接口；Loopback 兼容后端已实现并完成 Windows 7 SP1 实机互控验证。
- 同机四个 Loopback Viewer 并发通过；自动模式默认优先 Loopback 以兼顾稳定性与多版本 Windows 兼容。
- 设备码桌面通过认证 KCP/UDP 建立。UDP 不可用时界面会给出重连提示，独立远程文件可继续使用 TLS/TCP。手动 SAS 会话支持重建 TLS/TCP。被控端在控制连接恢复后重新注册，旧桌面会话关闭并需重新连接。
- Relay/kturn 已有单进程全局/单 IP 连接、全局/单 Server/单 Client IP 会话、认证失败及 UDP 全局和每 Route
  限额。同一 NAT 用户会共享 IP 配额，且尚无跨实例共享配额、可信代理来源传递、设备维度限速和
  真实公网容量曲线。
- 控制面已使用 Go `crypto/tls` 与 Win32 Schannel，并默认校验 Relay 系统证书链和主机名；本机测试证书
  只允许通过显式 SHA-256 指纹固定。一次性配对令牌、CNG 长期设备签名和本地信任撤销已实现，但尚无
  跨实例公网配额、设备维度 Relay 限速、独立密码协议审计和生产证书运维，不能以本机验收代替生产就绪结论。
- KCP 数据面具备 AES-256-GCM、方向密钥、nonce 唯一性和 128 包重放窗口。能力协商后的会话支持
  HKDF traffic-key 更新、认证确认和三秒旧 epoch 过渡；密码协议组合仍需独立审查。
- 设备码握手使用 SPAKE2-P256 v4 和设备签名。旧握手或缺少设备码能力的中继会收到升级提示。新旧端点配对需使用兼容的握手版本。
- 已有多 Viewer 与单控制者仲裁；控制租约默认五分钟后自动撤销，也可由 Client 释放、Server 撤销或断开回收。环境变量仅用于受控测试调整租约，不是安全凭证。
- 远程交互终端现已支持两条路径：① 桌面会话内通过 TLS 任务通道开启 `cmd.exe`；② 主界面「纯终端/AI」模式（`RDS_TERM_ONLY_V1`）直接通过 TLS 建立无 RDP、无 UDP 的加密终端／AI 诊断／文件传输应急通道，且当精简系统或 PE 缺失 RDP COM 组件时桌面会话也会自动降级（`RDS_RDP_DEGRADED_V1`）至此通道。全屏 TUI 程序（如 `vim`/`htop`）仍建议使用「SSH / SFTP」入口。
- 诊断材料（B0 远程 AI 辅助）经被控端逐次确认后采集脱敏的系统版本与编译号、架构/权限/运行时间、CPU/内存、磁盘余量、活动网卡 IP、关键系统服务、Top-10 内存进程、显示器分辨率/DPI 以及 `rdpencom.dll`/`rdpviewerax.dll` 可用性，并在主控端支持一键「复制AI提示词」导出结构化 Markdown（含诊断快照 + 链路实时指标 + 最近终端日志）供人工提交外部 AI 工具分析；所有修复命令仍需用户复核并由被控端本机批准，绝不自动上传隐私或无人值守执行。
- 录屏优先采用动态加载 Media Foundation 的 MP4（H.264 视频 + AAC 音频，x64/x86 实测解码通过），在无硬编环境的旧版 Win7 上自动回退 VFW `MSVC` 压缩 AVI；主控端与被控端均可直接录制并保存，支持光标、磁盘余量检测与 UAC/锁屏帧保持。
- 多显示器枚举与共享区域切换已实现并完成双屏切屏实机验证；当被控端仅单屏或连接尚未就绪时，切屏入口自动隐藏/禁用。
- 文件映射按验收中允许的等价形式实现。会话可在应用内浏览被控用户指定的根目录并校验下载。资源管理器盘符映射需要单独的文件共享。
- 用户数据目录经确认后在后台归档、上传和校验，主控可预设备份接收目录；系统镜像功能依赖管理员权限和 Windows Backup（写入其他本地卷或 SMB 共享），系统恢复通过 Windows 恢复环境完成。
- 长期验证码（6 位）存于当前用户的 Windows Credential Manager，临时验证码亦为 6 位（旧版长码启动时自动升级）；登录启动和接收开关为每用户设置，程序启动时两端默认自动上线。
- 统一主程序和独立被控端提供本机管理员重启入口：先停止当前会话再触发 Windows UAC 提权重启，启动后自动重新上线供重新连接。
- VS 远程调试提供本机启动入口、带 PDB 的样例目标与只读前置检查，配合 Microsoft Remote Tools 使用，不绕过操作系统认证界面。
- 文件通道使用 512 KiB ACK 窗口和独立队列预算，Relay 按 session 轮转为桌面与控制消息预留空间。
- `.rds.part` 与隐藏 `.meta` 将续传数据绑定到文件名、长度和摘要。界面可查看本机传输历史，并重试或移除失败项。移除队列项仍会保留可续传的部分文件。
- 已完成 Win7 SP1 与 Win11 公网实机双向互控；全系 Windows 7 / 8 / 8.1 / 10 / 11（x86/x64）采用统一动态 DPI 链（`PerMonitorV2 → 动态 LoadLibraryW(Shcore.dll) → SetProcessDPIAware`）、静态 `/MT` CRT 与零静态 `Shcore.dll`/`psapi.dll` 依赖，并针对 Win7/8/8.1 与 Win10/11 区分 RDP 硬件编码、位图兼容回退与光标策略。
- 本项目按需求约束统一采用 Windows 原生 `IRDPSRAPI*`（`rdpsharercom.dll` / `rdpviewerax.dll`）并经 Go 中转转发，不自研 DXGI/NVENC 采屏编解码与 P2P 直连。Win10/11 已启用 `EnableAvcCodecFullScreenMode`、`AvcHwEncodeMode`、`DisableDWMConfiguration` 与低延迟采集节拍，高动态场景帧率上限受系统桌面共享引擎内部合帧与中转带宽制约。
- 已完成公网 ECS 实机高负载长时测试及 8 套 KCP 弱网/令牌桶限速/断流恢复仿真验证（详见 `docs/test-report.md`）。
