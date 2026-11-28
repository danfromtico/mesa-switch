# Q2 DWM 第二次 flush

在 B0 上分别启动 DWM、同步启动 Explorer 与 DWM，沿用历史 Explorer Home 操作和 1280×720 桌面。以 QPC 关联同进程、线程、序列的提交、两次 flush、PresentCb、完成序列与调度切换。历史采样属于当时的组件身份。

| 回执 | 内容 |
|---|---|
| [构建](build.json) | 采集工具与字节身份 |
| [实机结果](hardware-results.json) | 两个启动窗口与原始数据位置 |
| [ETW 摘要](etw-summary.json) | 类别计数、丢失、同次提交代表样本 |
| [桌面进程重启](controlled-restart.json) | 前后进程创建时间与系统启动标识 |
| [验收](qualification.json) | 置信范围与原事件归因限制 |
| [清理](cleanup.json) | 回到 B0 的核对与普通工具错误 |

没有得到历史序列 8 的逐字节相同工作量。历史等待对象仍未知。
