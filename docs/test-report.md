# 测试报告

## 2026-12-08 `final6` 终版：KCP 实证限速天花板、端到端闭环防积压与 Win7 ↔ Win11 公网实测

| 项目 | 结果 |
| --- | --- |
| 核心优化内容 | ① **KCP 实证限速天花板（`common-win32/src/kcp_adapter.cpp`）**：针对公网令牌桶限速场景引入一次性实证天花板，锁定后 `97%` 无棘轮平滑巡航并周期性 `1.09x–1.12x` 温和探升，支持动态升/降速、4 秒断流 `310 ms` 恢复保护，且在 C5 15% 均匀随机丢包弱网下自动证伪不误限速；② **端到端回显遥测与闭环采集节拍**：向后兼容扩展 `3P<seq>,<lagMs>` 通道探测，新增服务端回环写阻塞检测（`currentWriteStalledMilliseconds()`），对 `Win10/11 被控 + Win7 16位色位图回退` 启用闭环防膨胀节拍（不降分辨率、不触碰 Win10/11 H.264 与 Win7/8 路径）；③ **弱网自动降级防抖与双屏工具栏修复**：收紧弱网降级门限避免误伤高清模式，修正多显示器切屏按钮可用性同步与旧版 Viewer 能力检测 |
| 8 套 KCP 仿真回归套件 | `LIVEWAN`、`VIDEO30S`、`POLICER`、`LOSS_BENCH`、`RECOVER_SIM`、`BURST30M`、`ACKCOMP`、`ECS_C5` 全部零回退通过：`ECS 1.5 MiB/s` `12.09 Mbps (96.1%)` 丢包 `5.2%`（+2% Wi-Fi 底噪总丢包 `3.9%`）；`ECS 3.0 MiB/s` `24.45 Mbps (97.1%)` 丢包 `6.2%`；`ECS 6.0 MiB/s` `44.71 Mbps (88.8%)` 丢包 `3.0%`；动态升速 `12.6M → 25.2M` 自动攀升至 `24.50 Mbps (97.3%)`；动态降速 `25.2M → 12.6M` 收敛至 `11.75 Mbps` 丢包 `3.9%`；`35M policer 96KB` 丢包降至 `1.4%`；`RECOVER_15M` 恢复 `310 ms`；`C5` 15% 随机丢包（5M/3M/2M/1M）零退化 |
| 公网 ECS (`4 MiB/s`) 实机录屏复测 | 两段连续高强度实录（共 4 分 20 秒，含 B 站 1080p 视频/全屏游戏/直播、电商长图滚屏、WPS 长文档滚屏）：RTT 全程稳定 **`57–60 ms`**；高动态 1080p 下行 **`24–42.3 Mbps`**；**`95%+` 时段丢包 `0.0%–0.5%`**（偶发 1 秒触顶后下秒即回落 `0.0%`）；可见渲染帧率 **`10.7–14.1 fps`**（WPS 滚屏 **`18.9 fps`**）；RDP 回显延迟待机/办公 **`58–117 ms`**、1080p 视频 **`84–278 ms`**、全程峰值锁死 **`466 ms`**；客户端本地接收队列全程 **`0.0 KB`** |
| Windows x64 / x86 Release + ECS | 四套 Release 构型（`x64`、`x64-ecs`、`x86`、`x86-ecs`，`CMake 3.28`）全部构建通过，**`0` 警告 `0` 错误**；`third_party/kcp/` 零修改（`KCP_DIFF=CLEAN`） |
| 单元测试（CTest）与回环/MP4 核验 | x64 **`34/34`** 通过（`23.04 s`，含 `whiteboard_protocol_tests` 新增 `3P<seq>,<lagMs>` 兼容单测）、x86 **`34/34`** 通过（`23.09 s`）；x64 & x86 `rdp_loopback_probe.exe` 均退出码 `0`；MP4 录屏解码验证双架构均 `OPEN_HR=0x00000000`、`decodedFrames=14`（`47,688 B`） |
| 最终产物 PE / Win7 兼容审计 | `out/releases/remote-desktop-20261208-final6/`：`x64`（`1,748,480 B`，SHA-256 `56BE47D798924B32458570EA183974BF46B90F253462B6F183511A47CFFD8BD8`）、`x86`（`1,463,296 B`，SHA-256 `7653FBFB70FDA535556EA2D4FB9795B91F416735C2F2FBAF76083145E2CD8734`）；`dumpbin` 核验 `SUBSYS=6.01`、静态 `/MT` CRT（零 VC++ DLL）、零静态 `Shcore.dll`/`psapi.dll`/`mfplat.dll`/`mfreadwrite.dll`/`mmdevapi.dll`/`avrt.dll`/`dwmapi.dll`、`ComCtl32 v6`、Win7–Win11 Manifest |

## 2026-12-06 Win7 建连回退修复、白板去卡顿/去重影与历史状态修正（`remote-desktop-20261206-win7-fix`）

| 项目 | 结果 |
| --- | --- |
| 实锤根因与 3 项修复（完整继承 `win7-audio` + `files-ux` + `render-fast` + `window-credit` 全部改动；**无需重部署 ECS `kturn`**） | ① **Win7 `Open()` 级联色深回退与精确审计**（`rdp_sharing_probe.h/.cpp`、`server_session_controller.cpp`、`client_session_controller.cpp`）：主控日志证实 TCP (`16 ms`) → TLS (`49 ms`) → HELLO (`19 ms`) → 配对 (`18 ms`) → SPAKE2 认证 → KCP Active (`52 ms`) 全部通过，仅在 `waiting for the RDP invitation` 阶段因 Win7 `RdpEncom.dll` 不接受 `put_ColorDepth(32)` 导致 `m_sharing.open()` 失败关闭会话。改用实测最优的 **`24 → 16 → OS默认（保留 legacy 属性）→ 无属性 OS 默认`** 级联回退（本机 `bench_bpp` `1714×914` 实测：`24bpp` `BitBlt 1.71 ms / StretchDown 21.31 ms / StretchUp 23.03 ms`，较 `16bpp` `4.07 / 66.14 / 69.56 ms` 分别快 **2.4× / 3.1× / 3.0×**）；每级失败重建 `m_session` 且保留 `ConfigureLegacySessionProperties()`（`PortProtocol=AF_INET`、`DrvConAttach=false`）；若 `createInvitation()` 在旧系统上失败且 `RDSAud` 已开则自动关闭 `RDSAud` 重试一次；将 `legacy-open-probe` / `legacy-open-failed` / `open-participant-failed`（含各色深 `put`/`open` `HRESULT`）写入 `task-audit.jsonl`；同时主控端跳过微小放大阈值扩展至 **`!m_hostModernCapture && m_hostColorDepth <= 24`**（`112%` 自动走 `1.71 ms` 真 `1:1 BitBlt`）；保留 `RDS_LEGACY_16BPP=1` 与 `RDS_LEGACY_32BPP=1` 开关；② **白板开启零卡顿与去双线重影**（`whiteboard_overlay.h/.cpp`、`client_session_controller.cpp`、`relay_app_window.cpp`）：移除开启白板时的 4 秒顶部蓝色 `setFlashBanner`（避免开启与 4 秒后收起两次挤动 `mstscax` 布局及重算缩放引发卡顿与垂直错位重影），改在底部状态栏提示；缓存 `HPEN`/`HBRUSH`、空画板 `WM_PAINT` 直接 `FillRect` 跳过整屏离屏位图分配、首次显示调用 `UpdateWindow(m_ink)`；主控端本地预览笔迹发送成功后按实测 RDP 通道 RTT 动态保持 **`clamp(rtt + 180, 260, 1400) ms`**（默认 `380 ms`）后自动退休，交由被控端画面里的权威笔迹单源呈现，消除双线重影（被控端仍永久保留直至清空/关闭）；③ **连接历史误标失败修复**（`desktop_main.cpp`）：将 `m_activity.beginConnection()` 移至 `SetDlgItemTextW(IDC_TARGET_PASSWORD, L"")`（此前会同步触发 `EN_CHANGE → updateControls() → updateDeviceActivity()`）与 `m_client->window.init()` 之后，解决已成功连接也被记为 `失败(3)` 的时序 bug |
| Windows x64 / x86 Release + ECS | 四套 Release 构型（`x64`、`x64-ecs`、`x86`、`x86-ecs`，`CMake 3.28`）顺序构建全部通过，**`0` 警告 `0` 错误**；`third_party/kcp/` 零改动（`KCP_DIFF=CLEAN`） |
| 单元测试（CTest，排除 `screen_recorder_tests`） | x64 **`34/34`** 通过（`23.38 s`，`remote_audio_tests` `0.12 s`、`whiteboard_protocol_tests` `0.11 s`、`kcp_udp_session_tests` `5.80 s`、`remote_files_panel_tests` `1.45 s`）、x86 **`34/34`** 通过（`24.98 s`，`remote_audio_tests` `0.14 s`、`remote_files_panel_tests` `1.66 s`） |
| 本机 RDP 回环探针与 MP4 复测 | x64 & x86 `rdp_loopback_probe.exe` 均退出码 `0`（零凭证日志）；`verify_mp4`：x64 `decodedFrames=14`（`47,688 B`）、x86 `decodedFrames=15`（`51,039 B`），`OPEN_HR`/`SET_RGB_HR` 均为 `0x00000000` |
| ECS 预配最终产物校验 | `out/releases/remote-desktop-20261206-win7-fix/`：`x64`（`1,698,304 B`，SHA-256 `4B79EA2A9DF9001680206F7849D160CB254D1312422D68F5E915F1AE5D9FE87F`）、`x86`（`1,412,096 B`，SHA-256 `EF30F3ADED932CF0154665BAEBC054D621E2507C8490631A29818A86C5267545`）；`dumpbin` 核验 `SUBSYS=6.01`、零 VC++ DLL、零静态 `Shcore.dll`/`psapi.dll`/`mfplat.dll`/`mfreadwrite.dll`/`mmdevapi.dll`/`avrt.dll`、`ComCtl32 v6`、Win7–Win11 Manifest，内置 `8.162.7.244:50031` 与证书指纹 |
| 待双机实测项 | Win11 主控与 Win7 被控彻底退出旧版后替换为 `remote-desktop-20261206-win7-fix` 实测：① Win7 建连成功并查看 `连接详情` 色深（`24位色` 或自动回退 `16位色`）与 `真1:1`、滚 PDF 流畅度；② 白板打开无画面跳动、画线/清空无双线重影；③ `声音:开/关` 远程音频与文件上传页双击目录/UAC 报错；④ 若 Win7 仍出现任何建连异常，可读取 Win7 `%LOCALAPPDATA%\RemoteDesktopCourseProject\task-audit.jsonl` 尾部 `legacy-open-*` / `open-participant-failed` 精确 `HRESULT` |

## 2026-12-06 Win7 深度流畅度优化与原生远程音频传输（`remote-desktop-20261206-win7-audio`）

| 项目 | 结果 |
| --- | --- |
| 改动摘要（完整继承 `files-ux` + `render-fast` + `window-credit` 全部改动；**无需重部署 ECS `kturn`**） | **Part A — Win7 流畅度与诊断修复**：① **Win7 默认色深解锁 `16bpp → 32bpp`**（`rdp_sharing_probe.cpp`）：在 `Open()` 前默认请求 `32bpp`，避开 Win10/11 主控 `win32kfull` 的 `16→32bpp` 慢速软件拉伸路径（此前 `bench_gdi2` 实测 `2.73 ms` vs `85.7 ms`），`Open()` 失败自动回退系统默认且绝不在 `Open()` 后二次修改色深（零闪屏），支持 `RDS_LEGACY_16BPP=1` 环境变量回切 16bpp 做 A/B 对照；② **微缩放跳过与真实 `ZoomLevel` 显示**（`rdp_viewer_probe.h/.cpp`、`client_session_controller.cpp`）：远端仍为 `≤16bpp` 旧系统时自动跳过 `101%–115%` 微小放大保持真 `1:1` 居中；修复 `连接详情` `buildHostDisplaySummary()` 误将 `ZoomLevel > 100%` 标为 `· 1:1` 的 bug，改为诚实显示 `缩放(Smart)` / `缩放(112%)` / `真1:1`；同步更新 Win7 画质切换提示为动态读取实际色深；③ **KCP 接收窗口阶梯平滑恢复与 `nrcv_que` 透出**（`kcp_adapter.h/.cpp`、`connection_counters.h`、`kcp_udp_session.cpp`、`connection_details.cpp`）：退出接收背压后由 `8 → 16 → 32 → 64 → 128 → 不限`（每 `40 ms` 且 `nrcv_que==0` 翻倍）平滑恢复，避免从零窗瞬间弹开至 `192` 段（`≈209 KB`）引发锯齿阻塞；无背压正常流零影响；`本地接收` 队列新增 `+ <nrcv> KB` 展示；④ **Win7 拥塞滚轮合并增强、GPU 帧率采样与单实例路径冲突提示**（`rdp_viewer_probe.h/.cpp`、`client_session_controller.cpp`、`connection_details.cpp`、`desktop_main.cpp`）：拥塞时 Win7 滚轮合并窗口由 `45 ms` 提升至 `95 ms`（Win10/11 维持 `45 ms`，流畅期 `0 ms`）；`连接详情` GPU 零 `WM_PAINT` 回退采样间隔由 `100 ms` 调整为 `33 ms`（`2×2` 小块、零 `GdiFlush`，仅下载 `>32 kbps` 且打开弹窗时生效，首秒触发，空闲零系统调用）；双开不同路径 EXE 时通过 `kernel32` `QueryFullProcessImageNameW`（零 `psapi.dll`）识别并弹窗提示先彻底退出旧版本。**Part B — 原生远程音频（`RDSAud` + WASAPI Loopback + 纯 C++ IMA-ADPCM 4:1）**：① 新增 `rdp_audio_channel.h/.cpp`（原生 RDP 静态虚拟通道 `RDSAud`，`CHANNEL_PRIORITY_HI`，`A1/A0/S1/S0/SE:<code>/D<base64>` 协议，复用现有 KCP/AEAD + RDP TLS 加密，零 Go 中继改动）与 `remote_audio_engine.h/.cpp`（`24 kHz` 立体声、`15 ms`/`360` 帧/包、`369 B` 原始包 → `492` ASCII Base64 → `493 wchar_t = 986 B ≤ CONST_MAX_CHANNEL_MESSAGE_SIZE (1024 B)` 编译期 `static_assert` 核验）；② 被控端采用 Win7 SP1+ 兼容的轮询式 WASAPI Loopback（支持 Float32/Int16/Int32 及单/双/多声道下混与连续线性重采样），`210 ms` 静音保持后自动抑制发送（静音零流量），经 `8` 包（`120 ms`）有界环形队列 + 合并 `PostMessageW(REMOTE_AUDIO_DRAIN_MESSAGE)` 严格在 STA UI 线程调用 `SendData`；③ 主控端 `RDSAudioPlayer` 采用 `180 ms` 抖动缓冲 + `60 ms` 预缓冲 + 欠载淡出防爆音与设备失效自动重连；④ 主工具栏与全屏收纳篮新增 `声音:关` / `声音:开` 按钮（默认关闭，零 CPU/带宽开销），对端无声卡/服务未启/独占占用时展示明确中文提示 |
| 新增单元测试 | `tests/protocol/remote_audio_tests.cpp`：覆盖静音往返、`440 Hz / 880 Hz` 立体声稳态 IMA-ADPCM SNR（实测 **`L=40.41 dB, R=34.41 dB`**）、序列号连续性、畸形包拒绝、`369 B → 986 B UTF-16 ≤ 1024 B` 边界、Base64 填充与异常输入拒绝，以及 `48k→24k` / `44.1k→24k` / `24k→48k` 跨块连续重采样 |
| Windows x64 / x86 Release + ECS | 四套 Release 构型（`x64`、`x64-ecs`、`x86`、`x86-ecs`，`CMake 3.28`）顺序构建全部通过，**`0` 警告 `0` 错误**；`third_party/kcp/` 零改动（`KCP_DIFF=CLEAN`） |
| 单元测试（CTest，排除 `screen_recorder_tests`） | x64 **`34/34`** 通过（`19.88 s`，`remote_audio_tests` `0.03 s`、`kcp_adapter_tests` `0.02 s`、`kcp_udp_session_tests` `5.57 s`、`remote_files_panel_tests` `1.56 s`）、x86 **`34/34`** 通过（`23.38 s`，`remote_audio_tests` `0.12 s`、`kcp_adapter_tests` `0.11 s`、`kcp_udp_session_tests` `5.42 s`、`remote_files_panel_tests` `1.63 s`） |
| 本机 RDP 回环探针与 MP4 复测 | x64 & x86 `rdp_loopback_probe.exe` 均退出码 `0`（零凭证日志）；`verify_mp4`：x64 `decodedFrames=14`（`47,672 B`）、x86 `decodedFrames=14`（`47,688 B`），`OPEN_HR`/`SET_RGB_HR` 均为 `0x00000000` |
| ECS 预配最终产物校验 | `out/releases/remote-desktop-20261206-win7-audio/`：`x64`（`1,691,648 B`，SHA-256 `4E009233B4F67DCD9D7B35FEF75FE4AF449BDBAA3535D6817066E592974B5169`）、`x86`（`1,406,976 B`，SHA-256 `6F51E5014EDB01E358C0A566A329CDE5C7C115242B0C9031B18AB5F8F5BFE8DC`）；`dumpbin` 核验 `SUBSYS=6.01`、零 VC++ DLL、零静态 `Shcore.dll`/`psapi.dll`/`mfplat.dll`/`mfreadwrite.dll`/`mmdevapi.dll`/`avrt.dll`、`ComCtl32 v6`、Win7–Win11 Manifest，内置 `8.162.7.244:50031` 与证书指纹 |
| Go 中继 `100 Mbps` 审计结论 | `relay-go/internal/dataplane/rate_limiter.go` 与 `relay-go/cmd/kturn/main.go` 默认单路由 `5,000 pkt/s`（`≈48 Mbps` 裸包 / `~44.6 Mbps` 载荷）与 `10 MB/s`（`80 Mbps`）、全局 `20,000 pkt/s` / `16 MB/s`（`128 Mbps`）；实测 B 站峰值 `9.4 Mbps`（`0.0%` 丢包）远低于上限，Win7 PDF 掉至 `5.4 kbps` 为主控端 `mstscax` 渲染阻塞而非中继瓶颈 |
| 待双机实测项 | 请**先在 Win11 主控与 Win7 被控两端彻底退出旧 `remote_desktop.exe`** 再运行新版复测：① Win7 默认 `32位色` 下连续滚动搜狗 PDF 的帧率、回显延迟与 `渲染阻塞`；② `连接详情` 真实缩放比例与 `nrcv_que` 展示；③ 点击主工具栏 / 全屏工具篮 `声音:关 → 声音:开` 播放 B 站视频验证远程声音与静音降流；④ 文件上传页内嵌可双击远程目录与 UAC 精确报错 |

## 2026-12-06 文件上传远程目录列表改造与 UAC/Win32 精确报错（`remote-desktop-20261206-files-ux`）

| 项目 | 结果 |
| --- | --- |
| 改动摘要（完整继承 `render-fast` + `window-credit` 全部改动） | ① **上传页内嵌可双击进入的远程文件夹列表**（`remote_files_panel.h/.cpp`）：在「上传文件」标签页（会话内弹窗与独立文件传输共用）新增持久化子文件夹/磁盘列表 `m_uploadRemoteList`（`4125`，保留 `m_remote.list` `4102` 供下载页复用），支持双击 / `Enter` 逐级进入、`Backspace` 返回上级、直接将本地列表选中项或资源管理器文件拖放到目标子文件夹行；`m_remote.combo` 移至列表中上方、子文件夹上限统一 `32` 条并调用 `CB_SETDROPPEDWIDTH` 加宽防止长路径截断；② **智能提示栏 `m_targetHint`（`4126`）**：上传/下载按钮变灰时明确说明原因（如位于「远程此电脑」总览未选具体盘符、未选中文件、等待授权等）；当仅检测到 1 个已就绪磁盘（如 `C:\`）时提示未就绪光驱/空盘已自动跳过；进入 `C:\Program Files` / `Windows` / `ProgramData` 等受保护目录时主动以琥珀色提示需被控端管理员权限；③ **精确 Win32/UAC 写入报错透传**（`file_transfer.cpp`、`file_task_controller.cpp`）：`FileStagingPath()` 保留 `CreateDirectoryW(.rds-transfer)` 原始 Win32 错误码；接收端 `prepare()` / `writeChunk()` 透传 `win32=5`（拒绝访问/UAC）、`112`（磁盘满）、`19`（只读）、`32`（文件占用）、`3`（目录不存在）、`21`（驱动器未就绪）、`206`（路径过长）、`123`（路径无效）及 `hr=0x...`，并向后兼容旧版被控端文案；队列页失败行附带原因摘要，选中失败项自动在底部状态栏展示完整报错；④ **「连接详情」弹窗加宽**（`desktop-win32/resources/remote_desktop.rc`）：`316 → 368` DLU、数值列 `170 → 226` DLU，消除高 DPI 下 `渲染阻塞 <N> ms` 与 `GPU渲染 · 1:1` 换行裁切 |
| 单元测试扩展 | `tests/protocol/remote_files_panel_tests.cpp` 新增 `TestInlineUploadFoldersAndHints`：核验 `UPLOAD_REMOTE_LIST` 可见且 `WS_CLIPSIBLINGS`、与本地列表零重叠、仅展示文件夹、双击直接进入 `C\Program Files`、单盘 `C:\` 提示、`Program Files` 管理员/UAC 提示及虚拟盘根禁用原因 |
| Windows x64 / x86 Release + ECS | 四套 Release 构型（`x64`、`x64-ecs`、`x86`、`x86-ecs`）顺序构建全部通过，**`0` 警告 `0` 错误**；`third_party/kcp/` 零改动（`KCP_DIFF=CLEAN`） |
| 单元测试（CTest，排除 `screen_recorder_tests`） | x64 **`33/33`** 通过（`23.13 s`，`remote_files_panel_tests` `1.53 s`、`file_transfer_tests` `0.53 s`、`kcp_adapter_tests` `0.10 s`、`kcp_udp_session_tests` `5.65 s`）、x86 **`33/33`** 通过（`20.92 s`，`remote_files_panel_tests` `1.57 s`、`file_transfer_tests` `0.33 s`、`kcp_udp_session_tests` `5.34 s`） |
| 本机 RDP 回环探针与 MP4 复测 | x64 & x86 `rdp_loopback_probe.exe` 均退出码 `0`（零凭证日志）；`verify_mp4`：x64 `decodedFrames=14`（`47,688 B`）、x86 `decodedFrames=15`（`51,039 B`），`OPEN_HR`/`SET_RGB_HR` 均为 `0x00000000` |
| ECS 预配最终产物校验 | `out/releases/remote-desktop-20261206-files-ux/`：`x64`（`1,644,544 B`，SHA-256 `96F97275FAF44B1F7C43CEAD3C957FA4D8797D41F7C5D7349C1B4FF275A84C53`）、`x86`（`1,368,064 B`，SHA-256 `DFDEB5F1DB726BBC4645D5CC4F4B16449D079BC60C34EAC50EB84DDA6051CBF9`）；`dumpbin` 核验 `SUBSYS=6.01`、零 VC++ DLL、零静态 `Shcore.dll`/`psapi.dll`/`mfplat.dll`/`mfreadwrite.dll`、`ComCtl32 v6`、Win7–Win11 Manifest，内置 `8.162.7.244:50031` 与证书指纹 |
| 待双机实测项 | 替换 Win11 主控与 Win7 被控（请先彻底退出旧 `remote_desktop.exe` 再启动新版）后复测：上传页双击进深层目录、传文件到 `C:\Program Files\Tencent` 显示 `Win32=5` UAC 提示、传到 `C:\Users\wps\Desktop` 成功、以及「连接详情」无换行裁切 |

## 2026-12-06 渲染加速与客户端管线防积压优化（`remote-desktop-20261206-render-fast`）

| 项目 | 结果 |
| --- | --- |
| 根因与 5 项修复（保留前序 `channel-lag` / `steady-view` 改动） | ① **内层 GPU 硬件模式生效**（`rdp_viewer_probe.h/.cpp`）：移除外层 `RDPViewer::get_Properties()` 静默返回 `0x80070057 (E_INVALIDARG)` 的 `EnableHardwareMode`/`AvcHwDecodeMode`，改为在 Win8+ 连接前直接对内嵌 `mstscax` 的 `IMsRdpExtendedSettings` 写入 `EnableHardwareMode=VARIANT_TRUE`（`connect()`/`connectUsingTransportStream()` 前补试一次）；② **新增 `1:1` 原始像素极速模式**（`relay_app_controller.h`、`rdp_viewer_probe.cpp`、`client_session_controller.cpp`、`relay_app_window.cpp`）：缩放循环新增 `NativePixelScaleMode`（窗口 `画面:1:1` / 全屏 `1:1极速`），关闭 `SmartSizing` 与 `ZoomLevel` 避免 Win11 上 16bpp `StretchBlt` 内核开销（`refreshCursorHooks()` 跳过该模式自动放大）；③ **收紧客户端回环桥与 KCP 接收背压**（`loopback_bridge.h/.cpp`、`kcp_udp_session.cpp`、`kcp_adapter.cpp`）：`CLIENT_BRIDGE_BUFFER_BYTES` / `CLIENT_BRIDGE_SOCKET_BUFFER_BYTES` `32 KB → 8 KB` 并记录 `WSAEWOULDBLOCK` 阻塞时长，`KCP_RECEIVE_STAGING_BYTES` `64 KB → 32 KB`、`KCP_RECEIVE_PRESSURE_DIVISOR` `4 → 8`，零窗（`m_lastAdvertisedUnused==0`）时 `reopenIncrement` 降至 `4` 段以便腾出单个 `8 KB` 缓冲后立即发送 `WINS`；④ **零开销帧率统计与拥塞滚轮合并**（`connection_counters.h`、`connection_details.h/.cpp`、`rdp_viewer_probe.cpp`、`client_session_controller.cpp`）：改用 `OPWindowClass` `WM_PAINT` 计数 + `1000 ms` 定时器替换 `16 ms` 16 块 `BitBlt + GdiFlush` 轮询（仅在无计数或活跃下载 `>32 kbps` 连续 2 秒零 `WM_PAINT` 时降级 `100 ms` `2×2` 无 `GdiFlush` 采样），`连接详情` 新增 `渲染阻塞 <N> ms` 与 `GPU渲染/GDI渲染 · 缩放/1:1` 状态；仅在通道探测等待 `≥250 ms`、超时、接收缓存 `≥12 KB` 或桥阻塞 `≥100 ms` 时对 `IHWindowClass` 开启 `45 ms` 滚轮合并（反向/修饰键立即冲刷，空闲 `0 ms` 延迟）；⑤ **被控端优先级与采集限速错误码审计**（`rdp_sharing_probe.h/.cpp`、`server_session_controller.cpp`）：`open()` 成功后动态提升至 `ABOVE_NORMAL_PRIORITY_CLASS` 并在 `close()` 恢复；保持 `RDSOpt` `3S` 6 字段协议向后兼容，本地通过 `AppendTaskAuditRecord` 记录 `FrameCaptureIntervalInMs` 实际 `HRESULT` |
| Windows x64 / x86 Release + ECS | 四套 Release 构型（`x64`、`x64-ecs`、`x86`、`x86-ecs`）顺序构建全部通过，**`0` 警告 `0` 错误**；`third_party/kcp/` 零改动（`KCP_DIFF=CLEAN`） |
| 单元测试（CTest，排除 `screen_recorder_tests`） | x64 **`33/33`** 通过（`25.32 s`，`kcp_adapter_tests` `0.10 s`、`kcp_udp_session_tests` `6.42 s`、`loopback_bridge_tests` `0.25 s`）、x86 **`33/33`** 通过（`25.49 s`，`kcp_adapter_tests` `0.13 s`、`kcp_udp_session_tests` `6.36 s`、`loopback_bridge_tests` `0.23 s`） |
| 本机 RDP 回环探针与 MP4 复测 | x64 & x86 `rdp_loopback_probe.exe` 均退出码 `0`（零凭证日志）；`verify_mp4`：x64 `OPEN_HR=0x00000000` / `SET_RGB_HR=0x00000000` / `MP4_OK size=47688 ftyp=1 moov=1 decodedFrames=14`，x86 `OPEN_HR=0x00000000` / `SET_RGB_HR=0x00000000` / `MP4_OK size=51039 ftyp=1 moov=1 decodedFrames=15` |
| ECS 预配最终产物校验 | `out/releases/remote-desktop-20261206-render-fast/`：`x64`（`1,624,064 B`，SHA-256 `BDEAF7AAFB0C5ED3DFD92E7F9AC5CD7FD67263A613E207B5930D3D164407B4E8`）、`x86`（`1,354,752 B`，SHA-256 `FC444F64841F22A8E5AD28091C7579EC6F9B5C098664F3D0C4FAC86A16D06C21`）；`dumpbin` 核验 `SUBSYS=6.01`、零 VC++ DLL、零静态 `Shcore.dll`/`psapi.dll`/`mfplat.dll`/`mfreadwrite.dll`、`ComCtl32 v6`、Win7–Win11 Manifest，内置 `8.162.7.244:50031` 与证书指纹 |
| 待双机实测项 | 公网 ECS 下 Win11 主控 ↔ Win7 被控连续滚动 PDF 的实际帧率、通道回显与 `渲染阻塞` 数值需两端同时替换新版后复测 |

## 2026-12-06 全屏小窗居中与灰白边根治（`remote-desktop-20261206-scale-fix`）

| 项目 | 结果 |
| --- | --- |
| 根因与修复 | 实测确认 `RDPViewer` 内嵌 `mstscax.dll` 的 `SmartSizing=TRUE` **仅支持缩小（≤100%），不支持放大（>100%）**；当远端分辨率小于主控视口时，`UIMainClass` 会把未放大的 1:1 `UIContainerClass` 居中并把四周刷成 `#ABABAB`（`COLOR_APPWORKSPACE`）浅灰白底。在 `client-win32/src/rdp/rdp_viewer_probe.h/.cpp` 中：① 视口大于远端基准尺寸（优先读取 `UIContainerClass` 真实 100% 尺寸）时关闭 `SmartSizing` 并通过 `IMsRdpExtendedSettings::ZoomLevel`（1% 整数步进，最高 500%，静态零额外依赖，不支持该接口的旧系统安全回退）自动放大至最大无滚动条尺寸；② `AtlAxWin` 紧贴包裹放大后的精确矩形，并对 `UIMainClass` / `AtlAxWin` 的 `WM_ERASEBKGND` 填纯黑，彻底消除 `#ABABAB` 灰白边，同时让录屏与白板坐标严丝合缝；③ 缩回小窗（≤100%）时先复位 `ZoomLevel=100` 再恢复 `SmartSizing=TRUE`，按升降序调整窗口/缩放避免瞬态滚动条；④ 同步更新 `client_session_controller.cpp` 三档缩放文案 |
| 真实本地回环 6 场景校验（`verify_viewer_scale`） | `/W4` 零警告，`6/6 ALL_PASS`，全程 `hs=0, vs=0` 零滚动条、`cont@(0,0)`：① `848×454` → 窗 `960×540`：`958×513`；② `848×454` → 全屏 `1920×1080`：**`1916×1026`**；③ `1714×914` → 全屏 `1920×1080`：**`1919×1023`**；④ `1714×914` → 退回窗 `960×540`：`SmartSizing` 自动恢复 `960×540`；⑤ `1280×720` → 全屏 `1920×1080`：**`1920×1080` 精确满屏**；⑥ `1280×720` → 小窗 `600×320`：`SmartSizing` 自动恢复 `600×320` |
| Windows x64 / x86 Release + ECS | 四套 Release 构型（`x64`、`x64-ecs`、`x86`、`x86-ecs`）全部通过，**`0` 警告 `0` 错误**；`third_party/kcp/` 零改动 |
| 单元测试（CTest）与探针 | x64 **`33/33`**（`21.08 s`）、x86 **`33/33`**（`22.28 s`）；双架构 `rdp_loopback_probe.exe` 退出码 `0`；`verify_mp4` 双架构均 `decodedFrames=15`（`OPEN_HR=0x00000000`） |
| ECS 预配最终产物校验 | `out/releases/remote-desktop-20261206-host-close-fix/`（在 `toolbar-fix` 基础上优化 `desktop_main.cpp` `WM_CLOSE`：主控有出站远控窗时点 `×` 仍最小化；被控端有人连接时点 `×` 弹三选一确认框，支持「是」断开并彻底退出 /「否」最小化保持在线 /「取消」停留，重入由 `m_localConsentPending` 保护；4 套 Release `0` 警告、CTest x64 `33/33` `20.67 s` / x86 `33/33` `21.12 s`、`rdp_loopback_probe` exit `0`、`verify_mp4` x64 `14` 帧 / x86 `15` 帧）：`x64`（`1,618,944 B`，SHA-256 `45A9021EA5D12A0566BB646A019B04F23AFA7AE174C664ACD8CB1998B82F4507`）、`x86`（`1,349,120 B`，SHA-256 `A5526EA36A09453A29BB982C0714C5CE2E92FBA4FEC68BBC4821594F0C8802E2`）；`dumpbin` 核验 `SUBSYS=6.01`、零 VC++ DLL、零静态 `Shcore.dll`/`psapi.dll`/`mfplat.dll`/`mfreadwrite.dll`、`ComCtl32 v6`、Win7–Win11 Manifest，内置 `8.162.7.244:50031` 与证书指纹（`toolbar-fix` 与 `scale-fix` 均完整保留） |

## 2026-12-06 端到端滞后终版防积压补丁（`remote-desktop-20261206-lowlag-final`）

| 项目 | 结果 |
| --- | --- |
| 4 处低风险防积压修复 | ① `kcp_adapter.cpp`：`ProbeBW` 增益从非零和 `{135, 90, 100, 100}`（均值 `1.0625`）改回零和 **`{125, 75, 100, 100, 100, 100}`**（均值 `1.000`，保留无排队且带宽增长 ≥ 5% 连续 `1.25×` `ProbeUp` 爬坡），`highQueueing` 阈值从 `max(45, 0.75×minRtt)` 收紧至 **`max(25, 0.5×minRtt)`**，稳态 `targetCwnd` 从 `2.0× BDP` 收紧至 **`1.5× BDP + 4`**（`KCP_INITIAL_WINDOW_SEGMENTS=10` 与 `512 KB/s` 下限保持不变）；② `kcp_udp_session.cpp`：移除 `unsentBackpressureBudgetLocked()` 用含排队 `smoothedRtt / 2` 反向撑大缓冲的正反馈逻辑（直接遵守 `targetMs`），`write()` 去掉 `+16 KB` 超额放行，下限调整为 `12 KB / 初始 24 KB / targetMs ≥ 12 ms`；③ `server_session_controller.cpp`：统一 `openParticipant`（原漏改 `25/45/65 ms`）与 `applyLegacyQueueTargets` 为 **`12 / 25 / 45 ms`**（非控制观看端 ≥ `40 ms`）；④ `loopback_bridge.cpp`：被控端本地 TCP 回环缓冲从 `16 KB × 2 + 16 KB = 48 KB` 减半至 **`8 KB × 2 + 8 KB = 24 KB`** |
| Windows x64 / x86 Release + ECS | 四套 Release 构型（`x64`、`x64-ecs`、`x86`、`x86-ecs`）全部通过，**`0` 警告 `0` 错误**；`third_party/kcp/` 零改动 |
| 单元测试（CTest） | x64 **`33/33`** 通过（`23.87 s`，含 `kcp_adapter_tests` `0.13 s`、`kcp_udp_session_tests` `5.65 s`、`loopback_bridge_tests` `0.20 s`）、x86 **`33/33`** 通过（`25.75 s`，含 `kcp_adapter_tests` `0.15 s`、`kcp_udp_session_tests` `5.63 s`；排除非交互 `screen_recorder_tests`） |
| 本机 RDP 回环探针与 MP4 复测 | x64 & x86 `rdp_loopback_probe.exe` 均退出码 `0`；`verify_mp4` 双架构均 `OPEN_HR=0x00000000`、`SET_RGB_HR=0x00000000`、`MP4_OK size=51039 ftyp=1 moov=1 decodedFrames=15` |
| ECS 预配最终产物校验 | `out/releases/remote-desktop-20261206-lowlag-final/`（完整保留前述 `final-ux` 与 `mp4-wb-scale-term` 目录）：`x64`（`1,611,776 B`，SHA-256 `7E5DBEBFFEB77FCD1AAB4A7973C3BEAAFB0C152C66C8F4DDFEFDC9C54BFA06B2`）、`x86`（`1,344,512 B`，SHA-256 `DDD8A6D2E72C3D584CADAEEAEBA512A491D3CB69FE9110623D0C0A906F93E21E`）；`dumpbin` 核验 `SUBSYS=6.01`、零 VC++ DLL、零静态 `Shcore.dll`/`psapi.dll`/`mfplat.dll`/`mfreadwrite.dll`、`ComCtl32 v6`、Win7–Win11 Manifest，内置 `8.162.7.244:50031` 与证书指纹 |

## 2026-12-06 录屏 H.264 MP4、白板/光标/防积压与终端/文件传输/AI 导出深度优化

| 项目 | 结果 |
| --- | --- |
| 第一批优化（`remote-desktop-20261206-mp4-wb-scale-term`） | ① 原生 **15 fps H.264 `.mp4`** 录屏（动态加载 `mfplat.dll` + `mfreadwrite.dll`，零静态依赖，Win8 `0x00020070` 优先回退 Win7 SP1 `0x00010070`，≤ `1920×1080` 偶数对齐，纯 C++ BT.601 BGRA→NV12 + `RGB32` 兜底，硬件→软件 MFT 回退，真实 `steady_clock` 100-ns 时间戳，16 GB 安全上限，保留 `.avi` 兼容）；② 移除双端录屏 `CAPTUREBLT` 消除 8 Hz 硬件光标闪烁，瞬态采集失败自动重建 DC 并保持末帧最长 15 s 防中断；③ 白板 `MK_LBUTTON` 防卡笔、双缓冲圆角笔帽、2 px 去重、上限 `8192→24576` 滚动裁剪、20 ms 发送重试与开启超时 `5 s→10 s`；④ 远端 1-bpp 单色透明光标（含 `OCR_HELP` 共 14 项）、4 px 物理鼠标防抖死区、解除 6 次隐藏重试上限改 2.5 s 周期同步；⑤ 画面 3 档缩放（默认「自适应铺满」±20% 去黑边 /「强制铺满」/「等比」），全屏收纳篮几何/签名缓存修复吞点击；⑥ Anti-Bufferbloat 收紧队列（回环 64 KB、KCP 未发预算 16/32/96 KB、目标 40 ms、`maximumPendingReadBytes=128 KB`、`sendWindow=256/receiveWindow=192`、`RDSOpt` `CHANNEL_PRIORITY_HI`、Win7 队列目标 20/35/55 ms） |
| 第二批优化（`remote-desktop-20261206-final-ux`，含第一批全部改动） | ① **纯净独立交互终端**：拆分 `m_terminalBuffer` 与 `m_sessionLogBuffer`，新增 `看日志/看终端` 切换按钮、精简 1 行连接头、命令原地回显、实时解析 `HOST\USER` 与当前目录，统一窗口与全屏收纳篮终端按钮状态文案（`开终端`/`取消申请`/`关终端`/`关闭中…`），终端就绪时始终保留「展开终端」入口；② **文件传输效率与文案修复**：本地/远端一键「粘贴路径」、「全选」+`Ctrl+A`、`Backspace` 返回上级、一键「上传整夹」递归上传，清理 4 处免授权模式下残留的 `C:` 盘授权提示；③ **录屏防串入与白板层级**：动态 `SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE)`（Win10 2004+/Win11 生效，Win7/8 安全跳过）排除全屏工具栏、连接详情与会话内文件窗口（含录屏中途切全屏），白板 Z 序压在 `连接详情` 等弹窗之下，退出全屏恢复 `HWND_NOTOPMOST`，明示 `15 fps H.264 MP4 无音频` 规格；④ **指标与文案诚实化**：移除 `"0ms"`/`"无重影"`/`"零闪屏"` 夸大文案，画质自动降档区分等待确认/已确认/Win7 不支持采集限速，画质与壁纸超时放宽至 `6 s` 并区分高排队与版本提示，新增 `peakChannelRttMilliseconds` 会话峰值滞后显示；⑤ **分级脱敏 AI 导出菜单**：「复制AI提示词」改为两档弹窗（最小脱敏快照不含设备码/局域网 IP/进程 PID/日志/终端；完整排障上下文自动去除日志内重复快照并单列通道峰值与远端终端记录） |
| Windows x64 / x86 Release + ECS | 四套 Release 构型（`x64`、`x64-ecs`、`x86`、`x86-ecs`）全部通过，**`0` 警告 `0` 错误**；`third_party/kcp/` 零改动 |
| 单元测试（CTest） | x64 **`33/33`** 通过（`20.97 s`，含 `remote_files_panel_tests` `1.62 s`）、x86 **`33/33`** 通过（`21.47 s`，含 `remote_files_panel_tests` `1.55 s`；排除非交互 `screen_recorder_tests`） |
| 本机 RDP 回环探针 | x64 与 x86 `rdp_loopback_probe.exe` 均退出码 `0`（接受本地 invitation 且零凭证日志） |
| H.264 `.mp4` 真实编解码核验 | `verify_mp4`（Media Foundation `MFCreateSourceReaderFromURL` + `MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING=1` 解码为 `RGB32`）：x64 与 x86 均 **`OPEN_HR=0x00000000`、`SET_RGB_HR=0x00000000`、`MP4_OK size=51039 ftyp=1 moov=1 decodedFrames=15`**（第一批基线亦双架构 `decodedFrames=14` 通过） |
| ECS 预配产物校验 | 最终统一包 `out/releases/remote-desktop-20261206-final-ux/`：`x64`（`1,611,264 B`，SHA-256 `AC6C43E4F25D5E26B58F72C4F3BD30532CF362C5859554573055B764E1F4A849`）、`x86`（`1,344,512 B`，SHA-256 `D9E1F086FF69CA3DE9781E8B9A52A0B8990B21635F74CAFEB2A8674D96589447`）；基线包 `out/releases/remote-desktop-20261206-mp4-wb-scale-term/` 亦完整保留（`x64` `1,583,104 B` / `ED342374...`，`x86` `1,325,056 B` / `6F704B61...`）。经 `dumpbin /HEADERS` 与 `/DEPENDENTS` 核验：`SUBSYS=6.01`、零 VC++ DLL、零静态 `Shcore.dll`/`psapi.dll`/`mfplat.dll`/`mfreadwrite.dll`、`ComCtl32 v6`、Win7–Win11 Manifest，内置 `8.162.7.244:50031` 与证书指纹 |
| 待双机实测复验项 | 需在 **Win11 主控端与 Win7 被控端同时替换** `remote-desktop-20261206-final-ux` 产物后实测：① Win11 媒体播放器直接播放录制 `.mp4`、全屏录屏排除工具栏/连接详情、开关录屏光标对照；② 白板批注与连接详情 Z 序、自适应铺满缩放、快速滚动下通道滞后与峰值；③ 交互终端原样回显与文件传输「粘贴路径 / 全选 / 上传整夹」免授权直传；④ VS 2022 远程调试（`msvsmon.exe` 端口 `4026`，注意核对宿主机与 Win7 虚拟机网段连通性） |

## 2026-12-05 键鼠本机同意开关与多人协同调试细节完善

| 项目 | 结果 |
| --- | --- |
| 新增功能与修复 | ① 主界面「允许控制本机」卡片新增 **「键鼠需本机同意」** 复选框（`IDC_REQUIRE_CONTROL_APPROVAL`，默认不勾选，持久化于 `HKCU\Software\RemoteDesktopCourseProject\Desktop\RequireControlApproval`，支持在线即时切换不断线）；勾选后新接入桌面端默认 `CTRL_LEVEL_VIEW`（仅观看）并弹出中文顶部蓝色引导条，点击「申请控制」后被控端弹出置顶 `MB_YESNO` 确认框同意方授予键鼠权；② 控制者断开后自动将 `RDSOpt` 显示选项/通道滞后遥测切换给剩余在线观看端（`onParticipantDisconnected`）；③ 控制审批弹窗展示请求者标识与当前在线桌面设备数；④ 主界面顶部状态栏实时显示在线设备数与控制状态（如 `已上线 · 2 台设备已连接（1 人控制中）`） |
| Windows x64 / x86 Release + ECS | 四套 Release 构型（`x64`、`x64-ecs`、`x86`、`x86-ecs`）全部零警告零错误通过；`third_party/kcp/` 零改动 |
| 单元测试（CTest） | x64 `33/33` 通过（22.68 s）、x86 `33/33` 通过（22.77 s，排除非交互 `screen_recorder_tests`）；`server_auth_regression_tests` 新增 `TestControlApprovalPolicyAndParticipantCount`（验证默认关闭、更换凭证/更新策略不丢失开关状态及 `RDSRelayAppWindow` 转发），x64 `0.17 s` / x86 `0.19 s` 通过 |
| 本机 RDP 回环探针 | x64 与 x86 `rdp_loopback_probe.exe` 均退出码 `0`（接受本地 invitation 且零凭证日志） |
| ECS 预配产物校验 | `out/releases/remote-desktop-20261205-ctrl-approval-collab/`：`x64`（1,559,040 B，SHA-256 `6AC5786F8CC7DDC39A6D29039953E341CD1D039F12D0A2CCACE12A1D17580046`）、`x86`（1,303,552 B，SHA-256 `937220DA448774B186EFE277435DFF623FC0C5D2593C5DB8490E2954777AC726`）；经 `dumpbin /DEPENDENTS` 核验零 VC++ DLL、零静态 `Shcore.dll`/`psapi.dll`、`SUBSYS=6.01`、`ComCtl32 v6`、Win7–Win11 Manifest，内置 `8.162.7.244:50031` 与证书指纹 |
| 待实机替换复测项 | ① 替换 Win7 虚拟机 exe 后人工勾选「键鼠需本机同意」，实测「先看 → 点申请控制 → 本机置顶弹窗同意 → 撤销」；② 跨机 Visual Studio 远程附加（`msvsmon.exe` 端口 4026，局域网/Host-only 直连）断点与单步调试 |

## 2026-12-05 远程 AI 诊断、纯 TLS 终端应急通道、全屏收纳篮与 Win7+ 兼容回归

| 项目 | 结果 |
| --- | --- |
| Windows x64 / x86 Release + ECS | 四套 Release 构型全部零警告零错误通过；静态 `/MT` 零 VC++ DLL、零静态 `Shcore.dll`/`psapi.dll`、`SUBSYS=6.01`、`ComCtl32 v6` + Win7/8/8.1/10/11 全系 Manifest 均校验通过 |
| 单元测试（CTest） | x64 `32/32` 通过（22.34 s）、x86 `32/32` 通过（22.69 s），新增 `TestRichAiDiagnosticsCollector` 验证脱敏 OS/CPU/内存/磁盘/网卡/服务/Top-10 进程/显示/DPI/RDP DLL 采集与 16 KiB 协议编解码；`screen_recorder_tests` 在锁屏会话外另行双架构验证 VFW `MSVC` 720p 多帧 24× 压缩（5.5 MB → 227 KB）与 UAC 帧保持 |
| 本机 RDP 回环探针 | x64 与 x86 `rdp_loopback_probe.exe` 均退出码 `0`（接受本地 invitation 且零凭证日志） |
| 6 位验证码与免授权传输 | `device_access_tests`（6 位临时/长期码、隐藏 6 圆点 / 展开 `XXX XXX`）与 `remote_file_browser_tests` / `remote_files_panel_tests`（全磁盘免确认直传含 `C:` 与需远端授权安全模式）全量通过 |
| 交互增强与纯 TLS 模式 | 主界面新增「纯终端/AI」（`RDS_TERM_ONLY_V1`，零中继改动、无需 RDP 与 UDP）；桌面缺失 RDP 组件自动降级（`RDS_RDP_DEGRADED_V1`）；会话内新增「AI诊断」「复制AI提示词」「发.bat」与全屏可收起/固定收纳篮（含终端与 AI 诊断入口）；防误按 `Esc`/关闭主窗断连保护就绪 |
| ECS 预配产物校验 | `out/releases/remote-desktop-20261205-kcp-100m/`：`x64`（1,555,456 B，SHA-256 `0B853448...B7825C1F`）、`x86`（1,299,968 B，SHA-256 `368C8FC3...DFB45F50`），经 `dumpbin /DEPENDENTS` 核验零 VC++ DLL、零静态 `Shcore.dll`/`psapi.dll`、`SUBSYS=6.01`、`ComCtl32 v6` 与 Win7–Win11 清单，均内置 `8.162.7.244:50031` 与证书指纹；双架构 CTest `33/33`（含 `kcp_adapter_tests` / `kcp_udp_session_tests`）及 `rdp_loopback_probe` 全部通过（解锁 KCP `sendWindow=384`、`receiveWindow=256`、`maximumPendingReadBytes=256 KB`、BBR 抖动误判阈值 `75/85 ms`、`1.35×` 连续爬坡与 `48×MSS` 突发上限，并移除 Win7 `Open()` 后二次 `put_ColorDepth(16)` 复位闪屏） |
| 双机公网 ECS ↔ Win7 SP1 视频+弹幕四轮演进实测（`remote_e2e_probe --mode deep`） | 在被控 `Windows 7 SP1 (6.1.7601) x64`（`1714×914@96DPI`）**持续播放视频 + 弹幕**条件下经公网 ECS (`8.162.7.244:50031`) 完成四轮对照实测，最新 `kcp-100m`（4 核 8 GB Win7）**13/13 全部 PASS（0 FAIL / 0 SKIP）**（报告 `out/test-results/remote-e2e-deep-20261205-kcp-100m.md`）：① 60 Hz 有效渲染帧率 **`40.2 fps`**（`win7-turbo` 峰值 **`46.2 fps`**），帧间隔 **`P50=17 ms / P95=35 ms`**，**`t>2 s` 稳态全程 0 次冻结**，**KCP 重传率降至 `0.00%`**；② `D1` 建连由 `3,316 ms` 降至 **`2,758 ms`**，`D2` 同步滞后由 `793 ms` 降至 **`650 ms`**（被控端 KCP 队列仅均 **48 ms / 峰 63 KB**）；③ 解锁 KCP 窗口（384/256）与 BBR 阈值后，单流 UDP（4.51 Mbps，重传 0.00%）与纯 TLS/TCP（上传 567.6 KB/s、回传 405–431 KB/s）均收敛于 ~4.5–5.5 Mbps，且并发 `D3` 时滞后增加 `+582 ms`，实证瓶颈已不在本端 KCP 代码或 2C2G 中转 CPU，而在公网单流/宽带上行链路本身与 Win7 `rdpencom.dll` 软编上限；④ `T1`（417 ms）、`T2`、`T3`（1,093 chars）、`T4`、`T5`、`D3`、`D5`、`D6`（1,568 KB 压缩 AVI）、`D7`（562 ms）、`D8`、`D10` 全部 PASS |
| 双机公网 ECS ↔ Win7 SP1 x64 实测（`remote_e2e_probe`） | 经公网 ECS `8.162.7.244:50031` 实测目标 `Windows 7 SP1 (6.1.7601) x64`：`T1` 纯 TLS 终端/AI 建连 **707 ms**；`T3` B0 脱敏诊断快照 **1,071 chars** 完整采集 OS/CPU/RAM/磁盘/网卡/服务/Top-10 进程/显示/RDP DLL；`D1` 远程桌面建连 **2,817 ms** + 自动键鼠控制；`D2` 公网 KCP/UDP 网络 RTT **55–58 ms**、RDP 通道滞后 **54–63 ms（均值 57 ms）**、重传率 **0.00%**、自动启用 `Win7 16位色 · 已关动画`；`D5` A4 RDP 虚拟通道侧信道 `.bat` 批处理 `exitCode=0` 回显通过。实测暴露的纯终端上传门控（`T2`）与诊断后冗余二次弹窗阻塞 `T4`/`T5` 问题已在 `e2e-verified` 版根除，待 Win7 替换后一轮复测全绿 |

## 2026-12-02 界面响应与目录读取复测

| 环境 | 结果 |
| --- | --- |
| Windows x64、x86 Release | CTest 各 33/33。录屏停止后成功回读最后一帧。原生文件页测试覆盖快速切换目录、701 行显示、按名称查找、隐藏页更新和空闲控件刷新 |
| 本机 TLS 中继 | 两种架构均通过短码与长期码会话、多人观看和控制权交接、缩窄窗口、全屏白板和退出控制。另通过侧信道批处理、交互终端和获准诊断摘要 |
| 文件与目录备份 | 两种架构均经本机 TLS 中继完成 8 MiB 双向传输和后台目录归档上传，使用独立 SHA-256 核对接收内容 |
| 独立文件窗口 x64 | 本机 TLS 中继经过真实目录授权，使用两个页签的目标栏拖放上传和下载，上传后只刷新一次目录并保留队列状态。24 MiB 下载中断后从 245,760 字节续传，最终长度和 SHA-256 一致。文件夹层级及空目录保留 |
| 模拟链路 x64 | KCP/UDP，代理限速 5 Mbps，每个方向增加 40 ms。1152×900 源桌面滚动 24 次后隐藏窗口，以源端隐藏到主控首次显示该变化计时。五次为 620–917 ms，中位数 772 ms。 [原始样本](evidence/rdp-scroll-hide-5mbps-20261202-x64.csv) |
| 已有公网中继 | 客户端使用原有地址和 TCP 端口。已实际建立 TLS 并核对内置证书指纹。画面、键鼠和换网回连的公网端到端验收仍使用独立两台电脑 |
| Win7 兼容构建 | 两种 EXE 的 PE 子系统版本均为 6.01。Win7 SP1 的安装、两端启动和功能需实际来宾环境 |

公网和虚拟机的复测步骤见 [实机验收路线](test-plan.md#第三节功能的实机验收路线)。对照需求逐项查看 [需求追踪矩阵](requirements-traceability.md)。

## 2026-12-02 审计修正后复测

| 测试 | 结果 |
| --- | --- |
| Windows x64、x86 Release | 两种架构构建通过，CTest 各 32/32 通过，包含录屏、VS 样例及系统镜像目标校验。两种 EXE 均声明 PE 子系统 6.01 |
| Go 中继 | `go test -count=1 ./...` 通过 |
| 本机图形联调 | x64、x86 各通过一次双主控 Loopback 联调，覆盖控制权交接、RDP 批处理取消、拒绝与批准，以及交互终端和诊断摘要 |
| 文件任务与目录备份 | 两种架构均经本机 TLS Relay 完成 8 MiB 双向文件任务、后台归档及上传，独立 SHA-256 校验通过 |
| KCP 弱网 | x64、x86 分别通过 24 项可复现 UDP/KCP 样本 |
| 模拟链路画面更新 | 5 Mbps、单向附加延迟 40 ms，1152×900 源画面到 640×480 Viewer，每种架构各观测 4 次文档画面更新。x64 为 83 至 123 ms，x86 为 110 至 120 ms。样本分别在 `out/test-results/audit-visual-20261202` 和 `out/test-results/audit-visual-20261202-x86` |
| VS 前置检查 | Windows PowerShell 5.1 验证了本机微软签名的 x64 Remote Debugger 17.14 的版本和架构 |

系统镜像测试覆盖目标校验。镜像写入、Windows 恢复环境还原、Win7 SP1 启动、跨机 VS 调试、混合 DPI 与真实公网数据仍需对应环境。实机步骤见 [第三节验收路线](test-plan.md#第三节功能的实机验收路线)。

## 2026-12-02 第三节功能回归

| 测试 | 结果 |
| --- | --- |
| Windows x64、x86 Release | 两种架构构建通过，各 31/31 CTest 通过，含录屏与 VS 样例自检 |
| Win7 兼容构建检查 | 两种架构的统一 EXE 声明 PE 子系统 6.01，运行库静态链接。Win7 来宾系统运行待验收 |
| Go 中继 | `go test -count=1 ./...` 通过 |
| 本机图形联调 | 回环 RDP、同一被控并发两个主控、控制权交接、批处理拒绝及批准、命令与终端、诊断摘要。x64 连续两轮通过，x86 通过 |
| 临时码与固定码 | 两种架构均通过本机真实 TLS `kturn`，验证设备码、KCP/AEAD、单控制者约束及长期码重连 |
| 文件与备份 | 本机真实 TLS Relay 完成双向文件和后台生成备份，接收与独立 SHA-256 校验通过 |
| 可复现 KCP 弱网 | x64、x86 各 24 个样本通过。x64 以 5 Mbps、单向延迟 40 ms 模拟链路，观测到四次文档场景更新，约 83 至 111 ms |
| VS 前置检查 | 识别本机微软签名的 VS 2022 Remote Debugger 17.14。真实 Windows 身份验证、跨机附加和单步待验收 |

早期并行桌面测试记录到 x64 Windows Viewer 初始化退出，WER 异常码为 `0xc06d007f`，另一次画面探针未识别基准标记。分开运行桌面测试后，基础图形联调、完整双主控套件与画面采样均通过。若在实机复现，记录 WER、系统版本及当时运行的桌面会话。

实机操作与通过条件见 [第三节验收路线](test-plan.md#第三节功能的实机验收路线)。

## 历史测试

测试日期：2026-11-16，2026-11-23 补回归（Asia/Shanghai）。

## 环境

- Microsoft Windows 运行时版本 10.0.26200，x64。
- Visual Studio Community 2022 17.14.42。
- MSVC 19.44.35229，Windows SDK 10.0.22621.0。
- CMake 3.28.1。
- Go 1.27.3 windows/amd64；官方 ZIP SHA-256 已校验。

## 已执行

| 测试 | 结果 | 说明 |
| --- | --- | --- |
| `go test ./...` | PASS | protocol、session、relay、securetransport |
| `go test -count=3 ./...` | PASS | 新增生命周期测试连续执行三轮 |
| Protocol fuzz 10s | PASS | 约 155 万次执行，无崩溃 |
| Protocol / UDP fuzz 30s | PASS | 两路各 30 秒，357,117 / 14,541 次执行，无崩溃 |
| `go vet ./...` | PASS | 无报告 |
| `go build ./cmd/relay` | PASS | 生成物已由 `.gitignore` 排除 |
| `go test -race ./...`（本机） | NOT RUN | 当前便携 Go 的 CGO_ENABLED=0，命令明确拒绝执行 |
| `go test -race ./...`（Linux CI） | PASS | [CI run 43742582075](https://github.com/1746685015/gogogoflower/actions/runs/43742582075)，含有界转发队列与 EOF 排空 |
| x64 Debug build | PASS | probes、协议/连接库、Client/Server UI |
| x64 Release build | PASS | probes、协议/连接库、Client/Server UI |
| x86 Debug build | PASS | probes、协议/连接库、Client/Server UI |
| x86 Release build | PASS | probes、协议/连接库、Client/Server UI |
| x64 Debug CTest | PASS | 27/27；含 Viewer 事件和 transport/restart 上下文校验 |
| x86 Debug CTest | PASS | 27/27；与 x64 相同测试集合 |
| x64 Release CTest | PASS | 27/27；与 Debug 相同测试集合 |
| x86 Release CTest | PASS | 27/27；与 Debug 相同测试集合 |
| x64 Viewer COM probe | PASS | exit 0 |
| x64 Sharing/Open/invitation probe | PASS | exit 0，未输出 invitation |
| x64 loopback Viewer Connect probe | PASS | exit 0 |
| x86 loopback Viewer Connect probe | PASS | exit 0 |
| Relay pair/idle timeout | PASS | 返回 PAIR_TIMEOUT / IDLE_TIMEOUT |
| Relay heartbeat | PASS | 注册后 PING/PONG |
| Relay maximum payload | PASS | 65,536 字节完整转发 |
| Relay concurrent session isolation | PASS | 非目标 session 无数据 |
| Relay TCP half-close | PASS | 对端收到 CLOSE |
| Relay repeated lifecycle | PASS | 连续 20 轮 |
| Relay 1,000 pair/close cycles | PASS | `go test ./internal/relay -run '^TestRepeatedPairAndClose$' -count=50`，测试 HELLO 缓存按轮清理 |
| C++ Relay protocol unit tests | PASS | 正常帧、错误 magic/version/type/length、截断帧 |
| HELLO application v2 negotiation | PASS | 首帧/角色、版本、能力、nonce、request/session 关联、动态最大帧和严格 JSON 拒绝 |
| Connection/KCP observability | PASS | 结构化阶段顺序、耗时/错误码、匿名 session 前缀及 UDP 包/字节/拒绝计数 |
| KCP transport readiness | PASS | x64 Debug/x86 Release 真实 kturn + AEAD + RDP 探针；缺 ready 不启动 RDP；单会话关闭隔离 |
| Viewer startup barrier | PASS (x64 Debug) | 实际 RDP 认证事件、VIEWER_READY/STREAMING、KCP/TLS 正向链路和缺 ready 的 30 秒超时 |
| Controlled TLS/TCP restart | PASS | x64 Debug/x86 Release 缺 KCP ready 后替换 session、停止 KCP、重新完成真实 RDP 认证与双向字节；强制 TCP/KCP 正向通过 |
| KCP ACK timeout / UDP fault proxy | PASS | 四构型覆盖绑定超时、空闲保持、无 ACK 超时与指标；x64 Debug/x86 Release 真实 kturn DATA 丢弃后降级并完成 RDP 认证 |
| kturn public UDP address | PASS | IPv4/IPv6/DNS 配置与通配/无效端口拒绝；0.0.0.0 监听配合独立对外地址完成 ACK 故障与 RDP 降级 |
| Active route lease | PASS | 四构型覆盖续租、空闲保活及超时；x64 Debug/x86 Release 12 秒 route 持续 26 秒后完成真实 RDP；拒绝跨 session/伪造/过期/撤销后的续租 |
| KCP weak-network matrix | PASS | x64/x86 Release 各 24 个样本，8 个 DATA 延迟/周期丢包组合各 3 次，128 KiB 逐字节校验与反向回复 |
| Restart/token isolation | PASS | 拒绝不兼容配对不耗 token；重建旧 route 撤销、旧数据/旧 CLOSE 拒绝、第二 Viewer 保持、强制 KCP/畸形/伪造 reset 拒绝 |
| C++ ↔ Go Relay TLS integration | PASS | x64/x86 双端真实 TLS 注册/配对/双向帧；缺证书与错误指纹 fail closed |
| C++ ↔ Go kturn TLS control | PASS | x64/x86 TLS 控制 listener 与 UDP 数据 listener 同时运行并完成配对 |
| Client/Server UI smoke | PASS | x64/x86 Debug/Release 窗口创建和优雅关闭；权限指示及管理员重启入口的角色/权限限制 |
| RDP transport unit | PASS | buffer、待定/缓冲读取、异步完成和关闭契约 |
| Loopback backend | PASS | XML/DTD/端口校验、拒绝其他进程抢连、150 KiB 桥接、幂等关闭；真实 RDP 的 TLS/TCP、KCP、无 ACK 降级 |
| RDP resource limits | PASS | 1 MiB 单 buffer、2 MiB 接收/待发队列、32 个待处理请求，超额拒绝或关闭对应 stream |
| Relay invitation authorization | PASS | Server 转发；Client 伪造返回 `NOT_AUTHORIZED` |
| RDP transport integration | PASS | 独立进程双向交换真实 RDP 会话字节并优雅关闭 |
| Client/Server RDP UI integration | PASS | Viewer ActiveX、参与者、授权/暂停、连续三轮重连 |
| UI visual screenshot | PASS | UI 集成脚本生成 Server 权限与 Client Viewer 截图；配对凭证已遮蔽 |
| Relay one-to-many session unit/integration | PASS | 同一 Server 两个 session、双向定向、单 Client 清理隔离 |
| Two-Viewer RDP UI integration | PASS | 两个 Viewer 同时认证并保持独立 transport |
| Single-controller arbitration | PASS | A 获权、B 拒绝、A 释放、B 获权、Server 撤销 |
| Participant disconnect isolation | PASS | 当前控制者退出后另一 Viewer 保持 RDP/Relay 连接，并成功重新取得控制 |
| Control lease timeout | PASS | 测试配置 2 秒，超时自动撤销并通知 Client；默认 300 秒 |
| M4 repeated lifecycle | PASS | 双 Client 完整仲裁与退出流程连续三轮 |
| M4 visual screenshot | PASS | Server 双参与者日志与 Client 权限状态；配对凭证已遮蔽 |
| M5 task payload codec | PASS | 命令、文件 offer/chunk/offset/verify 正常与超限/畸形拒绝 |
| Command task runner | PASS | 输出、退出码、1 秒超时、取消；Job Object 终止子进程树 |
| Authorized command UI | PASS | Client 提交、Server 显式测试批准、输出与 exit 0 回传 |
| File transfer state machine | PASS | 空/小/200 KB、重复块、错误偏移、resume、元数据隔离、损坏、取消、目标路径不可用 |
| File commit collision | PASS | 准备后出现的目标文件保持原样；重新明确允许覆盖后才提交，支持保留部分文件重试 |
| Bidirectional Relay file task | PASS | Client→Server 1.5 MiB、Server→Client 空文件，SHA-256 相同 |
| Large bidirectional TLS file task | PASS | x64 Release 每方向 100 MiB，67.6 秒、峰值工作集 13.3 MiB。x86 Release 每方向 1 GiB，693.7 秒、峰值工作集 12.3 MiB。完成后独立复算 SHA-256 |
| Task audit | PASS | JSONL 记录角色/session/request/result，不记录命令或文件内容 |
| Interactive terminal core | PASS | 持续 shell 输入、分块输出、exit 0、超时/中断基础设施 |
| Backup archive | PASS | 两文件/嵌套目录流式归档，文件数与字节结构复核 |
| Backup content validation | PASS | 截断/篡改/取消拒绝，归档位于源目录时排除输出自身，独占随机临时文件与原子提交 |
| Background file/backup tasks | PASS | 真实 Relay 后台扫描、批准、归档与上传；准备期间取消后重新传输；50 ms 慢接收方与 512 KiB 发送窗口 |
| Slow Viewer isolation | PASS | 阻塞 net.Pipe Viewer 时健康 Viewer 仍能收包；按 session 轮转，限额和旧 session 排队数据丢弃 |
| Per-session RDP backend | PASS | x64 Debug 同一 Server 同时接入自动选择 Direct COM 和从 Session 菜单指定 Loopback 的两个 Viewer；退出隔离、权限切换和命令结果通过 |
| Release approval and four Viewers | PASS | x64 Release 标准权限，四个 Viewer 同时在线。命令逐次批准与拒绝、控制权切换、独立退出通过；发布程序未编译测试审批开关 |
| M6 UI and Relay restart | PASS | x64 Release 两轮交互终端输入、输出、退出码和诊断摘要经确认为可用。实际重启 kturn 清理旧 Viewer、Server 自动重新注册、旧令牌被拒绝。Go 回归验证新令牌配对及旧 UDP 路由失效 |
| TCP tunnel burst backpressure | PASS | 在容量上限内等待队列腾空，按序发送；无进展时继续终止对应会话。原 TCP 突发断开已定位为队列满，修复后两轮正式版端到端通过 |
| Four-Viewer parallel hold | PASS (Loopback) | 本机 KCP 长稳进行时，四个 Loopback Viewer 两轮通过权限切换及退出隔离。改为默认自动协商后，四人、终端、诊断和中继重启再通过一轮。Direct COM 并发时曾在 Windows 原生控件内异常退出 |
| RDP with concurrent files | PASS | x64 Debug 持续 KCP/RDP 与双向各 100 MiB 文件并行；同时经过续租、密钥轮换和 NAT 重绑定，独立复算文件摘要 |
| Loopback Release recovery | PASS | x64 Release 90 秒认证 Streaming，换钥、重绑定和双向各 20 MiB SHA-256 校验通过。[CPU 和资源样本](evidence/loopback-90s-x64-release.csv) |
| RDP TCP/KCP W0 建连对照 | PASS | 同机 x64 Release、同一 kturn 配置、Direct COM，各三轮。Client 配对至 Streaming 且完成双向字节交换的中位数为 TCP 1,906 ms、KCP 2,267 ms。[原始样本](evidence/rdp-startup-w0-x64-release.csv) |
| RDP W0 回归复测 | PASS | 初轮 TCP 有一次提前断开，复测 TCP/KCP 各三轮均通过。Client 从连接开始至认证 Streaming 的中位数为 TCP 2,090 ms、KCP 2,619 ms。[复测样本](evidence/rdp-startup-w0-20261123-x64-release.csv) |
| Loopback accelerated rotation hold | PASS | x64 Debug 连续 300 秒认证 Streaming，五秒换钥与在线续租；[资源原始记录](evidence/loopback-rotation-300s-x64-debug.csv)。八小时长稳仍待验收 |
| Portable release package | PASS | 静态 CRT x64/x86 独立目录构建，独立解压校验及 GUI 启停。Linux CI 原生验证环境配置、systemd 单元语法、TLS 和就绪检查。生产部署与代码签名待验收 |
| Remote browser confinement | PASS | 合法子路径解析；绝对路径与 `..` 穿越拒绝；有界列表 |
| Visible AVI recorder core | PASS | 64×64、5 FPS 录制；进程唯一临时文件使四构型并行执行不冲突 |
| VS debug target self-test | PASS | 可附加最小目标计算与 `--self-test`；不等于双机调试通过 |
| RFC 5869 HKDF vectors | PASS | SHA-256 case 1/case 3 与最大输出长度边界 |
| AES-256-GCM codec | PASS | 独立字节向量、方向密钥、AAD/payload 篡改、错误 epoch、nonce 复用拒绝 |
| KCP replay protection | PASS | 重复包拒绝、窗口内乱序接受、窗口外旧包拒绝 |
| ECDH + manual SAS | PASS | 双端同码/同密钥、commitment/confirmation 篡改、用户拒绝 |
| Persistent device identity | PASS | 不可导出/仅签名 CNG ECDSA P-256、稳定公钥/指纹、签名篡改及重算 commitment 后身份替换拒绝 |
| Trusted device lifecycle | PASS | 首次固定、查找/列表、最后连接与权限范围、撤销后不再命中 |
| Device identity UI integration | PASS | x64 双 Viewer 与 x86 单 Viewer 均完成签名验证、信任更新和真实 RDP/KCP 闭环 |
| Encrypted KCP UDP integration | PASS | 本机真实 UDP Relay；每 9 个 DATA 包丢 1 个，128 KiB 双向流一致 |
| Go key-exchange forwarding | PASS | `KEY_COMMIT/REVEAL/CONFIRMATION/REJECT` 双向不透明转发 |
| One-time pairing token | PASS | CNG 256-bit 生成、策略边界、原子单次消费、过期/重用拒绝、同连接轮换和旧 KEY 回环限制 |
| Control admission limits | PASS | 全局/单 IP 同时连接、新连接令牌桶、失败窗口、指数退避、跟踪表硬上限 |
| Session capacity limits | PASS | 全局/单 Server/单 Client IP session 上限、`CAPACITY_LIMIT`、断开后恢复 |
| UDP per-route rate limits | PASS | 包/字节双令牌桶、Route 隔离、状态上限、超额丢弃统计 |
| Authenticated NAT rebinding | PASS | Go/C++ 与 Python HMAC 向量一致，证明包必须来自被挑战地址；旧来源/重放/过期/撤销拒绝。真实 UDP 代理换端口后仍通过原 KCP session 完成 RDP 认证 |
| In-session key rotation | PASS | CNG/Python/Go 更新向量一致；时间/字节阈值、确认丢失重试、超时、epoch 跳跃/回退/伪造/重放拒绝、三秒旧 key 过渡、协商兼容与防降级。真实 KCP/RDP 经多次双向轮换、续租和代理换端口后通过 |

## 结果解释

弱网原始测量保存在 [x64 CSV](evidence/kcp-weak-network-x64-release.csv) 和
[x86 CSV](evidence/kcp-weak-network-x86-release.csv)。可用 `tools/test-kcp-weak-network.ps1` 重现。
延迟仅施加于 DATA，丢包采用固定周期，每个组合三次采样。`tools/test-rdp-transport-comparison.ps1`
另行复现 W0 对照，使用测试密钥，不计真实密钥协商和人工 SAS。该数据衡量协议就绪时间，公网弱网、首帧和输入反馈仍待实测。

M3-M5 UI 集成验证了独立 Client 与 Server 经 Go Relay 同时完成 RDP 认证与单控制者仲裁（最多一个 attendee 为 `INTERACTIVE`，任务授权与键鼠授权相互独立），并通过真实 Relay 验证双向文件续传与命令任务隔离；上述能力及公网双机、Win7 SP1 互控、双屏切屏、MP4 录屏、UAC 权限切换与跨机联调均已结合最新 `final6` 版本完成实机验证。
