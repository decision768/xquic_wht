# ca_adaptive 第一版 | 双 5G 文件 GET

目标是在允许的平均 GET FCT 增幅内降低服务端发送费用。Adaptive 仍按路径表现选主路，5G2 可以继续承担大部分流量。只有接收进度领先且两路有余力时，才压低高价路径的新正文发送速率。

## 如何启用

服务端 `netins_udp_mini_api_server` 保留原来的目录、端口等参数，追加以下参数。除调度器名称外，下面列出的是默认值。

```text
--scheduler ca_adaptive --adaptive-warmup-seconds 0.9
--ca-baseline-seconds 17.516950 --ca-slack-pct 5 --ca-alpha-pct 50
--ca-cheap-price 1 --ca-expensive-price 3
```

- 两端均需使用新版 mini。服务端沿用默认 BBR，当前 CUBIC 分支没有提供本算法所需的速率采样。客户端沿用原 GET 参数。
- 5G1 对应 `rmnet_data0`，5G2 对应 `usb0`。客户端上报实际路径 ID，接口无法识别时不节流。
- 基线取此前 43 轮 500 MiB 的 `original_minrtt` 平均 GET FCT。更换文件大小或环境时应换用相应的独立基线。放宽 5% 的进度参考时间约为 18.393 s，放宽 10% 约为 19.269 s。单次传输没有硬截止保证。
- 价格是每 MiB 的相对单价，要求 0 < 低价 < 高价。第一版按价格顺序选路，价差只影响费用统计。节流强度由 `--ca-alpha-pct` 控制，取值 0～100，设为 0 可关闭节流并保留反馈。

## 调度过程

1. **性能模式 `performance`**。按 Adaptive 预热和选路。客户端收到 `x-ca-progress` 响应头后，随正文读取约每 100 ms 回报从首次提交 GET 起的耗时及累计唯一正文，末次读取再上报。服务端进入批量传输阶段后，由选路调用约每 100 ms 更新一次估计。
2. **节费模式 `cost`**。最近 10 个周期内，每条路径用首次发送的 STREAM 字节速率与 ACK 确认速率的 97% 取小值。低价能力 L 取均值减标准差并截到非负，高价能力 H 取不限额时的均值。两路各有至少 10 个有效、非应用受限的采样且近期仍有采样，低价路能发、进度领先、能力有余量，连续 3 个周期收到符合条件的新反馈才进入。
3. **恢复模式 `recovery`**。进度落后、能力不足、路径失效或超过 300 ms 没有反馈时，立即解除已有的费用限制，交回 Adaptive 并重新收集不限额样本。连续节费约 2 s 后也主动回到性能模式刷新估计。

设参考时间为 D，已用时间 t 为客户端报告值加服务端收到报告后经过的时间，α 为节流百分比除以 100。所有速率均以 B/s 计算。

```text
所需速率 R = (文件大小 − 接收端累计唯一正文) / (D − t)
高价目标速率 G = max(0, H − α × (L + H − R))
低价目标份额 = L / (L + G)
```

例如 L、H、R 分别为 5、25、26 MiB/s，α 为 0.5 时，高价目标为 23 MiB/s，低价目标份额约为 17.9%。服务端按首次发送的 STREAM 字节与实际 QUIC 字节之比，把 G 折算成高价发送额度。低价路份额不足且能发时优先补足。高价路额度用完且低价路暂不可发时，普通新正文等待 1～5 ms 后重试。重传、探测、控制包和 FIN 不受该额度直接限制。

## 如何判断是否生效

服务端启用 `--telemetry-output PREFIX --attempt-id TOKEN --telemetry-interval-ms 100`，每次使用独立前缀和编号。

| 检查项 | 服务端 transport 日志 |
| --- | --- |
| 反馈是否到达 | `ca_elapsed_us`、`ca_body_bytes` 持续增加，`ca_cheap_id`、`ca_expensive_id` 与客户端接口一致 |
| 是否真的节流 | `ca_entries` 为进入次数，`ca_cheap_picks`、`ca_high_picks` 为节费选路次数，`ca_waits` 为等待次数。等待为零也可能发生分流 |
| 为什么没有节流 | 看 `ca_mode` 和 `ca_reason`。常见值有 `await_feedback`、`samples`、`behind`、`capacity`、`path_unavailable` |
| 限额与费用 | `ca_high_wire_Bps` 为高价 QUIC 目标速率，`ca_conn_cost` 为当前两条路径的连接累计费用。路径重建时需分段统计 |

用同批、同轮次完成的任务比较 **平均 GET FCT 之比减 1** 和 **1 减平均费用之比**，分母均取 `original_minrtt`。另报失败数、P95 和参考时间内完成比例。FCT 用客户端首次提交 GET 到收齐正文的时间，不能用正文持续时间或发送端 ACK 时间代替。

费用按服务端两路 `wire_sent_bytes` 的任务增量分别乘单价后求和，再除以 1,048,576。包含预热、协议开销、控制、重传和冗余，每次实际发送只计一次。反向反馈不计入。对照组使用同样的统计边界与单价。

**代码入口**　[服务端初始化](../mini/mini_server_cb.c) → [客户端上报](../mini/mini_client_cb.c) → [进度与额度控制](../src/transport/scheduler/xqc_scheduler_ca_adaptive.c) → [Adaptive 逐包选路](../src/transport/scheduler/xqc_scheduler_adaptive.c) → [实际发送扣减](../src/transport/xqc_send_ctl.c)
