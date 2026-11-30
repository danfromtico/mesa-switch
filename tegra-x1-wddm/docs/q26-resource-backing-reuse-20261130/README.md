# 动态缓冲区 backing 复用

GPU完成后，同一资源可复用自己的旧分配；每资源最多32块，每设备最多64块/8MiB。保留完成、引用、隔离、WFI和恢复。

[测试和实测决定](decision.json)、[四组游戏对比](game-comparison.json)、[各ABI构建与CPU控制](source-build-validation.json)、[实际回退](restored-daily.json)。收益只适用于已测FTE原生D3D11场景。

正式选择和永久启动、本轮临时任务/文件归档清理已完成：[日用选择](daily-selection.json)、[启用回执](activation.json)。GitHub/CI以当前外部队列发布回执为准。Q26及后续目标继续。

同一 LibreQuake Lite v0.09-beta / FTEQW 原生 D3D11 回放（508帧、640×360），CPU/GPU/RAM 实际固定为1497.6/460.8/1600MHz，VSync及限帧关闭。两段交错复测的关闭值为26.5、25.5、25.9、27.6 FPS；开启为46.4、51.8、52.3、52.3 FPS，中位26.2→52.05，约+98.66%。两段ETW均零丢失。只对该游戏场景作FPS声明。

首轮开启项有一次21.8FPS并伴随约244MB磁盘读取，来源未明，原记录保留；P95在四对复测中改善，P99并非每对都更好。专用GPU数据测试的568→312次分配、256次复用及4MiB峰值属于该夹具，不能当作FTE的分配总数。[补充原始证据](additional-evidence.json)。
