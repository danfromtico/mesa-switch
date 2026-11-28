# Q4 LibreQuake Lite 实机回放

固定负载为 FTEQW 的 lq_e0m1 回放，640×360 可见窗口。日用 B0 的首个 x64 进程报告 508 帧、29.5 秒、17.2 FPS。首跑逐帧采集提前结束，未纳入比较。x86 与正式配对以逐次实机回执为准。[队列](</Users/rujian/Documents/Codex/switch-gm20b-perf-evidence-20261127/followup-20261128/NEXT_QUEUE.md>)

| 记录 | 内容 |
|---|---|
| [限帧核对](pacing.json) | 游戏、DXVK、生效的 NVK 呈现路径和独立测试构建 |
| [Neon 方法复核](measurement-review.json) | 原文与逐条核对 |
| [采集进程的提交额度](collector-pressure.json) | 低内存状态、实际进程身份、读数范围 |
| [六个完整构建](build.json) | 两个诊断源码身份、三种 ABI 和完整签名哈希 |
| [当前实机验收范围](qualification.json) | 首跑、删失、零正式配对及解除阻塞条件 |

提交额度已恢复，最近两次原生读数均超过 5.27 GB。boot 110483 保持，四条资源耗尽事件已经取回。两条 FTE 专用加载规则已原样撤销，日用八项组件、101 个包文件与永久许可再次通过核验。[恢复回执](cleanup.json)
