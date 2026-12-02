# Q3 中断路由计数

先用日用 B0 的真实原始/转换资源表和本机 TDH 描述解析 16 位 ISR 向量，再在一次性诊断 KMD 中采样 miniport 入口的 DIRQL 与现有提交同步回调的 DIRQL。该诊断构建只观测，不改变 IRQ 屏蔽、源命令、唤醒或完成路径。

| 回执 | 内容 |
|---|---|
| [B0 计数](baseline-irq-counts.json) | 三条已分配的 IRQ、两个空闲窗口与八个硬件进程 |
| [构建](build.json) | 签名 KMD 与 catalog、完整目标及 14 个 Windows CPU 控制 |

[计数启动及连接中断](transport-interruption.json)列明最后可核验的实机状态和恢复入口。

设备侧受控启动和实机数据汇集于[本轮证据目录](</Users/rujian/Documents/Codex/switch-gm20b-perf-evidence-20261127/followup-20261128/queue-q3>)。独立 KMDF 诊断的历史 2/2 回执属于不同驱动身份。当前结论见工作队列。

在 boot 110327 切换到一次性单路计数 KMD 后，设备无响应，所有者人工重启。boot 110389 为 Code 43。原先的目录查询给出了两项零长度，取回原件实际为 128 KiB 和 64 KiB。离线解析分别得到 3 和 2 条同刻记录，未得到任何 ISR 或 KMD 源计数。试验窗口删失，原因仍开放。随后计划重启恢复日用 B0，boot 110483、Code 0、永久许可。下一项为 Q4。

| 回执 | 范围 |
|---|---|
| [实机结果](hardware-results.json) | 原路由、只读同步采样、未完成试验 |
| [ETW 离线核验](etw-summary.json) | 两份原件、解析器、删失和丢失字段 |
| [未响应故障](unresponsive-110327.json) | 人工观察、41/6008 和转储清单 |
| [恢复重启](controlled-restart.json) | 人工重启与计划恢复的独立时间窗 |
| [恢复与清理](cleanup.json) | 八项完整哈希、实际许可、临时包移除 |
| [判定与解阻条件](qualification.json) | 计数版本的源码、构建、回归与适用边界 |

方法复核的原文与采纳范围见[Neon 回执](measurement-review.json)。
