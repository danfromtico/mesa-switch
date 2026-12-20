# 显存预算与 KMD 普通分配上限复核（2026-12-20）

本轮把用户提供的两张评论截图当作待核实的参考，与 `f5327b6f` 的源码逐项对照。截图记录的是另一套 Switch OLED / Win11 ARM64 移植，图片未入库。本轮只做本机源码分析和主机测试，没有连接或操作 Switch。日用组件、KMD/ICD 行为和预算常量都没有改动，也不涉及帧率结论。

## 结论

截图里“VidMm 预算远大于 KMD 自身上限，进程只用了约 125 MB，32/64 MB 的请求就被拒”这一机制，本项目源码中同样存在，而且上限更低：

- **KMD 上限**：普通分配上限为 `512 MiB − 扫描段`（[allocation.c:159](../windows/allocation.c)）。计数器 `AllocationBytes` 是整个适配器共用的一个，DWM 和所有进程一起扣（allocation.c:191）。只有显示主表面不计入（allocation.c:169），影子表面、GDI/跨适配器表面和 ExistingHeap（共享 section）都要计入。
- **扫描段大小**：自 `59cda041`（11-30）起，KMD 先尝试预留 200 MiB 的 DirectFlip 扫描段，只有遇到 OOM 才回退到 16 MiB（[table_segment.c:101](../windows/table_segment.c)）。日用源码 `4f6d7dfa` 已包含这项改动。拿到 200 MiB 时，普通分配只剩 **312 MiB**；回退时剩 **496 MiB**。
- **NVK 报给应用的值**：堆大小封顶 512 MiB（[nvk_physical_device.c:1624](../../src/nouveau/vulkan/nvk_physical_device.c)）。总物理内存不超过 4 GiB 时，默认 `heapBudget = min(512 MiB, 0.45 × 空闲物理内存 + 本进程用量)`，空闲内存达到 1138 MiB 后恒为 512 MiB（nvk_physical_device.c:1975、[os_misc.h:176](../../src/util/os_misc.h)）。启用 `NVK_WINDOWS_BUDGET_GROUP` 的测量路径同样只以 512 MiB 为界（[memory_budget.h:47](../../src/nouveau/vulkan/nvkmd/windows/memory_budget.h)）。
- **后果**：DXVK 和通过 DXGI 查询预算的游戏看到的预算最高为 512 MiB，比 KMD 普通分配上限高 200 MiB（回退时高 16 MiB）；其他进程在同一计数器上的占用也不会从中扣除，所以实际可用空间还要更少。KMD 拒绝分配时返回 `STATUS_GRAPHICS_NO_VIDEO_MEMORY`（`0xC01E0100`）。NVK 的单设备计数（512 MiB）用的也是这个状态码，最终都映射为 `VK_ERROR_OUT_OF_DEVICE_MEMORY`，应用无法区分是哪一层拒绝的。

实际影响有多大，本轮没有测量。仓库中没有记录 KMD161 日用启动实际拿到哪种扫描段，也没有 `AllocationBytes` 或 DWM 常驻占用的实测值。已有的实机旁证有两条：

- `59cda041` 候选的一次性启动中实际出现过 200 MiB 扫描段（[open-faults.json](open-faults.json)、[启动跟踪](dc-column-scan-20261130/boot-128633-system-trace.json)）。
- 11-27 的 KMD（早于 DirectFlip 段）上，NVK 成功分配了 69,206,016 字节的图像内存并完成绘制（[硬件记录](pal4-pde-kind-daily-20261127/hardware-results.json)）。

## 截图要点对照

| 截图说法 | 本项目现状 | 判定 |
| --- | --- | --- |
| DXVK 报 `Memory allocation failed`，32/64 MB 被拒；真正原因是 KMD 自身上限，而不是 VidMm 预算 | 上述机制已由源码确认，回放工具可以复现这一模式 | 已有问题；机制已证实，幅度未测 |
| KMD 上限改为 1536 MB − 扫描段 | 512 MiB 是 KMD 与 NVK 共用的 ABI 常量（[adapter_abi.h:10](../../src/nouveau/vulkan/nvkmd/windows/adapter_abi.h)），NVK 要求该值精确相等（kmt.c:18）。上调会牵涉物理内存余量、VidMm 驻留和 DWM，必须实机验证 | 不可照搬（属于盲调上限） |
| ICD 预算提到 1024 MB（报告 1 GB 堆） | 堆报得越大，预算与 KMD 上限的差距越大 | 不可照搬 |
| 大于 32 MB 的 CPU 可见分配改走共享 section | 本项目在 Windows 上只有 CPU 可见这一种内存类型。section 路径同样先经过用户态计数（[kmt_native.c:301](../../src/nouveau/vulkan/nvkmd/windows/kmt_native.c)），再经过 KMD 计数，绕不开上限；已有单次 66 MiB 分配成功的实机记录 | 不适用 |
| 直通：绕开 GDI/DWM，用 CPU SSE2 四线程把 1280×720 转成 720×1280，软件画光标 | 本项目走 WDDM 正规路径：DWM 主表面放在扫描段，DirectFlip 按段大小协商（[query.c:172](../windows/query.c)），预旋转在 UMD 的 Blt 中完成，DC 列扫描另有候选。绕开 DWM 会与 DWM 对主表面的所有权冲突；CPU 转置要占用 CPU，而且截图中的组件是 x64 构建，在 ARM64 上要经仿真运行 | 不可照搬 |
| PresentId 按 VBlank 回报、uncap 跳帧、看门狗、退出/强杀收尾 | KMD 已按已锁存的平面回报 PresentId（[panel_scanout.c:548](../windows/panel_scanout.c)）。故障台账记录过一次：MPO3 PresentId 收到的是按地址回报的 VSync，随后出现 5 次适配器重置 | 已有；截图做法可作对照 |
| Vulkan 200+ fps，D3D11 40+ fps | 他人数据，无法复核 | 不引用 |
| 换用官方 DXVK 3.2.1 x64 后才稳定 | 本项目实机记录用的是 3.1.1 app-local 包（[DXVK_FRAME_LIMITER_20261118.json](DXVK_FRAME_LIMITER_20261118.json)） | 可作为候选版本，未测 |
| Turbo 补丁（Mesa 26.2.3 NVK + P2）跑游戏出现 `0xc0000005` 后回滚 | 本项目没有对应代码 | 不适用 |
| 偶发 `0x119/0x8` 蓝屏，TDR DDI 没有被调用 | 见下文 | 现有证据不足以对照 |

关于最后一项：`0x119` 是 `VIDEO_SCHEDULER_INTERNAL_ERROR`，在调度器发现驱动违反调度契约时直接触发（例如驱动上报了无效的 fence），并不是超时恢复失败（TDR 失败对应 `0x116`）。所以“TDR DDI 没有被调用”与这种蓝屏本身是相符的。本项目已经实现 ResetFromTimeout、RestartFromTimeout、ResetEngine 和 CollectDbgInfo（[adapter_reset.c:459](../windows/adapter_reset.c)），并记录恢复事件。仓库内未见 `0x119` 错误检查记录（只有数值相同的 `queue_flags` 字段）。参数 `0x8` 是哪个子码，需要对照微软的 0x119 文档和对应转储，本轮没有核实。

另外，VidMm 给出的 Budget 并不知道 miniport 的私有计数。本仓库的 WSL2 dxgkrnl [合约清单](wsl-dxgkrnl-contracts/contracts.json) 中，与预算查询相关的只有一条：`ioctl.c:5983` 登记了 `LX_DXQUERYVIDEOMEMORYINFO` 的槽位及处理函数 `dxgkio_query_vidmem_info`。清单里没有可供对照的预算实现，因此不能作为 KMD 上限的参照。

## 本轮改动

- [tools/check_memory_ceiling.py](../tools/check_memory_ceiling.py)：只用 Python 标准库，不访问设备或网络。
  - `contract`：从真实源码提取各项常量，并核对上限规则依赖的 45 条语句和 10 个宏定义，报告列出 19 个检查点，涵盖 KMD 计费、主表面除外、扫描段的预留顺序、段布局、NVK 堆封顶、默认和测量预算、单设备计数。语句被删改，或只剩注释里的写法时，返回码为 4。
  - `replay`：在给定扫描段配置、其他进程已占用量和请求序列的前提下，回放一个新进程的分配，指出第一次被拒的位置，并给出此时 NVK 报告的预算。
  - `probe`：解读现有实机探针 `nvk-windows-memory-check.exe` 的文本输出（兼容 UTF-8、UTF-16 和 CRLF），判定本次启动是哪种扫描段，并标出 VidMm 预算或测量后的 `heapBudget` 超过 KMD 上限的情况。页表段（段 1）与回退扫描段都是 16 MiB，所以识别靠段的顺序和 Aperture 标志，不靠大小。允许 VidMm 在末尾追加一个 Aperture 段（见 [allocation.h](../windows/allocation.h) 注释）。其他布局返回码为 3，不做猜测。
- [tests/test_memory_ceiling.py](../tests/test_memory_ceiling.py)：30 项对照，覆盖真实树、7 种源码漂移、注释屏蔽、缺失文件、常量跟随源码变化、`float` 运算边界、页取整、恰好用满与超出一页、单设备计数优先、各种探针布局和编码，以及命令行返回码。已接入 [build.py](../tools/build.py) 现有的主机 Python 测试步骤。
- [PORTING.md](PORTING.md)：在 11-11 的历史审计段落后补注当前的 312/496 MiB 两种上限，原段落不改写；在 `VK_EXT_memory_budget` 条目补一句说明两种预算都不反映这一上限。

## 用法

```sh
python3 tegra-x1-wddm/tools/check_memory_ceiling.py contract
python3 tegra-x1-wddm/tools/check_memory_ceiling.py replay --scanout direct-flip \
  --others-mib 160 --chunk-mib 32 --free-ram-mib 2048
python3 tegra-x1-wddm/tools/check_memory_ceiling.py probe <探针输出文件>
```

`--others-mib 160` 是假设值，表示 DWM 等进程已占用的量，不是实测。在这组假设下，DirectFlip 配置的新进程只能分到 4 × 32 MiB（128 MiB），第 5 个 32 MiB 请求被 KMD 拒绝，此时只剩 24 MiB；而 NVK 同时报告预算 512 MiB、用量 128 MiB，即应用以为还有 384 MiB 可用。若扫描段回退到 16 MiB，同样条件下以 32/64 MiB 交替请求，可分到 320 MiB。

## 测试

- `python3 -B tegra-x1-wddm/tests/test_memory_ceiling.py`：30 项通过；用 `-W error` 运行也通过。
- 在真实源码树上运行 `contract`，19 个检查点的行号已逐一对照源码；得到的上限为 312 MiB、496 MiB 和 512 MiB，NVK 堆大小为 512 MiB，默认预算在空闲内存达到 1,193,279,488 字节时到顶。
- 既有的 `test_recovery_decode.py` 通过。`test_debug_report.py` 需要 clang，本机没有，未运行。

## 未实测范围

- 没有在实机上运行，也没有做 Windows 构建（本机没有 MinGW/WDK）。本轮未改动任何 Windows 侧代码。
- `probe` 的段布局规则（VidMm 统计按驱动段顺序、从 0 编号、末尾可能追加一个段）来自 KMD 源码和 `allocation.h` 的注释，尚未用实机输出验证。
- `replay` 只模拟单个进程，并假定其他进程的占用保持不变。DXVK 的块大小策略没有建模，由输入给定。

## 后续建议（均需实机，本轮未做）

1. 在日用基线上运行现有的 `nvk-windows-memory-check.exe <LUID>`。该探针会做一次 32 MiB 的驻留分配。取回输出后用 `probe` 模式解读，判定本次启动的上限是 312 MiB 还是 496 MiB。
2. 如果要让应用看到真实余量，可以让 KMD 仿照现有 nvdec/display 扩展的做法，在 UMDRIVERPRIVATE 回复末尾追加一段只读内存信息：普通分配上限、扫描段字节数和 `AllocationBytes` 快照。NVK 再用 `本进程用量 + (上限 − 已计费)` 约束 `heapBudget`。这需要 KMD/ICD 组合的实机验证，本轮未实现。
3. 200 MiB DirectFlip 段是否继续计入 512 MiB 总预算、总预算要不要调整，应等测出 DWM 常驻占用、物理内存余量和 DirectFlip 的实际收益后再定。不照搬截图中的 1536 MiB / 1 GiB。
