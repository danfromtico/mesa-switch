# 动态缓冲区 backing 复用

GPU完成后，同一资源可复用自己的旧分配；每资源最多32块，每设备最多64块/8MiB。保留完成、引用、隔离、WFI和恢复。

[测试和实测决定](decision.json)、[四组游戏对比](game-comparison.json)、[各ABI构建与CPU控制](source-build-validation.json)、[实际回退](restored-daily.json)。收益只适用于已测FTE原生D3D11场景。

永久启动、清理与GitHub发布须另有回执；Q26及后续目标继续。
