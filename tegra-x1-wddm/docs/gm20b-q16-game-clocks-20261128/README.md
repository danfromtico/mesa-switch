# Q16 游戏跨启动与整段时钟

复验 LibreQuake Lite v0.09-beta 的不限帧 FTEQW 回放，按独立 Windows 启动比较 x86、x64。原动态策略下使用同一个 QPC 时基每约 250 ms 读一次 CPU/GPU 频率、电压和温度，并保存硬件采样年龄。Q4 的旧帧差保留，Q5 晋升建议待本轮实测。当前进程与启动记录见工作队列。[构建与输入](build.json) · [当前队列](</Users/rujian/Documents/Codex/switch-gm20b-perf-evidence-20261127/followup-20261128/NEXT_QUEUE.md>)

当前状态：用户已暂停 Q16 跨启动统计。此前预跑出现 x64 FTE/DXVK 用户进程异常，已取证并恢复 B0；没有新的固定频点游戏收益结论。历史 Q4 的逐帧差值不作为普遍 FPS 或基线晋升结论。
