# 四机型驱动接入：本地候选与证据

本轮从已发布、已验收的 `3bd9dcba12c28d1b3a113367525bcea20e2c2c91` 继续。图形行为提交截至 `c8e900f5e18c1047c453d37b6f82a31883d5f7ae`；WinX 截至 `a423fb5571a91ec8b379583463a7a4386b2b229e`。候选未部署、未晋升、未推送，所有新增 SYS/DLL 尚未签名。本文替代第二轮“初代后端待开发”的过时结论。第一轮准备文档和历史回执继续保留。

用户最新选择为 **优先 SwitchFan + SPB，保留现有 SwBatt**。最终 Kimi 独立复核另存于连续证据目录，不将一次离线构建当作硬件支持声明。

## 已落地的共用部分与板级分支

- 四款共用 KMD、NVK、tgd3d 主线与私有 ABI，不另开 OLED 图形栈。KMD 在实际芯片/时钟验证后返回 GM20B `0x12b` 或 `0x12e`；NVK、tgd3d 原生适配器入口及测试客户端同时接受这两种值。未知芯片不伪装 Lite。
- WinX 使用 HIDREV 与 ODM4 精确识别零售 Icosa/Iowa/Hoag/Aula；SMBIOS、实际板型与构建配置相符才发布节点。未知、混合或原型字段拒绝。Lite 产品标识与系统入口保留。
- SwitchFan 共用 token claim/release 协议、原始状态保存、隔离前提、失败保留所有权及重复释放语义。SPB/I2C 控制器、资源连接及传输仍复用既有 WinX 实现。
- Icosa 使用现有 Icosa SwitchFan，专门访问 MAX77621 VOUT/DVS/CONTROL 与 MAX77620 GPIO6/AME。先保存再修改，关断/回滚在 GPU 隔离后恢复。GPIO6 与电源键所用 MAX77620 连接按共享资源与 ShareAccess 接通。
- T210 使用固定 PLL 分支、运行时读取 speedo/revision，按有来源的 CVB 校核固定 1 V 启动条件；仅支持所列 460800/729600 kHz，超出校核值拒绝。保留原 B01 校准与时钟路径；T210 不进入 C1NA 动态 DVFS。
- Iowa/Aula 使用独立 `switchb01fan.sys`、SWOA0403/0404 与真实板型/ODM28 PMIC 相位选择，共用 B01 MAX77812 M1 后端。GPU 不依赖 IsLite/CpuConfigured；保留 CPU/DDR 位、较高继承电压，原使能 M1 恢复时不制造关断脉冲。
- Iowa/Aula 固件新增 I2C1/I2C5/FAN0 依赖、PWM1 风扇和已核实的 PA5/PV4 准备；不映射 PWM0。Icosa/Iowa 提供显式选择的渲染 GPU0。Aula 提供与贡献者源码和 AML 相符的 14 MMIO/3 IRQ 显示资源。
- Iowa/Aula 独立电池由现有 SwitchBattery 复用：SWOA0315/0316、PdBoard2/3，校验实际板型，只接通 I2C1 0x36/0x6b。报告 SOC/电压/温度/充电/外接电源，沿用限定 REG05 定时器策略；不写猜测的充电电流、电压或校准。与 Lite 的 PD 限流表明确分开。

## 来源与 OLED 修复取舍

固定来源：Switchroot DTS `cf785c4c176499b301170d79fe57b77f365b73cd`；Hekate `8e1392df4569ac501a115867056b13c361429e9e`；Switchroot kernel `2d0059fd3167a8df756de2aa0489d4aa70a9fc15`；nvgpu `1ae0167d360287ca78f5a2572f0de42594140312`；windows-switch `832d090687f49d6ca1ca7ec6861f096e35089b58`。旧 OLED 包与 20261130-2340 新包分别登记原件哈希、源码版本、报告与产物。

新包 bundle 的 `d14f7b4837a3f13b7f71dd5d9e71f56caa41da2a` 已验证包含发布点 3bd9dcba12c。79 个变更路径（含17个备份）逐个登记。本候选采纳真实 POST boot_visible、原生纯渲染构建、必要枚举封装及 NVK DDI11.1 runtime transport 路由。主线已有上下文早初始化、Size/Version 回调前缀、恢复错误回传、RGBA/呈现和性能优化继续保留。

`step.log` 的旧实现每行同步打开、write-through 写入、关闭文件，热路径调用会触发排空。用户随后确认“step.log 修复以后，SwBatt路线桌面也流畅了”。因此不再把该轮卡顿归因于 SwBatt；这条反馈是用户物理观测，尚没有对应启动号/完整哈希的本任务验收。

新报告把所述 Code43 定位为一次性许可未装填，并报告硬件 D3D11 FL11_0 与 Clear 读回。旧的退出挂死记录不由桌面流畅自动销案。不导入同步文件日志、绕过 fault epoch/完成同步、吞掉 RestartFromTimeout 错误、合成未分配资源、2 GiB 容量试验或把 BUSY/RETRY 丢弃后报告 SUCCESS 的实验。DispatchGate 有界等待必须保留提交/完成责任，不能以超时本身声称退出修复。

## 验证范围

- KMD：本地主机 core/power/clock 回归和正式 ARM64 显示、纯渲染目标构建；real-WDK 的 platform/context/hardware/panel 四个可执行程序在 Unicorn CPU 模型通过，后两项按相同产物哈希复用有效记录。这不是 Windows 内核或 GPU 实机运行。
- SwitchFan：生产请求/后端模型覆盖两个 B01 板型及两种 PMIC 相位、token、调用者模式、温度/电压、原值恢复、CPU/DDR 位保留和故障重试；Icosa 覆盖 GPIO6/CONTROL/低原值恢复和失败保留。风扇与 Hekate 43 组既有轨迹比较、新 B01 48 组启动/错配控制通过。
- 固件：四款 AARCH64 BL33/嵌入 DSDT 检查；Iowa/Aula 新 BAT0 另有 12 组 ACPICA 真实 AML 存在性控制及连接/依赖核对。Lite 完整 DSDT 与同选项 WinX 原版相同，候选 BL33 与前一轮离线候选相同；不能据此声称与现用实机 BL33 相同。
- 电池：生产板型/资源入口与状态读取、PD 算术表、充电定时器/错误和恢复、battc IRP 所有权回归通过；B01/Lite ARM64 SYS 构建通过。
- NVK：ARM64、ARM64EC、x86 三目标构建，KMT 22 个主机控制通过。tgd3d：三目标 DLL 与真实 WDK/SDK 头文件 contract EXE 构建；CreateDevice 18 控制及原生适配器准入/回滚 28 控制通过。完整 Windows contract EXE 尚未运行。
- ABI：原生 ARM64 保留；x64/ARM64EC 客户端使用完整 ARM64EC `tg_nvk_x64.dll`/`tg_d3d_x64.dll`；x86 保留私有 ICD。PE/CHPE 与导出检查独立记录。未生成完整 ARM64X，也未把已有系统转发器记为完整实现。桌面 DXVK 原生 ARM64 包保持。

## 明确边界与后续验收

四板 GPU 软件准备不等于四板 Windows 全系统支持。Iowa/Aula 本配置尚未接入 XUSB/UPHY、PX3 VBUS/PK5 VCONN/PD/DP；未发布第三个 PD SPB 连接。现有 SwitchAudio 有 ALC5639/PV6 耳机路径，但该 GPU 配置未枚举 AUD0。SwBatt 的整机临界温度关机与完整充电策略没有因接通 GPU PMIC 自动得到替代。上述是具体软件配套缺口，另列于交接，不能伪称“只缺实机”。OLED Windows 动态亮度、可拆手柄也未由本 GPU 包宣称完成。

用户暂不使用实机。Lite 新候选兼容性验证放最后，需 GPU 主聊明确交还窗口；此前先按当时最新回执保存真实固件/ACPI/组件回滚组合。其他三款各需对应机器验证 PMIC/校准、启动 Code0、真实 DLL 路径及全哈希、绘图/退出、呈现与恢复。ARM64EC 要分别用 x64、ARM64EC 客户端验收；x86 按私有入口。任何不明重启登记开放故障，不晋升相关候选。永久许可、一次性许可与发布流程保持仓库现状。

本机连续证据目录：`/Users/rujian/Documents/Codex/switch-four-board-prep-20261130`；入口 `HANDOFF.md`、`board-status.json`、`handoff.json`、`final-review/`，保留每轮输入、构建、回归及最终 Kimi 复核结论。
