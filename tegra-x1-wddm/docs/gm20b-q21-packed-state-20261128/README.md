> 更新：Q21 后续组也已验收，准入与放弃范围见 [深度／模板及单附件混合](../gm20b-q21-additional-state-20261128/README.md)。以下保留原光栅轮次记录。

# Q21 批量状态入口

光栅组已实机验收：`0b8871d0237` 实现设备协商、48 字节快照校验和七项直接更新；`8aca1834e91` 补齐 NVK 公共 command buffer 录制状态。十四个实际客户端检查通过，其中四个验证 Begin/End/提交/fence/Reset，十个为五种绘图场景开关对照。开启侧 17 次更新调用 17 次，关闭侧同样更新调用 119 次，像素和退出相符。FPS 未测。[光栅验收](raster-qualification.json) · [实际计数](raster-hardware.json)

首个通用状态复制候选在 CPU 控制中退化，已替换且未部署。第二版真实绘图虽正确，但全部回退，因为 NVK 尚未维护公共 RECORDING 状态；该次不能算提速验收。第三版使用现有 begin/end helper 修复，并通过真实生命周期与快调用验证。[修复复核](lifecycle-review.json)

三种完整 NVK 与 tgd3d 产物的身份、CPU 契约、旧 ICD fallback、固定频点接收方微测、失败原件和 B0 恢复均在验收 JSON 中索引。前端没有修改时复用其已通过构建和契约；实际加载 ARM64/ARM64EC/x86 与 x64 客户端的 ARM64EC 路径均按完整哈希核对。Forwarder 不登记为完整 ARM64X。[恢复清理](raster-cleanup.json) · [补丁与撤销](raster-patches.json)

Q21 整项仍在进行：depth/stencil、blend 已完成一次三 ABI CPU 原型对照，尚待各自生产实现/放弃结论，随后继续 Q22a → Q22b → Q23a → Q23b。当前没有改变日用基线，也没有推送候选。[唯一工作队列](</Users/rujian/Documents/Codex/switch-gm20b-perf-evidence-20261127/followup-20261128/NEXT_QUEUE.md>)
