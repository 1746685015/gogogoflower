# 架构

## 当前边界

```text
Client Win32 probe              Server Win32 probe
RDP Viewer COM                 RDP Sharing COM
        |                            |
        +----- future tunnel --------+
                     |
              Go Relay service
      protocol / registry / session / routing
```

当前 Windows 原型只验证同机 RDP Sharing API 可用性；Relay 当前转发自定义的 `TUNNEL_DATA` 帧，尚未把真实 RDP 传输流接入 Relay。

## 组件职责

| 组件 | 当前职责 | 不负责 |
| --- | --- | --- |
| Protocol | 固定头编解码、版本/类型/长度校验 | 业务授权、RDP 解析 |
| Session Manager | 注册 KEY、单对单配对、随机 session ID、并发保护 | socket I/O、日志 |
| Relay Server | 连接生命周期、消息白名单、超时、双向路由 | 解析桌面内容 |
| Sharing Probe | COM 初始化、SharingSession、Open、invitation | 网络发布、长期凭证存储 |
| Viewer Probe | Viewer COM 创建和 invitation 连接调用 | ActiveX 图形承载、完整桌面窗口 |

## Relay 并发模型

- 每个 TCP 连接由一个读取 goroutine 处理。
- 每个 endpoint 有独立写互斥，防止配对通知、转发和关闭消息交叉写帧。
- Session Manager 用单一互斥保护注册表和配对关系。
- Context 取消时关闭 listener 和全部连接；连接 goroutine 通过 `WaitGroup` 回收。
- 读空闲超时和写超时防止永久占用连接。

## Windows 线程与资源模型

- 目前每个探针只在主 STA 线程使用 COM 对象。
- `RDSComApartment` 负责配对 `CoInitializeEx` / `CoUninitialize`。
- WRL `ComPtr` 管理 COM 引用；`RDSScopedBStr` 管理 BSTR。
- invitation 不打印，回环测试使用后在字符串缓冲区清零。
- 后续 GUI 必须让 UI 线程只处理窗口消息，网络 I/O 放后台线程，并通过窗口消息/队列返回结果。

## 下一阶段

1. M1：补心跳策略、配对等待超时、持续压力/故障测试。
2. M2：建立 Client/Server 纯 Win32 窗口和后台网络线程。
3. M3：设计本地回环 socket 与 Relay 数据通道的 RDP transport stream 适配。
4. 完成观看/控制权限分离后，才进入多人、命令和文件任务。
