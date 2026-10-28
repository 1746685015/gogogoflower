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
- 重复注册和不存在 Server 的明确错误。
- Context 取消后 listener、连接和 goroutine 回收。

### Windows feasibility

- x64/x86 Debug/Release 构建。
- Viewer COM 对象创建。
- SharingSession 创建、`Open()`、invitation 非空。
- invitation 不输出的同机 Viewer `Connect()` 调用。

## 下一批测试

- `go test -race ./...`。
- 连续 1,000 次注册/配对/断开。
- 两个以上并行 session 的隔离测试。
- 慢头、慢 payload、写阻塞和半关闭。
- fuzz protocol decoder。
- Relay 进程终止与重启。
- Windows GUI 消息泵下的真实 Viewer 画面。
- 局域网双机与公网中转。
- W0-W5 弱网档位、资源增长和干净环境复现。

每次正式测试记录日期、commit、系统、架构、命令、退出码和未通过项，不只保存成功截图。
