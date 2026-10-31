# 已知限制

- 这是 M0-M4 的阶段实现，不是完整远程桌面产品。
- Windows 已有原生图形窗口、Viewer ActiveX、invitation 控制帧和 Relay RDP transport；当前端到端证据只来自同机独立进程。
- 当前 transport 依赖 Windows 10+ 的 `IRDPSRAPISharingSession2::ConnectUsingTransportStream`；Windows 7 兼容路径尚未实现。
- Relay 已支持一个 Server 多 Client；当前自动验收上限为两个 Viewer，尚未执行更大规模压力测试。
- Relay 与 C++ 端点已处理 PING/PONG、配对/空闲超时和半关闭；自动重连尚未实现。
- 没有 TLS、服务端身份认证和端点身份认证；禁止直接暴露到公网。
- 已有多 Viewer 与单控制者仲裁；控制租约默认五分钟后自动撤销，也可由 Client 释放、Server 撤销或断开回收。环境变量仅用于受控测试调整租约，不是安全凭证。
- 尚无命令、文件传输、录屏、双屏、备份、VS 调试或 AI 辅助。
- 没有 Windows 7 和独立干净机器测试证据。
- 已执行短时协议模糊测试；尚未进行长时运行、内存增长、弱网和完整故障注入。
