# 测试计划

## 自动化层级

### Protocol unit

- 消息头和 payload 往返。
- Magic、版本、未知类型和超长 payload 拒绝。
- 截断 payload 拒绝。
- 大 payload 写入限制。

### Session unit

- 注册、配对、随机 session ID 和双向 peer 查找。
- 重复 KEY 拒绝。
- 不存在 Server 的配对失败。
- 任一端移除后双方关系清理。

### Relay integration

- REGISTER / CONNECT / PAIR_OK。
- Client → Server 与 Server → Client 数据帧。
- session ID 不匹配时不转发。
- 两个并发 session 之间不串线。
- 最大允许 payload 完整转发。
- PING/PONG、配对超时和空闲超时。
- TCP 半关闭通知对端。
- 连续 20 轮注册、配对、关闭与清理。
- 重复注册和不存在 Server 的明确错误。
- Context 取消后 listener、连接和 goroutine 回收。

### Windows feasibility

- x64/x86 Debug/Release 构建。
- Viewer COM 对象创建。
- SharingSession 创建、`Open()`、invitation 非空。
- invitation 不输出的同机 Viewer `Connect()` 调用。

### M3 RDP integration

- RDP transport buffer 的待定读取、缓冲读取、异步完成和关闭契约。
- Server-only invitation 转发和 Client 伪造拒绝。
- 两个独立进程经 Go Relay 交换真实 RDP 握手和会话字节。
- Client 主窗口存在 `AtlAxWin` Viewer 子窗口。
- Server 能看到已认证参与者，显式授权为 `INTERACTIVE`，再暂停为 `VIEW`。
- 完整 UI 会话连续三轮创建、断开并再次建立。

Protocol decoder 已加入 fuzz 入口与种子语料；普通 `go test` 会执行种子，长时间 fuzz 作为后续专项测试。

## 下一批测试

- 连续 1,000 次注册/配对/断开和资源曲线。
- 慢头、慢 payload 与写阻塞。
- 持续 fuzz protocol decoder。
- Relay 进程终止与重启。
- 局域网双机与公网中转。
- 人工核对画面持续刷新和真实鼠标/键盘输入。
- W0-W5 弱网档位、资源增长和干净环境复现。

每次正式测试记录日期、commit、系统、架构、命令、退出码和未通过项，不只保存成功截图。
