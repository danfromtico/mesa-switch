# Q21 深度／模板与单附件混合

源码 `95a30ced9672497507ecabbe2d4a2722e9ad68c3` 已完整构建 ARM64、ARM64EC、x86 的 tgd3d/NVK，Windows 前端、接收方及 meta 控制全部通过。两个 72 字节快照在修改状态前验证版本、长度、组、设备、录制状态和字段。独立查询保留原 raster v1 协议。[构建身份](build.json) · [接收方契约](receiver-windows.json) · [源码复核](code-review.json)

只保留有证据的范围：depth/stencil 在 ARM64 和 ARM64EC 使用一次批量入口，x86 保留原九调用；blend 仅在 ARM64EC 且恰好一个颜色附件时批量更新。其余架构、零附件与 MRT 保留原数组入口。x86 depth 原型两种顺序方向混合；通用 blend 在 ARM64/x86 的全部样例退化、EC 的 MRT 退化，故不扩大准入。纳入范围的原型 CPU 数值见上一轮分组记录；它们不是生产整 draw 或 FPS 结论。

B0 三客户端各 14 项像素基准通过；旧 ICD boot 115995 五客户端验证新组回退及 raster v1 保留；匹配新 ICD boot 116171 的十个开关客户端全部通过。深度比较、只读深度／模板、正反面模板、掩码与 reference、alpha/factor/write-mask 混合、整数 XOR、多附件及 ClearState 均有真实读回、模块完整哈希和正常退出。[B0 参考](baseline-reference.json) · [旧 ICD](old-icd.json) · [新配对](paired-hardware.json)

同条件功能负载中，每个 64 位客户端的 22 次 depth 更新由 198 次入口变为 22 次。x64 与 ARM64EC 每客户端的 16 次 blend 更新由 98 次入口变为 21 次：15 次单附件快入口加一次 MRT 原六调用。ARM64 blend 与 x86 两组保留原调用数。像素相符，ETW 零无效、零丢失；FPS 未测。[分项验收与边界](qualification.json)

B0 已恢复到 boot 116348，Code 0、oem53.inf、永久许可、原八项/101 文件、private x86、loader 与日用动态频率核对通过。454 个试验文件完整归档，三个自有任务和暂存目录已清退。[恢复与清理](cleanup.json) · [独立补丁及反向校验](patches.json)

Q21 三组已有明确结论，下一项 Q22a：仅在同 device、生命周期重叠且完整语义相同时共享 program。Q22b、Q23a/b 仍待实施，Q16/Q19/Q11 继续暂停。日用 GPU 基线未改变。
