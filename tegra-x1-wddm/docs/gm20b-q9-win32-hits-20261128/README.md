# Q9 Win32 缓存成功读取

普通命中首次打开成功，补丁没有增加此时执行的文件操作。此前成功读取的波动保留为控制数据。权限降级读取仍须检查第一次打开的错误并尝试只读打开。软件无法从现有回执还原逐键页驻留或线程调度。缺失键与预算内枚举的适用范围见[判定回执](qualification.json)。

| 回执 | 内容 |
|---|---|
| [成功路径](</Users/rujian/Documents/Codex/switch-gm20b-perf-evidence-20261127/followup-20261128/queue-q9/control-flow.json>) | 前后三种 ABI 的源码身份、相同代码段的 SHA-256 |
| [逐对计时](</Users/rujian/Documents/Codex/switch-gm20b-perf-evidence-20261127/followup-20261128/queue-q9/paired-by-order.json>) | 原始 QPC、反序、差值、p95、极值与各 ABI DLL |
| [报告补注](</Users/rujian/Documents/Codex/switch-gm20b-perf-evidence-20261127/followup-20261128/queue-q9/report-correction.json>) | 冻结正文及 Q8 补注的字节保全 |
