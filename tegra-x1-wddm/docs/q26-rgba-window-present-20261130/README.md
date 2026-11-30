# 普通RGBA窗口呈现修复

原生FTE有声音而窗口仍是桌面：内部GPU图像正确，但普通RGBA backbuffer未走typed/pitched资源，KMD窗口copy也缺格式转换。`1de7716`和`8fcde6a4`共同补齐；`bfed89c4`仅修负例测试边界。

[格式对照](format-qualified.json)及[12张截图的相同圆角范围](format-corner-mask-qualified.json)、[原生游戏输入及窗口验收](game-interaction-qualified.json)、[完整构建和CPU/四入口](source-build-validation.json)、[实际回退](restored-daily.json)、[收益范围](work-and-limits.json)。这是正确性修复，未证明FPS提升；原空白画面的FPS不能作性能基线。

按用户最新明确要求允许电池供电，回执保留实际供电状态；其余GPU许可、故障及组件检查未取消。旧呈现故障仍开放。正式选择和永久启动、两阶段临时任务/文件归档清理已完成：[日用选择](daily-selection.json)、[启用回执](activation.json)。GitHub/CI以当前外部队列发布回执为准。Q26性能及后续队列继续。
