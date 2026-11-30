# DWM账户持久缓存修复

运行源码`5feeedc4d58a`，在8a1已验收优化之上增加缺失profile时的按SID私有目录配置，保留原有缓存键、binary校验及GPU生命周期。诊断提交`abe4a235`仅记录初始化；失败的SYSTEM profile回退`fb4c1680`未纳入历史。

[实机闭环](persistence-qualified.json)：受控缺失1项后成功写入80B头和1670B原生payload并完成rename，后一DWM进程读取同一key/文件并成功导入。缺失轮44hit/1miss，后续45hit/0miss。无游戏FPS或启动毫秒收益声明。

[完整构建与Windows契约](source-build-validation.json)、[本次启动四客户端](raw-hardware.json)、[五私有入口](entries-qualified.json)、[组件和新增配置实际回退](account-rollback-qualified.json)、[权限边界](account-reprovision-qualified.json)与[正式资格](qualification.json)分别登记。既有全部父目录和SYSTEM profile权限不变。

[部署与撤销方法](../SHADER_CACHE_ACCOUNTS.md)。已完成设备Accept及永久启动122138、完整组件/五入口/私有缓存配置/外设核对与临时任务清理：[日用选择](daily-selection.json)、[启用回执](activation.json)。GitHub推送及CI由外部队列继续记录。Q32之后继续同一NEXT_QUEUE的Q25，不宣告扩展目标完成。
