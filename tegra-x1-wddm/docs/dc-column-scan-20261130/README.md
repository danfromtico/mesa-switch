# DC 列扫描候选（2026-11-30）

这是本地进行中的候选，不是新的日用基线。正式持续目标覆盖实机验收、合入 `origin/tgd3d-vulkan`、发布与晋升。

2026-12-01 的本地复核补齐了 boot129968 的实际创建证据：同一 DWM 进程的三次完整 primary 创建均明确请求 `NONPREROTATED`、720×1280、模式90°，均返回成功；分配句柄为 `0x40001500/1580/1600`，两次 SetDisplayMode 均成功选择第一块。该轮已经协商 WDDM2.0，所以仅开放现代 DDI 没有改变这三块表面的存储选择。此链路属于显式 DXGI primary，不能再把标准 shared-primary 的尺寸限制直接当作它采用逐行存储的根因。ETL 记录丢失3个缓冲区，不能据此排除未保留的请求。原始哈希、完整调用链及限制见 [primary 选择证据](primary-selection-129968.json)。

当前用户要求系统 DWM 先只暴露 DDI10，普通应用保留现代 DDI；boot137403 已完成这一有限切换，KMD仍为原件5adf。列扫描与WebGL稳定性均未因此验收。后续本地工作沿 DWM 交换链创建和合法横向 primary 路径继续；跨布局 DirectFlip 还涉及 `SharedPrimaryTransition` 与私有格式契约，不能只放宽一个返回值，也不能改写 `NONPREROTATED` 或已存在表面的布局。


已接通显式横向 primary 分配描述、legacy/MPO 到 DC 的方向转换和四向 fetch。标准 GDI primary 保留原生逐行布局，明确请求的 Rotate 复制保留；VidPN 模式角度不重新解释旧 backing。布局/显隐变化走 VBlank，同布局地址变更才允许 HBlank。完整活动布局与内部提交回执共同决定完成，不把新 PresentId 覆写成旧请求的完成。

完整 ARM64 KMD 与 WDK 控制已构建；全帧四向取址、32 组立即布局/显隐变化、Windows DDI 显隐/隐藏重绑/模式退休/POST 恢复及同址并发回归在 CPU 模型通过。范围与冻结源码清单见 local-validation.json。v4 完整重构建和三个 WDK 夹具的本地 ARM64 CPU 执行均通过，源码冻结未变化。

同步模式/立即请求超时后会在同一序列化下把 armed fetch 改回仍存活的旧绑定，并等待实际恢复；恢复超时不报告成功，保留 Pending。新增 v2 只读快照直接保留提交时的存储描述、MPO 请求方向和内部提交序号，v1 仍兼容。完全失去控制器/同步能力时的 OS 驻留行为尚无实机证据；不把保留元数据当作额外驻留引用。当前准备候选包与恢复清单，之后自主协调实机窗口。普通 DWM 是否实际产生横向存储尚未观察；不能用模型替代。历史切向重启已在 open-faults.json 单列，根因未知，相关晋升保持阻止。

实现参照是已有历史四向布局审计；没有回滚旧提交或带入其它候选。以权威 current-baseline/current-connection 和主会话明确交窗为设备操作前提，旧提交与旧 IP 不作为恢复目标。

首个候选698dc26e4c01已在一次性许可boot127152运行。普通桌面逻辑90/270/0/180及返回90均成功，读回仍为720×1280、pitch2880、identity MPO主平面；这不是列扫描验收，不能晋升。原始逐次寄存器/同址绑定、模式调用日志及启动ETL保存在独立证据目录switch-dc-column-evidence-20261130/trial；尾部只有计划1074和新boot，无新增异常重启记录。

后续差异补齐WDDM2.2+的DxgkDdiGetMultiPlaneOverlayCaps：只声明包含DWM主平面的一个RGB输入、四向旋转且不支持IndependentFlip；公开驱动caps与现有UMD单平面caps一致。该入口按微软WDDM2.2规则由KMD提供（https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmddi/nc-d3dkmddi-dxgkddi_getmultiplaneoverlaycaps）。布局、精确矩形、allocation所有权和活动锁存检查仍由原有check/address路径执行。它是基于缺失协商入口的下一项候选，不代表DWM已选择横向存储，须另存新实机回执。

a11e58b/362929的下一次一次性启动未通过：boot127335持续Code43，没有原生DWM加载证明；门控、硬件和面板启动记录均为0。该现象尚无可归因的Windows后续初始化返回证据，不从PNP安装事件或网络超时推断原因。已登记DC-CAPS-CODE43-127335，停止方向/绘图验收，关闭候选许可后按最新权威基线恢复；详见attempt-a11-code43.json。两个候选均未上传或晋升，历史方向重启故障也未销案。

后续候选412c在boot127987进入Code 0。d4a4在boot128079进入Code 0，启动跟踪确认同一适配器的驱动返回DirectFlip和MPO，DWM实际创建WDDM 2.0设备。Session 1公开查询的两项能力随后都为0。稳定桌面的活动DC仍为720×1280、pitch 2880、逐行扫描，两个候选均未通过列扫描验收。日用恢复至boot128168，Windows记录了计划重启。

匹配现场的Windows 10.0.22621.2792内核和VidMm映像显示，VidMm比较标记为DirectFlip的显存段总大小与200 MiB默认门槛，现场无注册表覆盖。此前分配的是16 MiB连续扫描段。当前代码尝试预留完整的、实际可扫描的200 MiB，内存预留失败时保留16 MiB逐行路径，并让显存段和适配器一致报告能力。完整段继续纳入现有512 MiB总预算，普通分配可用312 MiB。本地模型覆盖了两档预留和失败路径。

59cda 的一次性实机启动记录了计划重启，随后出现 boot 128633、128647 和事件 41、6008。后一次启动停在许可检查，GPU 为 Code 43。后来取回的系统跟踪显示，首轮启动实际获得 200 MiB 扫描段。Windows 提交了六个 MPO3 PresentId，VBlank 回报的是物理地址，五次适配器重置入口的已提交与已完成渲染栅栏相等。首轮仍缺同帧 DC 寄存器和实屏记录。异常已登记为 DC-SCANOUT-STARTUP-RESTART-128633。日用恢复到 boot 128748，实际 KMD、桌面组件及 720×1280、pitch 2880 的逐行扫描已核对。详见[启动记录](attempt-59cda-restart.json)。

73f3 修正了启用普通 CRTC VBlank 时的 MPO 完成编号上报，在本机模型中复现了旧对象的失败。boot 129206 实际加载了新 KMD 和 ARM64X 桌面驱动，Windows 公开的 DirectFlip、MPO 均为 1。DWM 持续重建设备，活动寄存器显示 Window A 关闭、步幅 2880。五秒无丢事件的记录中，DWM 先标记设备错误，用户态驱动随后报告移除，共 11 次。已登记 DC-MPO-DWM-RECREATE-129206，日用组合于 boot 129302 恢复。实屏列扫描与性能收益仍待验收。[128633 系统跟踪](boot-128633-system-trace.json) · [129206 实机记录](attempt-73f3-device-removal.json)

boot 129206 的系统跟踪保留了 13 次完整的 DWM 单平面同步呈现，均在 Windows 标记设备错误后返回设备移除。匹配的原生 D3D11 转换函数会保留输出缓冲中原有的 `ColorKey` 尾字。在 CPU 模型上把转换结果交给真实驱动入口，旧实现拒绝了 12 个合法不透明输入中的 8 个。修复后 12 个均进入模拟回调，60 个不支持的输入仍被拒绝。尾字在该次实机调用中的实际值未知，相关故障继续开放。[实机调用与模型回执](opaque-plane-runtime.json)
