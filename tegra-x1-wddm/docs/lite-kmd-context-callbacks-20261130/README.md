# Lite KMD 上下文初始化与回调表兼容

适配器从 `AddDevice` 发布起持有同一把上下文锁和三个链表头。启动和清理重试复用这组对象。回调表按 WDK 26100 的字段边界复制，WDDM 2.4 至 2.6 各自保留版本支持的完整字段。ARM64 上必需前缀为 384 字节，完整表为 480 字节。

两项修复分别从前序发布点构建并执行 CPU 回归。在最新日用基线上重新构建后，合并 KMD 与回归程序的字节均与初次合并构建一致。Windows 原生回归在 Lite 上退出 0。短表、缺失必需回调和生命周期边界的实测见[构建与测试记录](source-build.json)。

Switch Lite 在一次性许可下运行合并 KMD，完成 ARM64 硬件绘图，随后实际回滚到 `07c0a6adb840`。恢复启动记录为 124892。第二次一次性启动 125161 覆盖 ARM64、ARM64EC、x64 与私有 x86，四个客户端均完成硬件图像读回并正常退出。[实机验收](qualification.json)

选定运行时为 `5c5842f20745e3995d96ca5180b9fbe4e08e5178`。永久启动 125246 的 GPU 问题代码为 0。Windows 枚举的 KMD 为 `C:\Windows\System32\drivers\tegragpurender.sys`，SHA-256 为 `31a0a7ca842d3b28f6fbbb1726b7027d58feead6047dbc5228ef11aaa95645a3`。本轮 7 次驱动流程重启均已关联受控请求。关闭许可时另有 1 次人工 Windows 重启，两次启动及其 1074 请求均有记录。网络中断原因待定。[人工重启记录](operator-restart.json)原有用户态组件、私有入口和外设按交接组合核对。[日用启用与清理](activation.json)
