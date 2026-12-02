# GM20B 性能实机记录索引

## 当前日用与后续各轮（2026-11-29）

当前日用源码为 `8a1b363cb564f9e2da301d32644a1df4c60c02b1`，boot120366、Code0、永久许可且无一次许可。B0是历史对照。组件完整哈希、各轮构建/CPU/实机/清理回执与范围见[当前索引](current-round-index.json)及[正式选择](../graphics-baseline.json)。五个NVK私有入口、Audio11、Wi-Fi0.5.8.0、电池15和托盘603保持；实机工具已清理，窗口已归还。

| 条目 | 对应记录 |
|---|---|
| Q20 着色器源码缓存 | [构建、冷暖与阶段验收](../gm20b-q20-shader-cache-20261128/README.md) |
| Q24 状态与扫描去重 | [含D3D9修复的完整记录](../gm20b-q24-state-20261128/README.md) |
| Q21 状态批量入口 | [光栅](../gm20b-q21-packed-state-20261128/README.md)、[深度/混合准入](../gm20b-q21-additional-state-20261128/README.md) |
| Q22a 程序共享 | [验收](../q22a-program-intern-baseline-20261129/qualification.json)、[晋升](../q22a-program-intern-baseline-20261129/activation.json) |
| Q22b 导入去中转 | [验收](../q22b-native-import-baseline-20261129/qualification.json)、[晋升](../q22b-native-import-baseline-20261129/activation.json) |
| Q23a 状态预编码 | [光栅](../q23a-raster-template-baseline-20261129/qualification.json)、[深度/混合](../q23a-state-templates-baseline-20261129/qualification.json)、[逐组结论](../q23a-state-templates-baseline-20261129/group-decisions.json) |
| Q23b 现有读序号去重 | [源码与控制结论](../q23b-read-serial-assessment-20261129/decision.json)；未新增生产补丁 |
| Q18 侧分支隔离 | [三个HEAD、patch-id与代码核对](q7-branch-isolation-20261129.json)；被否决源码只留本地 |

ARM64与ARM64EC实现分别登记，x64客户端加载ARM64EC兼容槽，x86沿已验收私有入口；现有ARM64X入口是转发器。Q23减少重复工作与实际FPS收益分开表述，未测FPS不写成提速。Q16/Q19/Q11保持暂停；[交付一致性](delivery-status-20261129.json)记录Q12的冻结原文、当前入口/清单和新增补丁校验。整个工作队列尚未结束。用户最新目标另扩展Q25–Q30，继续Q1–Q19补缺与tgd3d/DXVK/Zink三条独立游戏路径；旧批次结束不代表扩展目标完成。以下原始批次索引保留。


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
