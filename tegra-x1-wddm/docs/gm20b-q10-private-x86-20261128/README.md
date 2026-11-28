# Q10 私有 x86 D3D11 硬件绘图

Switch 在一次性许可 boot 110690 使用 I386 客户端、私有 x86 tgd3d 和 x86 NVK。夹具画入 4×4 整数目标，复制到 staging 后读回 16 个像素，均为 0x0227c35a。UMD adapter、内核 device 和内核 adapter 均正常关闭，进程退出码为 0。日用包的普通 32 位系统 D3D11 入口仍缺少 WOW 注册。本轮验收范围为私有 DDI 离屏绘图。

| 回执 | 内容 |
|---|---|
| [构建](build.json) | 三版测试程序、原版源文件映射和 I386 产物哈希 |
| [入口与判定](qualification.json) | WOW 注册及系统入口实测 |
| [实机结果](hardware-results.json) | 坐标、参考值、实际值、实载 DLL 路径和完整哈希 |
| [实机跟踪](etw-summary.json) | 199 条事件、目标进程 76 条、原始 ETL 与丢失计数 |
| [夹具复核](code-review.json) | 两次失败、真实 monitored fence 与 staging 资源标识的修正 |
| [受控重启](controlled-restart.json) | 四次许可转换、启动号与事件 |
| [恢复与清理](cleanup.json) | B0 的八项组件、101 个包文件、私有 ICD、loader 和测试目录 |

日用已恢复至 boot 110870、Code 0、oem53.inf 和永久许可。下一项在 x64 与 x86 上运行固定 FTEQW 回放。[工作队列](</Users/rujian/Documents/Codex/switch-gm20b-perf-evidence-20261127/followup-20261128/NEXT_QUEUE.md>)
