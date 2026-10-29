# 架构

## 当前边界

```text
Client Win32 UI                    Server Win32 UI
UI thread + hosted Viewer          UI thread + SharingSession
        |                                  |
RDP transport + RDSRelayConnection        RDP transport + RDSRelayConnection
        +---------- framed TCP -----------+
                         |
                  Go Relay service
          protocol / registry / session / routing
```

M3 已把真实 RDP 字节流封装为 `TUNNEL_DATA`，Relay 只做不透明路由。Server 通过专用 `INVITATION` 控制帧发送短期 invitation，Client 在 UI 中承载 Viewer ActiveX。当前证据来自同一 Windows 登录会话中的独立进程，不代表局域网或公网双机已验证。

## 组件职责

| 组件 | 当前职责 | 不负责 |
| --- | --- | --- |
| Protocol | 固定头编解码、版本/类型/长度校验 | 业务授权、RDP 解析 |
| Session Manager | 注册 KEY、单对单配对、随机 session ID、并发保护 | socket I/O、日志 |
| Relay Server | 连接生命周期、消息白名单、超时、双向路由 | 解析桌面内容 |
| Sharing Adapter | SharingSession、invitation、自定义 transport、参与者控制级别 | Relay 路由、长期凭证存储 |
| Viewer Adapter | `AtlAxWin` ActiveX 宿主、invitation 与自定义 transport | 权限仲裁、Relay 会话表 |
| RDP Transport | COM buffer、异步读写完成、Relay 字节适配、关闭与指标 | 解析或修改 RDP 内容 |
| Relay Connection | 后台 DNS/TCP、握手、心跳、帧收发、取消与清理 | 阻塞 UI、记录凭证 |
| Win32 UI | 配置输入、状态/错误/活动日志、窗口生命周期 | 网络线程内直接操作控件 |

## Relay 并发模型

- 每个 TCP 连接由一个读取 goroutine 处理。
- 每个 endpoint 有独立写互斥，防止配对通知、转发和关闭消息交叉写帧。
- Session Manager 用单一互斥保护注册表和配对关系。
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

## 下一阶段

1. M4：把当前一对一 Relay 会话扩展为一个 Server 对多个独立 Viewer。
2. 增加参与者事件模型、控制请求、单控制者租约和异常撤销。
3. 在 M5 为命令与文件任务建立独立授权和任务协议。
