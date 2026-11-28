# Q8 ARM64EC 冷着色器创建

在 B0 KMD 上比较同一 ARM64EC 插桩 UMD 的初始 VS/PS 快捷路径开关。第二轮只加入 3e133bf4ffc 已保留的缺失键处理。每轮包含 A/A/A、A/B/A、B/A/B 各八组，并验证暖缓存导入。CPU/温度/采样年龄与逐进程组件哈希留在实机回执。

| 回执 | 内容 |
|---|---|
| [构建](build.json) | 两个完整 ARM64EC DLL、签名、源码差异与 CPU 控制 |
| [源码复核](code-review.json) | key 范围、相同输入域、回退与适用阶段 |
| [实机结果](hardware-results.json) | 逐对值、功耗采样与历史组件边界 |
| [ETW 摘要](etw-summary.json) | 类别计数、丢失、每轮关键样本与原始 ETL |
| [验收](qualification.json) | 冷路径放弃依据与重开条件 |
| [受控重启](controlled-restart.json) | 每次启动身份、1074/12、Code 和许可 |
| [清理与恢复](cleanup.json) | 八项组件、永久许可、101 个包文件与私有 x86 ICD |

在已保留的 miss 处理中，开启快捷路径的总时间只在两种顺序各 3/8 对变快，最大回退超过 A/A/A 噪声地板。冷目录有可测的额外查找。该段是主机墙钟，包含调度与文件 API；历史四对的完整因果不可还原。暖缓存的初始 VS/PS 回用仍是默认关闭的实验项。未新增生产补丁。
