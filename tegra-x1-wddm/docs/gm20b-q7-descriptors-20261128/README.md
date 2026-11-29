# Q7 描述符分配和私有入口

同一 Switch 上分开测了两项改动。缩短 NVK 不可变采样器初始化的遍历边界，纹理 SRV 的分配在四组八对中每组均改善 8/8，中位少 3.31–3.79 µs，最坏回退为零，MAD 0.846 µs。保留这个具名 CPU 分项。整个 draw 和游戏 FPS 各有自己的验收范围。[观测基线](descriptor-measurement.json) · [简单补丁](layout-qualification.json)

私有特化入口在保留该遍历优化后独立比较，192 个计时进程完成 6,144 次带像素读回的 draw，有 1,488 次稳态 draw 走过私有入口。纹理单独变化的描述符阶段四组仅两组达标，CB 与纹理同时变化时零组达标。放弃此私有实验。CPU 计时包括线程抢占；没有从提交量或 host 时间推算 FPS。[逐对判定与重开条件](qualification.json) · [ETW](etw-summary.json)

三种 NVK ABI 和三种生产 UMD 已完整构建。原生 ARM64、x64、ARM64EC、私有 I386 客户端验证实际 ICD、16/16 GPU 像素、保护区、正常退出；新接口另验证拒绝未知版本、短结构、错误布局和容量满后的公开路径返回。核对两个 SRV 回退及空图像读回。原始采集异常及修正均留存。[目标构建](build.json) · [实机功能](hardware-results.json) · [采集异常](review-interruptions.json)

末次 boot 113360，原 B0、Code 0、oem53.inf、八项组件和 101 个包内文件、私有 ICD、加载器与永久许可已恢复。下一项为 Q11。[受控启动](controlled-restart.json) · [恢复与清理](cleanup.json)
