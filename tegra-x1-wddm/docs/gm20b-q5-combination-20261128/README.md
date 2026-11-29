# Q5 已保留候选组合

源码的单个完整差异可往返 13 个原提交，回滚恢复原树对象。实机包包含已签名的首次回读 KMD、六个缓存实现、原硬件入口测试程序以及与既有 Windows CPU 回执逐一匹配的 56 个控制。Q4 的诊断 ICD 单独保存。生产组合以一次性许可在 boot 112637 完成 62 项 Windows CPU 控制和 10 项 GPU 功能验证。[判定与逐候选范围](qualification.json)

[组件及源码树身份](</Users/rujian/Documents/Codex/switch-gm20b-perf-evidence-20261127/followup-20261128/queue-q5/combination.json>) · [包内成员](</Users/rujian/Documents/Codex/switch-gm20b-perf-evidence-20261127/followup-20261128/queue-q5/combined-package.json>)

生产 KMD 下，x64 和 x86 各在 ETW 开、关状态完成 24 次 Vulkan 绘图。每次均核对 1,024 个像素及 128 字节保护区。开追踪的 48 次提交均匹配到同一 context/fence 的权威完成回读。逐包原件保存在回执所列路径。[目标构建与签名](build.json) · [真实进程和加载组件](stock-hardware-results.json) · [首次回读与 ETW](stock-etw-summary.json)

boot 112813 已恢复日用 KMD 和原八项系统组件，许可为一次性。生产私有 x86 ICD 按日用、候选、日用顺序完成三次绘图。游戏对照正在这一启动上运行。[功能门与引用计数](code-review.json) · [真实 x86 往返](</Users/rujian/Documents/Codex/switch-gm20b-perf-evidence-20261127/followup-20261128/queue-q5/stock-x86-b0-qualified.json>)
