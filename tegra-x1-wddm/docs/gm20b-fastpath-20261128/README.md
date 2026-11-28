# GM20B 性能实机记录索引

历史批次从 4b002d5313d 到 3e133bf4ffc 共 13 项本地提交。本目录与后续各轮索引共同保留验收依据，未完成事项由工作队列登记。

| 回执 | 用途 |
|---|---|
| [此前启动 107334](prior-boot-107334.json) | 保存此前的启动身份与证据边界 |
| [原离屏比较](offscreen-comparisons.json) | 日用与候选的绘图结果、既有颜色缺陷 |
| [Q1 颜色定性](../gm20b-q1-color-20261128/README.md) | 单样本附件、强制样本输入、GPU/CPU 双读回与 WARP |
| [Q2 桌面启动](../gm20b-q2-dwm-flush-20261128/README.md) | 同次提交与调度嵌套、置信范围、两轮清理 |
| [Q8 ARM64EC 冷着色器](../gm20b-q8-ec-shader-20261128/README.md) | 两套二进制的冷目录配对、磁盘查找成本与恢复 |
| [Q3 中断与恢复](../gm20b-q3-irq-20261128/README.md) | 路由计数、未响应事件、离线 ETL 及日用回滚 |
| [Q4 游戏与采集环境](../gm20b-q4-fte-20261128/README.md) | 不限帧核对、首跑、主机额度与 ABI 构建 |
| [Q9 Win32 缓存成功读取](../gm20b-q9-win32-hits-20261128/README.md) | 成功路径、两种测量顺序和收益范围 |
| [Q5 组件组合](../gm20b-q5-combination-20261128/README.md) | 单次源差异、可逆树对象、合并包与晋升缺口 |
| [Q7 描述符观察](../gm20b-q7-descriptors-20261128/README.md) | 历史字段缺口、完整观察 UMD 与分项测量夹具 |
| [Q10 私有 x86 绘图](../gm20b-q10-private-x86-20261128/README.md) | 真正的 DDI 绘图、16 像素读回、实际 DLL 与恢复 |

B0 组件与当前启动许可见[实机交接顶部](../TGD3D_COLD_BOOT_HANDOFF_20261113.md)。下一项及优先级见[工作队列](</Users/rujian/Documents/Codex/switch-gm20b-perf-evidence-20261127/followup-20261128/NEXT_QUEUE.md>)。
