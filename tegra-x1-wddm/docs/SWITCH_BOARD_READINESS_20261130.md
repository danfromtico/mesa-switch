# 初代、续航版、Lite 与 OLED 的 Windows GPU 准备状态

本文保存第一轮离线准备结果。后续新增 KMD、SwBatt/Swhid 与 Iowa 接入及最新结论见[第二轮驱动复核](SWITCH_BOARD_DRIVER_REVIEW_20261130.md)。

截至 2026-11-30，GPU 发布点为 `3bd9dcba12c28d1b3a113367525bcea20e2c2c91`，Lite 选定的运行时源码为 `5c5842f20745e3995d96ca5180b9fbe4e08e5178`。启动 125246 的实机回执记录了 GPU Code 0、永久许可和 KMD 加载路径。ARM64、ARM64EC、x64、私有 x86 客户端的硬件读回和退出记录来自 Lite 的前次验收。本轮在主机上完成固件构建和回归。[Lite 验收与加载证据](lite-kmd-context-callbacks-20261130/README.md) · [开放故障](open-faults.json)

本地 WinX 候选从 `hdh001-hekate-sd` 的 `9afef0ea4c342cbfa9834199a62af9903df9c08e` 起步。它复用四个板型配置、Hekate 启动菜单、SMBIOS 发布器、GPU 移交检查和 Windows ACPI 扩展点。下面的“已完成”限定于同一栏列出的离线工作。每个固件候选的启动和恢复均缺少该版固件的实机验证。[WinX 基点](https://github.com/ruje0504-2/winx/tree/9afef0ea4c342cbfa9834199a62af9903df9c08e/Platforms/Switch)

| 项目 | 初代 Icosa / HAC-001 | 续航版 Iowa / HAC-001-01 | Lite Hoag / HDH-001 | OLED Aula / HEG-001 |
| --- | --- | --- | --- | --- |
| 板型识别、SMBIOS、ARM64 固件 | 已完成 T210 + Icosa 识别和构建 | 已完成 T210B01 + Iowa 识别和构建 | 已完成 T210B01 + Hoag 识别、原产品名和 SKU 回归 | 已完成 T210B01 + Aula 识别和构建 |
| 固件 GPU 移交与 ACPI | 已完成原有 Erista 隔离检查构建。该配置未发布 Windows GPU0，缺少本板资源实测 | 已完成只读 EFI 清点工具，拒绝 `-fix`。该配置未发布 GPU0，缺少本板 Windows 分配资源 | 已完成与同选项原版的整张 DSDT 比对。公开 IRQ 配置含 FAN0 依赖、12 段内存和 2 个中断 | 已完成可选 GPU0 及真实 AML 的模拟执行。与贡献者固件的 14 段内存、3 个中断及权限逐字节一致 |
| 供电与时钟 | T214 后端不适用。MAX77621 GPU 供电、Windows 所有者与恢复次序缺少实机验证 | 已定位 B01 供电家族。SPB 目标、供电所有者、speedo 与时钟恢复缺少实机验证 | 已验收组合有 SwitchFan 供电路径。本轮无供电或时钟实现变更 | 已定位 B01 供电家族。贡献者固件与主线 KMD 所需 Windows 供电接口的配套缺少实机验证 |
| 内屏、外接显示与输入 | 已定位公共内屏与外接显示路径。具体面板、POST、底座和可拆手柄缺少实机验证 | 已定位公用显示拓扑与 Iowa 引脚表。面板、外接链路和手柄缺少实机验证 | 已保留现有面板路径。内置 SIO 有独立配置，底座视频输出不适用。新固件开机方向、亮度及恢复缺少实机验证 | 已定位独立 DSI 面板、关闭 PWM 背光及外接链路配置。POST 接管、亮度、底座及恢复缺少实机验证 |
| DRAM、EMC、保留区 | 已定位 Icosa EMC 表。本机 DRAM ID、固件内存图、保留区缺少实机核对 | 已定位 B01 共用内存描述和 Iowa 电源树。内存图、校准和所有权缺少实机核对 | 已保留原构建选项及归档的显示、NVDEC 资源。本轮无内存参数变更 | 已定位 B01 共用内存描述和 Aula 电源树。内存图、校准、POST 保留区缺少实机核对 |
| WDDM、图形负载与恢复 | 缺少初代实机验收 | 缺少续航版实机验收 | 已完成已选 KMD 重编和本地兼容回归。新固件与该栈的联合实机验收待最后进行 | 缺少本候选的 OLED 实机验收。贡献者旧组合尚有 PnP 43 记录 |

## 识别和资源的依据

WinX 读取缓存的 GP_HIDREV，再读取 ODM4 的板型位 2、8、19:16。屏蔽无关字段后，T210 匹配 `0x00000004`。T210B01 的 Iowa、Hoag、Aula 分别匹配 `0x00010000`、`0x00020000`、`0x00040000`。未识别的 SoC、原型编码、多个板型位同时置位均返回 Unknown。固定板型的启动路径和 EFI 工具还会对照实际板型。Hekate 路径的 SMBIOS Type 1 产品、版本、SKU 与 Type 2 产品、版本取自同一次识别。[ODM4 字段](https://github.com/Atmosphere-NX/Atmosphere/blob/3e8915011e1de89f595462d929c1cc3294470896/libraries/libexosphere/source/fuse/fuse_api.cpp#L39) · [零售硬件类型](https://github.com/Atmosphere-NX/Atmosphere/blob/3e8915011e1de89f595462d929c1cc3294470896/libraries/libexosphere/source/fuse/fuse_api.cpp#L331) · [Hekate 对照](https://github.com/CTCaer/hekate/blob/8e1392df4569ac501a115867056b13c361429e9e/bdk/soc/fuse.c#L142)

Tsunami714! 的 OLED 参考镜像 `bl33-gp-wifi.bin` 的 SHA-256 为 `7223e0a6bdf310316f3ec44c30d335cc4ec2f8a4364b17f5b75114207adc97b3`。从固件卷提取的 DSDT、同包 b518089 源码中的 GPU0，以及新固件的 GPU0，都返回同一份 197 字节资源描述，SHA-256 为 `c3aacea6e1d45709ab9e3bcf27abab41bfc877602c8c8f11bffe8896b260b111`。其中包含 POST 缓冲区、Display A 和 GSI 189、190、105。Aula 的新节点需同时选定 OLED 配置和 `SWITCH_OLED_GPU`，其 `_STA` 读取芯片与板型字段。贡献者 11 月 29 日的报告区分了早先的 Code 0 与后来的 PnP 43。[贡献者与前期查询复核](OLED_WDDM_QUERY_REVIEW_20261127.md)

主线保留已合入的面板及能力查询修复 `74638ab474db` 和后续的上下文、回调长度修复。WDDM 启动仍校验实际分配的 BAR、LIC、显示寄存器和中断。内屏接管还校验 Windows 提供的 POST 地址、720 × 1280、2880 字节行距以及 XRGB/ARGB 格式。OLED 的资源清单可用于准备枚举，面板描述符、扫描输出、目标 ID、旋转和恢复要以该机型当次观测为准。[资源解析](../windows/resources.c) · [面板接管](../windows/panel.c) · [显示控制器契约](../platform/t214_dc.h)

## 板级供电、内存和外设

- Icosa 的设备树将 GPU 电源标为 MAX77621。当前 KMD 的 `tg_gpu_power_up` 检查 T210B01，并通过平台供电所有者访问 MAX77812。初代需要原板的 GPU 所有者、冷启动和关停回读，已有 Erista EFI 隔离检查仅覆盖启动前的隔离状态。[Icosa GPU 电源](https://github.com/CTCaer/switch-l4t-platform-t210-nx/blob/cf785c4c176499b301170d79fe57b77f365b73cd/kernel-dts/nx-platforms/tegra210-odin-pmic.dtsi#L54) · [GPU 供电](../platform/t214_power.c)
- 三款 B01 的设备树共用 MAX77812 M1 的 `vdd-gpu` 定义。Windows 端还需该板实际的 SPB 连接、供电所有者应答、隔离状态和时钟租用。现有 Lite 的风扇及背光驱动承担部分供电接口。共享 SoC 只足以复用经过核对的寄存器定义。Iowa 和 Aula 尚缺各自设备上的 SPB、供电和 DVFS 证据。[B01 PMIC](https://github.com/CTCaer/switch-l4t-platform-t210-nx/blob/cf785c4c176499b301170d79fe57b77f365b73cd/kernel-dts/nx-platforms/tegra210b01-nx-pmic.dtsi#L26) · [平台所有权](../windows/platform_io.c) · [时钟校准](../platform/t214_clock.c)
- Icosa、Iowa、Hoag、Aula 各自选择 GPIO、pinmux 及电源树。Iowa 复用公用显示描述。Hoag 启用内置 SIO 并关闭第二显示控制器和 SOR1。Aula 选择单独的 OLED 面板、禁用 LCD 的 PWM 背光，另有自己的外接 DP 设置。存储、USB、无线、触摸、音频、风扇及热策略仍按对应板级来源核对，尤其是 SD 启动目标、无线校准与散热控制。本轮沿用已选 Lite 外设组合，其他三款的 Windows 外设联调均缺少实机验证。[初代](https://github.com/CTCaer/switch-l4t-platform-t210-nx/blob/cf785c4c176499b301170d79fe57b77f365b73cd/kernel-dts/tegra210-odin.dts#L16) · [续航版](https://github.com/CTCaer/switch-l4t-platform-t210-nx/blob/cf785c4c176499b301170d79fe57b77f365b73cd/kernel-dts/tegra210b01-odin.dts#L15) · [Lite](https://github.com/CTCaer/switch-l4t-platform-t210-nx/blob/cf785c4c176499b301170d79fe57b77f365b73cd/kernel-dts/tegra210b01-vali.dts#L25) · [OLED](https://github.com/CTCaer/switch-l4t-platform-t210-nx/blob/cf785c4c176499b301170d79fe57b77f365b73cd/kernel-dts/tegra210b01-fric.dts#L26)
- DRAM 颗粒与板型编码使用不同的熔丝字段。EMC 表、固件保留区、Windows 可用内存与显存预算分别需要来源或实测。候选沿用 WinX 原有内存映射和各构建配置，未增加电压、频率、时序或内存容量设置。新机型应保存启动内存图、实际 DRAM ID、保留区和 GPU 分配范围之后再决定是否修改实现。[DRAM ID](https://github.com/CTCaer/hekate/blob/8e1392df4569ac501a115867056b13c361429e9e/bdk/soc/fuse.c#L101) · [Icosa EMC](https://github.com/CTCaer/switch-l4t-platform-t210-nx/blob/cf785c4c176499b301170d79fe57b77f365b73cd/kernel-dts/nx-platforms/tegra210-odin-emc.dtsi) · [B01 内存描述](https://github.com/CTCaer/switch-l4t-platform-t210-nx/blob/cf785c4c176499b301170d79fe57b77f365b73cd/kernel-dts/nx-platforms/tegra210b01-nx-common.dtsi#L45)

## Lite 回归与后续实机窗口

相同工具链和选项下，公开 WinX 原版与候选 Lite 的嵌入式 DSDT 均为 `e9031650ba2f87055cc8eb5665cab372068598cec237d4aad8b35394ee429367`。65 个 EFI 模块中仅 `BdsDxe.efi`、`SmBiosTableDxe.efi`、独立的 `GpuHandoff.efi` 发生变化。图形回滚包另有 `display158.aml`，SHA-256 为 `9eb6a7e17cca34e4f7ddbfd55bf31fcb8e1ff2ab0b852574c0406ce1a5935849`，其中 GPU0 还包含显示资源和 12 段 NVDEC 资源。该包与公开 WinX 的原始 DSDT 分别保存。现行 GPU 运行时清单没有记录实机 BL33 的哈希。[显示 ACPI 工具](../tools/build_display_acpi.py) · [NVDEC 资源来源](../tools/build_nvdec_acpi.py)

本地正式 ARM64 KMD 和其余 15 个目标构建产物与所选源码的归档逐个匹配。未签名 KMD 的 SHA-256 为 `7c898630c172dbafc6656efff1b386e1c8550dce981fe9bc361c50f5461af4a4`，实机历史回执的签名 KMD 为 `31a0a7ca842d3b28f6fbbb1726b7027d58feead6047dbc5228ef11aaa95645a3`。tgd3d、NVK、DXVK 的代码、ABI 入口和已选版本在本轮没有变更。[目标构建原始回执](lite-kmd-context-callbacks-20261130/source-build.json) · [实际加载的 KMD](lite-kmd-context-callbacks-20261130/loaded-kmd.json)

下一次 Lite 实机验证放在最后。先由 GPU 主聊天明确交还独占窗口，重新读取最新基线和实机回执，保存可恢复的 BL33、实际生效 ACPI、启动项及所选组件哈希。使用已确认的可回退启动路径检查新机型显示、已选 ACPI、Code 0、实际加载路径和完整哈希，再验证原有图形负载、睡眠或受控重启恢复、退出与清理。更换 KMD、tgd3d 或 NVK 时依仓库流程撤销永久许可、使用一次性许可，验收且选定后才恢复永久许可。可按同一原则为其他板保存独立的硬件与故障记录，再判断该机型是否可晋升。[验收与故障记录](open-faults.json)
