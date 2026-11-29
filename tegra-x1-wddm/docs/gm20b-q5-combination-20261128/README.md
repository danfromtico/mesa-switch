# Q5 生产组合与晋升建议

一次性启动 112637 完成 56 项原控制、6 项额外控制和 10 项 GPU 功能测试。两种 ABI 在 ETW 开、关状态下各完成 24 次串行绘图，开追踪的 48 个包均能关联到权威完成回读。[构建及组件](build.json) · [实机入口与输出](stock-hardware-results.json) · [首次回读](stock-etw-summary.json) · [引用、失败与回滚](code-review.json)

建议完整生产组合进入 Q11。Q4 同条件游戏的 x86 三组均达保留门槛；x64 仅通过游戏配对中位不劣化条件。保持 VS/PS 暖缓存显式开关；文件缓存收益限于明确缺失与预算内排序。[逐候选判定](qualification.json)

日用 KMD 启动 112813 时，原版、候选、原版的三个私有 x86 生产进程完成硬件绘图。再用匹配的游戏观测版本完成 2 次热身和 48 次正式回放，四组每帧改善中位为 2.41、2.81、3.59、2.81 ms，保留门槛为 3.84 ms。该组件暂不单独晋升。[逐对数据与原件](private-x86-game.json)

共 6 次受控重启。末次 boot 112993，GPU Code 0、oem53.inf、原八项组件、101 个包内文件、私有 ICD、加载器及日用永久许可均已核对。既有日用验收字段指向 KMD 二进制，原版具名硬件对照另行保留。后续晋升使用仓库开放故障门和 Q11 实屏验收。[重启](controlled-restart.json) · [清理与恢复](cleanup.json) · [原版对照](</Users/rujian/Documents/Codex/switch-gm20b-perf-evidence-20261127/followup-20261128/queue-q5/daily-reference-after-measure1-qualified.json>)
