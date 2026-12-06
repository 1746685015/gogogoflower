# 架构

## 当前边界

```text
Client Viewer                           Server SharingSession
   Direct COM / Loopback                  Direct COM / Loopback
          |                                       |
     KCP endpoint <-- encrypted UDP via kturn --> KCP endpoint
          |                                       |
          +-------------- TLS/kturn -------------+
             配对、权限、任务、TLS/TCP 桌面备用路径
```

Relay 为每个 Viewer 分配独立会话。文件与诊断在 TLS 中使用独立的队列预算，KCP 桌面流使用 UDP。

```mermaid
sequenceDiagram
    participant S as Server
    participant R as kturn
    participant C as Viewer
    S->>R: TLS HELLO、REGISTER
    C->>R: TLS HELLO、CONNECT
    R-->>S: DATA_OFFER、PAIR_OK
    R-->>C: DATA_OFFER、PAIR_OK
    Note over S,C: 经 TLS 核验身份和会话密钥，经 UDP 绑定 Route
    S->>C: 经 TLS 传递 invitation，确认 Viewer Ready
    Note over S,C: 经 kturn 双向传输 RDP 字节
    opt 新 Viewer
        Note over S,C: 新令牌和独立会话，Server 单独审批控制权
    end
    opt KCP 故障且双方允许 TCP
        R-->>S: SESSION_RESET 和新 PAIR_OK
        R-->>C: SESSION_RESET 和新 PAIR_OK
        Note over S,C: 释放旧 RDP 会话，以 TLS/TCP 重建并重新授权
    end
    opt Relay 断线
        Note over S,C: 两端结束旧会话，Server 可用新令牌有限重注册
    end
```

## 组件职责

| 组件 | 当前职责 | 不负责 |
| --- | --- | --- |
| Protocol | 固定头编解码、application v2 HELLO/能力协商、版本/类型/长度校验 | 业务授权、RDP 解析 |
| Session Manager | 短期 token 原子消费/轮换、一对多路由、随机 session ID、并发保护 | socket I/O、日志 |
| Relay Server | 连接生命周期、消息白名单、超时、双向路由 | 解析桌面内容 |
| Sharing Adapter | SharingSession、invitation、自定义 transport、参与者控制级别 | Relay 路由、长期凭证存储 |
| Viewer Adapter | `AtlAxWin` ActiveX 宿主、invitation 与自定义 transport | 权限仲裁、Relay 会话表 |
| RDP Transport | COM buffer、异步读写完成、Relay 字节适配、关闭与指标 | 解析或修改 RDP 内容 |
| Relay Connection | 后台 DNS/TCP、TLS 后 HELLO、动态帧上限、心跳、帧收发、取消与清理 | 阻塞 UI、记录凭证 |
| Win32 UI | 原生对话框与自绘工具栏/居中圆角输入框、全屏可收起/固定浮窗收纳篮、意外断连保护、状态/日志与 AI 提示词导出 | 网络线程内直接操作控件、非 Win32 UI 框架 |
| Permission | 控制请求、唯一控制者、拒绝/释放/撤销和断开回收 | 隐蔽授权、跨 session 授权 |
| Command Task | 逐次确认、Job Object、输出/退出码、超时/取消、RDP 侧信道 `.bat` 下发和审计 | 继承键鼠授权、隐蔽执行 |
| File Task | 双向 offer、分块/偏移、ACK、resume、SHA-256、原子提交、免授权全盘直传与需授权安全模式 | 解析 RDP |
| Terminal Task | 显式批准、持续 stdin/stdout、跨盘 `cd /d` 规整、`cls` 清屏、超时/中断、纯 TLS 无 RDP 终端与自动降级通道 | 隐蔽 shell、继承其他权限 |
| Diagnostics | 用户批准的有界脱敏系统/硬件/磁盘/网卡/服务/Top-10 进程/显示/DPI/RDP DLL 摘要与一键 Markdown 提示词导出 | 自动上传 AI、自动执行建议、采集用户隐私或密钥 |
| Display / Recorder | 共享矩形切换、主控/被控双端可见 8 FPS VFW `MSVC` 压缩 AVI 录屏（含光标、1.9 GB 上限、UAC 帧保持）与磁盘检查 | 隐蔽录制、音频 |
| Remote Browser / Backup | 授权根目录、路径限制、流式归档、复用校验传输 | 驱动级盘符、整机默认采集 |
| Persistent Config | Credential Manager 仅保存 Relay 地址/端口、可见 HKCU 登录启动 | 持久化一次性 token、Windows 服务、规避安全软件 |
| Device Identity | CNG 持久化不可导出 ECDSA P-256、签名临时 ECDH、信任指纹/最后连接/权限范围/撤销 | 把配对 token 当长期身份、自动授予键鼠权限 |

## Relay 并发模型

- 每个 TCP 连接由一个读取 goroutine 处理。
- 每个 endpoint 有独立写互斥，防止配对通知、转发和关闭消息交叉写帧。
- Session Manager 用单一互斥保护注册表、每个 session 的 Server/Client route 和清理关系。
- Server TCP endpoint 可对应多个 session；Client endpoint 只对应一个 session。Client 断开只删除其 route，Server 断开才关闭全部关联 Client。
- Context 取消时关闭 listener 和全部连接；连接 goroutine 通过 `WaitGroup` 回收。
- 读空闲超时和写超时防止永久占用连接。

## Windows 线程与资源模型

- 每个 RDP 探针只在主 STA 线程使用 COM 对象。
- `RDSComApartment` 负责配对 `CoInitializeEx` / `CoUninitialize`。
- WRL `ComPtr` 管理 COM 引用；`RDSScopedBStr` 管理 BSTR。
- invitation 不打印，回环测试使用后在字符串缓冲区清零。
- Client/Server UI 线程只处理窗口消息；阻塞 Winsock I/O 在可取消工作线程中执行。
- 后台结果复制后通过私有 `WM_APP` 消息送回 UI，窗口销毁时先关闭 socket 再 `join` 工作线程。
- RDP transport 在独立工作线程串行完成读写回调，避免 RDP 栈同步重入；COM buffer 引用仍由 RDP 栈释放。
- 出站慢路径包按 TPKT 声明长度定位，快速路径使用 API 的 payload offset；内部 transport 前缀不会进入 Relay。
- Client invitation 从 Relay 工作线程复制到 UI STA，使用后立即清零；任何日志均不记录 invitation 或 RDP payload。
- socket、线程、COM 和 BSTR 均由单一所有者或 RAII 对象管理。
- RDP invitation 的授权字符串和组名按 session 派生且唯一，满足 Windows Sharing API 的会话内唯一性约束。
- Client 发起控制请求；Server 只有在没有现有控制者时才进入待审批状态。授权、拒绝、释放和撤销都通过带 session ID 的控制帧显式传播；控制租约默认 300 秒，超时自动降权。
- Relay 工作线程把任务帧复制到 UI 消息；命令批准后由独立工作线程执行，Windows Job Object 负责终止子进程树。
- 文件按 48 KiB 块读取，接收端只接受精确或完全重复的偏移；`.rds.part` 在 SHA-256 一致后才提交。
- 任务审计为 JSON Lines，只含 UTC、角色、匿名 session 前缀、request ID、事件和结果。

## M6 外部验收边界

- 终端、备份归档、路径限制和 AVI 核心已自动测试；UI 完整人工演示仍需保存证据。
- 双屏需要第二块物理显示器；固定启动需要重新登录；VS 调试需要另一台安装匹配 Remote Tools 的机器。
- 文件浏览是 ADR-005 的用户态等价能力，需老师确认是否接受，不能标成真实盘符映射。
- 后续 M7 执行独立机器、弱网、长稳和完整故障注入；这些未执行项不因 M6 代码提交而自动变成 Verified。
