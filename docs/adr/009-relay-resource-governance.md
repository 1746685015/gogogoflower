# ADR-009：Relay/kturn 单实例资源治理

## 状态

Accepted，2026-11-06。

## 背景

公网 listener 即使启用 TLS，仍可能被慢连接、在线猜测、连接洪泛或单个高流量 UDP Route 耗尽。
已有帧长和超时限制不足以给连接、会话、认证失败状态及数据面带宽建立硬边界。

## 决策

1. 控制 listener 在创建 endpoint goroutine 前执行全局/单源 IP 同时连接上限和单 IP 新连接令牌桶；
   超额连接立即关闭。
2. REGISTER 与 CONNECT 使用相互独立的源 IP 失败桶，达到窗口阈值后执行最高有界的指数退避。
3. 失败跟踪表具有硬上限和空闲清理，不能由不断变化的来源造成无界内存增长。
4. Session Manager 限制全局 session 与单 Server session，Admission Controller 另外限制单 Client IP
   活跃 session；一个 session 最多签发一个 UDP Route。容量不足返回 `CAPACITY_LIMIT`，不把容量问题
   计为口令失败，断开时同步释放额度。
5. kturn 在 Route/来源验证成功后才创建单 Route 令牌桶，同时限制 UDP 包速率、字节速率和突发量。
6. 无效或超额 UDP 包只增加原子聚合计数并丢弃，不逐包创建 goroutine、分配 limiter 状态或写日志。
7. 所有默认值都可通过命令参数/环境变量降低或按容量调高，但不能配置为负数或让单维度超过全局上限。

## 默认边界

- 控制连接：全局 1024，单 IP 32；单 IP 每分钟 120 个新连接，允许 64 个突发。
- Session：全局 4096，单 Server 8，单 Client IP 16。
- 认证失败：1 分钟 8 次，初始退避 5 秒，指数级最高 32 倍。
- UDP Route：5000 包/s、10 MiB/s，允许 1000 包与 2 MiB 突发。

## 结果与剩余风险

资源消耗现在具有单实例硬边界，单个来源不能无限创建连接/session/Route，单个已认证 Route 也不能无限
占用 UDP 转发预算。限制基于直接 peer IP，不盲目信任可伪造应用头；同一 NAT 后的用户共享额度。当前
方案还不是分布式限流：多实例部署、可信代理、设备维度限流、容量告警和真实公网压测仍需单独完成。
