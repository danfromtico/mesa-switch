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

boot 110870 的 12 个未绑定 Windows 控制均有原版程序返回 0 的回执。ARM64EC 两版测试的代码段和只读数据段相同。首次 A 失败没有子进程错误行。随后 B 在把真实 120 Hz 唤醒当作恒定间隔的第 188 行失败。反序复测四次原版均通过。测时夹具在未额外延迟的第 10 拍记录 18.426 ms，超过 14.583 ms 分类阈值。三次主动延迟均按实际间隔分类。游戏尚待配对。[计时控制原始数据与判定](pacing-control.json)

一次性 boot 111046 的首个 x64 进程选中了旧 EC 实现，已排除。限定 FTE 自身的搜索目录后，x64 与 x86 各完成 508 帧回放、513 次可见呈现、零备用计时。x64 的 1,069 条 ETW 丢失已计入，x86 扩容后零丢失。内核记录核实三个 x86 DLL，并关联 1,773 个 render packet，其中 440 个经历抢占。原始数据按整进程范围保留。下一套对照和候选增加每次呈现的 fence、GDI 与 DwmFlush 时间戳。[两 ABI 回执](pilots-111046.json) [排除的 x64 进程](ec-forwarder-pilot.json)

逐帧构建前已恢复日用 boot 111225、Code 0、oem53.inf 与永久许可，原 loader 配置、八项组件和 101 个文件均匹配。[预跑恢复](pilot-restoration.json)

对照和候选的逐帧观测版均已完整构建 ARM64、ARM64EC、I386。12 个配套 CPU 控制的各节逐字节比较仅有 .buildid 不同，已沿用上一次 Windows 回执。[六个目标和产物哈希](per-frame-build.json) [源码与边界复核](frame-observer-review.json)

boot 111402 的 ARM64、x64、ARM64EC 三个系统客户端均通过硬件三角形读回。FTE 的 x64 与 x86 分别取得 513 条完整呈现时间、零 ETW 丢失和两张内容不同的客户端图像。帧率保留为预跑观测。x86 日志中的版本前缀已按实际格式核验。[逐帧预跑与三个 GPU 入口](frame-pilots-111402.json)

x64 的已验收 EC 源码与仓库基点的 NVK 生产输入一致。私有 x86 日用文件 cc343903… 来自 70f0e724 的应用分支，与 4b002d53 在绘图、队列和 GDI 呈现上存在实际差异。已将第一个 x86 仓库基点启动单列，并从日用源码构建配套观测版。[源码与二进制登记](daily-source-lineage.json)

旧应用分支的 I386 观测版已完成全目标构建并签名。逐行拷贝、StretchBlt、GPU fence、GdiFlush、DwmFlush 和错误返回均保留。[日用 x86 来源构建](daily-x86-observer-build.json)
