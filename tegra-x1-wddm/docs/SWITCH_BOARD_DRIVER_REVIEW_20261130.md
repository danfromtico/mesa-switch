# 四机型驱动与供电接入复核

本轮沿用发布点 `3bd9dcba12c28d1b3a113367525bcea20e2c2c91` 和已选 Lite 运行时 `5c5842f20745`，对照 OLED 进度包、DanilKhmyrov/windows-switch 的 `832d090687f49d6ca1ca7ec6861f096e35089b58`、固定版本的 Switchroot 与 Hekate。候选保存在三个独立本地工作树。本文的构建和模型回归在主机完成，各机型的新候选仍待实机验收。[前一轮机型准备](SWITCH_BOARD_READINESS_20261130.md) · [现有 Lite 验收](lite-kmd-context-callbacks-20261130/README.md)

## 本轮实现

- KMD 在认领 B01 电源前校验返回地址为 `0x31` 或 `0x33`，其他地址在 CLAIM_RAIL 前退出。现有 MAX77812 后端只接受这两个地址，初代 MAX77621 的 `0x1c` 有独立的寄存器和使能方式。回归覆盖两个合法地址、六种错误返回及关闭清理。[平台预检](../windows/platform_io.c) · [平台回归](../tests/test_platform_windows.c)
- 面板接管记录 Display A 活动窗口的可见性，并据此初始化 `SourceVisible` 和已显示表面。主机模型覆盖 assembly bank 与 active bank 可见性不同的交接，以及现有可见 POST 的取得和归还。[显示控制器](../platform/t214_dc.c) · [面板初始化](../windows/panel.c) · [控制回归](../tests/test_dc_portrait.c)
- 构建脚本接通 `--render --native-test-version N`，复用既有原生提交及许可入口，同时写入匹配的 INF 版本与 SYS 哈希身份。显示版的 16 个构建产物与修改脚本前逐个相同。纯渲染包使用现有默认 729600 kHz 构建配置，运行时仍须通过供电、校准和启动检查。其 INF 为 ComputeAccelerator，适用于只分配渲染资源的准备配置。[构建入口](../tools/build.py) · [运行时启动入口](../windows/render_miniport.c)
- windows-switch 的 SwBatt 候选修复了 README 中原始 M1 代码 `0x10` 在关停恢复时被拒绝的问题。M1 关闭时允许恢复低代码，开启 M1 前校验现有电压仍在原有活动范围内。检查和写入使用同一 I2C5 所有权。SwBatt 和 Swhid 等待共享事件超时后退出，只有成功取得事件的调用方才释放。两驱动均构建为 ARM64 SYS，并完成生产请求代码的故障注入模型。此修改针对该供电桥接实现。[上游故障记录与原实现](https://github.com/DanilKhmyrov/windows-switch/blob/832d090687f49d6ca1ca7ec6861f096e35089b58/README.md#gpu) · [SwBatt](https://github.com/DanilKhmyrov/windows-switch/blob/832d090687f49d6ca1ca7ec6861f096e35089b58/drivers/swbatt/swbatt.c)
- WinX 的 `SWITCH_IOWA_GPU` 在正确的 Hekate/Iowa 配置下发布 12 个 B01 渲染资源和 GSI 189、190。实际 AML 在十组模拟芯片/板型输入中正确判断存在性。独立 EFI 工具增加 `-pmic`，初代读取 MAX77621 状态和 MAX77620 GPIO6，B01 根据 ODM28 相位读取对应 MAX77812。I2C5 已初始化状态及读取失败有本地控制。四款 BL33 与 EFI 均构建，Lite 原始 DSDT 与前轮逐字节一致。

## OLED 包差异的处理

按统一换行比较，进度包的 KMD 与发布点共有 61 个文件差异。`platform/t214_power.c` 和 `windows/platform_io.c` 在该发布点与 OLED 包相同。SwBatt 设备识别、旧查询格式和重连处理已在主线，其回归保留了与 SwitchFan 的区别。[SwBatt 兼容控制](../tests/test_platform_windows.c)

| 差异 | 结论及现有路径 |
| --- | --- |
| 重启后的 IoStatus、回滚和 Channel 绑定 | `TgGpuRestartBackendEx` 已在启动后检查 IoStatus、失败时清理，并在新启动前清空 Channel。ISR 武装成功后才启动 worker。复用主线。 |
| 故障 epoch、BAR1 完成值和通知 | 主线保持故障归属、同步通知及失败返回。旧包的 CPU 镜像替代、更新 epoch 后退役、未同步直接通知尚无同次状态证据，仍需 OLED 的完整故障记录。 |
| 重启失败返回成功、BUSY/RETRY 后不请求恢复 | 成功返回会掩盖未恢复硬件或丢失已承诺的 fence。主线保留既有恢复责任。 |
| 缺失 MMIO 与第三中断的合成 | 本轮从固件提供有来源的 GPU0。Windows 资源解析继续使用实际分配的范围和中断。 |
| 面板可见性与额外 child indication | 已采用活动窗口可见性。主线成功启动后发布 child，既有查询独立于 DC 当前所有权。额外通知缺少同次启动需求证据。 |
| VidPN 的 release_path | 原实现各条已取得 path 的正常及失败出口都有释放，且会传回释放错误。借用的 topology handle 无需额外释放。 |
| 2 GiB aperture 和 RAMFC 高字 | 容量调整是作者试验值。主线私有命令块限于 4 GiB 以下，并显式拒绝更高地址；高字在当前有效域中为零。 |
| RGBA 转换、payload 拷贝、轮询和计时 | 保留已验收主线的呈现、拷贝优化及 ETW 计时。旧 OLED 包缺少相应近期实现。 |
| ArmStart、独立日志和关闭 DVFS 开关 | 继续使用主线许可与诊断入口。SwBatt 的 mode 0 已提供固定时钟策略。 |
| Windows 主机跳过测试与纯渲染原生版本 | 保留完整本地测试；纯渲染原生版本已接通，并完成目标构建。 |

Windows 的映射回调使用分配给适配器的已翻译资源。重启回调的成功返回代表该调用已成功完成，因此本轮保留实际失败状态。[内存映射契约](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/dispmprt/nc-dispmprt-dxgkcb_map_memory) · [重启契约](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmddi/nc-d3dkmddi-dxgkddi_restartfromtimeout)

## 初代与 B01 的接入边界

初代设备树的 GPU 使用 I2C5 地址 `0x1c` 的 MAX77621，并指定 MAX77620 GPIO6 作为使能信号。VOUT、VOUT_DVS、CONTROL1/2 的配置和步进有公开实现。Hekate 的通用默认表与 Switchroot 的板级初始化约束各有适用路径。新 EFI 入口可取得本机原始状态，以确定交接时哪组使能与 DVS 配置实际生效。[Icosa 连接](https://github.com/CTCaer/switch-l4t-platform-t210-nx/blob/cf785c4c176499b301170d79fe57b77f365b73cd/kernel-dts/nx-platforms/tegra210-odin-pmic.dtsi#L54) · [Hekate 寄存器与配置](https://github.com/CTCaer/hekate/blob/8e1392df4569ac501a115867056b13c361429e9e/bdk/power/max7762x.c) · [MAX77621 Linux 驱动](https://github.com/CTCaer/switch-l4t-kernel-4.9/blob/2d0059fd3167a8df756de2aa0489d4aa70a9fc15/drivers/regulator/max8973-regulator.c)

Linux 的 GPU 供电流程先取得 regulator，再处理时钟、reset、clamp 和 MC。GPCPLL 模式与电压约束还依赖 speedo、SKU 和校准。当前 Windows 图形后端的时钟实现针对 B01，SwBatt 的 GPU 桥接也只实现 MAX77812。初代完整渲染仍需要独立的 Windows MAX77621/GPIO6 所有权及 T210 时钟接入。此次已完成其连接与顺序追踪、原始状态采集入口和 B01 误认领防止；确定初代候选运行配置所缺的实机数据是启动时 regulator/DVS/GPIO6 状态、芯片 speedo/校准、Windows 中 I2C5/PMIC 的当前所有者及重启恢复回读。[GPU 供电顺序](https://github.com/CTCaer/switch-l4t-kernel-nvgpu/blob/1ae0167d360287ca78f5a2572f0de42594140312/drivers/gpu/nvgpu/os/linux/platform_gk20a_tegra.c) · [GPCPLL 选择](https://github.com/CTCaer/switch-l4t-kernel-nvgpu/blob/1ae0167d360287ca78f5a2572f0de42594140312/drivers/gpu/nvgpu/gm20b/clk_gm20b.c) · [SKU 与 speedo](https://github.com/CTCaer/switch-l4t-kernel-4.9/blob/2d0059fd3167a8df756de2aa0489d4aa70a9fc15/drivers/soc/tegra/fuse/speedo-tegra210.c)

Iowa、Hoag、Aula 复用已存在的 B01 KMD 后端。WinX 的 Lite 使用 SwitchFan 所有者，windows-switch 配置使用 SwBatt 和 Swhid 的共享总线事件。后续实机需确认实际安装的是哪条供电路径，以及同次启动的 PMIC 相位、模块完整哈希和恢复结果。GPU0、POST、Display A 的资源已分别对照上游补丁和用户提供固件；windows-switch 的 edk2-stable202102 补丁组合与当前 WinX 的 edk2-stable202402 构建分别保留。[B01 电源树](https://github.com/CTCaer/switch-l4t-platform-t210-nx/blob/cf785c4c176499b301170d79fe57b77f365b73cd/kernel-dts/nx-platforms/tegra210b01-nx-pmic.dtsi) · [固件构建开关](https://github.com/DanilKhmyrov/windows-switch/blob/832d090687f49d6ca1ca7ec6861f096e35089b58/uefi/container-build.sh)

作者报告中的 OLED Code 0、Vulkan 读回和 11 月 29 日 14时52分面板接管属于各自组件组合。18时40分至18时45分的记录是另一固件组合下的 Code 43，负载卡住也仍有记录。当前源码审查无法为这些历史轮次补齐同次启动身份、ISR/worker 与故障时序。新候选的 OLED 验收保留待实机状态。
