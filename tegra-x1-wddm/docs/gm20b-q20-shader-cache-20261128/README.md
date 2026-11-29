# Q20 · tgd3d 着色器源码缓存

本地主线提交 `2f1dd571f70fba79a15b2d2f0f70d50c80904011`。完整反射记录和着色器二进制均校验通过后，VS、GS、PS、HS、DS、CS 可跳过 DXBC 前端。命中保留设备自己的计算布局。无法表示的流输出与无效记录走原编译路径。`TGD3D_GRAPHICS_SHADER_SHORTCUT=0` 可关闭快路径。[源码、三 ABI 哈希及补丁](build.json)

Switch 的启动 114419 使用一次性许可，固定 CPU 1497.6 MHz / 1120 mV、GPU 460.8 MHz / 800 mV。新增两轮运行 26/26 个进程并完成输出和退出检查。两轮的 196 次原生样本均读到这对频率，温度 42–43 °C。第二轮有一个 239 ms 的 x86 暖进程落在两个采样点之间，两端另有原生电源状态读取。早先一次未完成的记录出现一个 GPU 计数刻度差，保留原始读数。[频率与温度](fixed-frequencies.json) · [中断记录](review-interruptions.json)

两轮暖命中 54/54，按 VS、GS、PS、HS、DS、CS 分别为 8、12、16、6、6、6；首轮等效样例另有 27/27。每次成功命中都实际跳过前端。两轮中每个客户端负载的暖前端分别少用 ARM64 11.77 / 12.09 ms、x64 8.67 / 8.27 ms、x86 6.18 / 7.45 ms。EC 原生客户端另行验证其实际库、绘图和正常退出。[ETW 与逐项计数](etw-summary.json) · [组件和像素回执](hardware-results.json)

两轮中的 38 次冷查找中位 0.135 ms。每进程首次查找中位 0.155 ms、最大 0.461 ms，后续 32 次中位 0.133 ms。默认开启相对关闭的整进程冷启动差值依次为 ARM64 −5.95 / +6.41 ms、x64 −8.86 / +12.82 ms、x86 −1.62 / −41.36 ms。ARM64 的着色器总时间在这两轮增加 1.37 / 38.13 ms，先前两组方向相反。系统盘确有 I/O，两轮能读取的 SearchIndexer 在 26 个窗口内均未增加读写字节。冷启动波动的来源未确定，游戏 FPS 未测。[含磁盘活动的逐次对照](</Users/rujian/Documents/Codex/switch-gm20b-perf-evidence-20261127/followup-20261128/queue-q20/repeat-with-storage.json>)

日用 B0 已恢复到启动 114595，Code 0、oem53.inf、永久许可、原 8 项组件及 101 个文件均吻合。频率已回到原手持动态策略，Q20 临时任务、ETW 和目录已清理。下一项按队列整体合入 Q24，包括 D3D9 原地状态修改的标脏修复。[验收](qualification.json) · [受控重启](controlled-restart.json) · [恢复与清理](cleanup.json) · [当前队列](</Users/rujian/Documents/Codex/switch-gm20b-perf-evidence-20261127/followup-20261128/NEXT_QUEUE.md>)
