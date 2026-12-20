# KMD 普通分配上限：按物理内存放宽并保留低内存保护（2026-12-21，候选）

本轮在独立分支上修改 KMD 与 NVK 的运行时代码，没有连接、部署或操作 Switch。本机没有 WDK，KMD 和 ICD 的 Windows 构建以及 WDK 测试都没有编译。下文的验证全部是主机测试：把生产代码片段编译到主机上运行，再加源码契约检查。是否在实机上达到预期，仍需实机确认。

## 修复前：实际拒绝位置（基线 `5b22548e`）

| 位置 | 规则 | 结果 |
| --- | --- | --- |
| KMD `TgGpuDdiCreateAllocation` 批量预检与加锁计费 | `512 MiB − 扫描段`，整个适配器共用一个计数器（DWM 和所有进程一起扣） | DirectFlip 段下限 312 MiB，回退段 496 MiB，无扫描段 512 MiB |
| NVK `charge_memory`（每个 Vulkan 设备） | `dev->budget = 512 MiB` | 单进程最多 512 MiB；单次分配不能超过 512 MiB |
| NVK 堆大小和 `heapBudget` | `MIN2(os 堆, 512 MiB)`；预算不知道 KMD 的全局计费 | 报给应用的值比 KMD 实际能接纳的多 200 MiB（DirectFlip），其他进程的占用也不扣除 |
| KMD `linear_layout`/`resource_request`、tgd3d 资源检查 | 单个资源 ≤ 512 MiB | 只约束线性/暂存/GDI/ExistingHeap/资源描述路径。NVK 的普通 16 字节请求不经过这些路径。本轮未改 |

在 4 GiB 内存、DWM 已占 160 MiB 的情况下，旧代码一次 400 MiB 的分配会被拒绝，之后只能再分配 4 块 32 MiB。物理内存余量再大也一样。

## 修复后

1. **工作集按物理内存计算**（`windows/memory_policy.h`）。StartDevice 用 `MmGetPhysicalMemoryRanges` 统计内存管理器所知的 RAM，计算 `W = clamp(按 64 MiB 下取整(RAM/2 − 22 MiB), 512 MiB, 2 GiB)`。取一半 RAM 是依据 Mesa `os_gpu_heap_size_calculate` 对 ≤4 GiB 系统使用的 50%（`src/util/os_misc.h`）；减去的 22 MiB 是页表池可能的最大值。RAM 少于约 1.2 GiB 时，结果仍是原来的 512 MiB。

   | RAM | 工作集 | 页表 | 普通上限：DirectFlip / 回退 / 无扫描段 |
   | --- | --- | --- | --- |
   | ≤1194 MiB 或未知 | 512 MiB | 128 | 312 / 496 / 512 MiB（与旧版逐字节相同） |
   | 2 GiB | 960 MiB | 142 | 760 / 944 / 960 MiB |
   | 3840 MiB | 1856 MiB | 170 | 1656 / 1840 / 1856 MiB |
   | 4 GiB | 1984 MiB | 174 | 1784 / 1968 / 1984 MiB |
   | ≥6 GiB | 2048 MiB | 176 | 1848 / 2032 / 2048 MiB |

2. **页表池随工作集增长**。`.150` 的 ETW 记录显示，旧的 16 张页表池在桌面使用中耗尽，随后 DWM 设备因 `VidSchMarkDeviceAsError` reason 12 被移除（`docs/D3D_RUNTIME_SHARING.md`）。所以放宽上限时必须同步增加页表。现在的规则是保留 128 张，工作集每增长 64 MiB 再加 2 张（一张叶表映射 64 MiB，按"所有者 + 一个导入者"都密集映射计算），最多 176 张，即 22 MiB 的连续内存。
3. **低内存保护**。启动时引用系统标准事件 `\KernelObjects\LowMemoryCondition`。该事件置位期间，新的计费最多只能到旧的下限（`512 MiB − 扫描段`），已有分配不收回。打不开事件时不放宽。
4. **回退**。事件不可用，或者较大的页表池返回 `STATUS_NO_MEMORY`/`STATUS_INSUFFICIENT_RESOURCES`，就改用旧的 128 张页表和 512 MiB 工作集重试。其他错误按原样失败。事件引用在失败路径和 StopDevice 中各释放一次（关闭操作可以重复调用）。
5. **KMD/用户态一致**。UMDRIVERPRIVATE 回复新增 72 字节内存尾部（偏移 168，总长 240 字节），内容是当前限额、上限、下限、全局计费、扫描段、页表和 RAM。尾部在准入锁内读取，与 CreateAllocation 使用同一规则。48 字节基础回复中的 `memory_budget_bytes` 仍是 512 MiB：旧版 NVK、tgd3d 和 D3D10 都要求这个值精确相等。
6. **NVK**。枚举时读取并整体校验尾部，校验失败或是旧 KMD 就保持 512 MiB。堆大小取 `min(os 堆, 上限)`，每个设备的计数器取同一上限。`heapBudget` 在原有估计的基础上，再限制为 `本进程用量 + (KMD 当前限额 − 全局计费)`，最少保留 1 MiB；这样 DWM 和其他进程的占用都会被扣除。

### 兼容组合

| KMD | NVK | 结果 |
| --- | --- | --- |
| 旧 | 新 | 尾部为零，校验失败，与旧版行为相同（堆和计数器都是 512 MiB） |
| 新 | 旧 | 基础回复不变；旧 NVK 自己的 512 MiB 计数器仍然生效，KMD 不会比它先拒绝 |
| 新，旧式启动（无事件或页表池回退） | 新 | 尾部有效，上限等于下限；NVK 计数器同为下限 |
| 诊断引擎、WDK 夹具（工作集为 0、无事件） | — | 旧规则 |

## 验证（主机）

- `tests/test_memory_admission.py`：编译 `allocation.c`、`query.c` 和 `adapter.c` 的启动策略片段，以及 NVK `kmt_native.c` 的查询和计数片段，开启 ASan/UBSan。
  - **当前树**：4 GiB、DirectFlip、DWM 160 MiB 时，400 MiB 分配成功，之后还能分配 38 块 32 MiB，计费 1776/1784 MiB。低内存信号置位时，只能分配到 312 MiB 下限内的 4 块。各边界都做了检查：精确装满、超出一页或一字节、批次要么整体接纳要么整体拒绝、池分配失败时回滚、主表面不计入、非法尺寸、停止状态。4 个线程各做 3000 轮随机批次，同时随机注入池失败并切换低内存事件；结束时计费回到 0，没有任何一次持锁期间超过上限，读到低内存后也没有超过下限。共 10 种启动情形（RAM、事件、两级页表池失败）覆盖了引用计数和句柄关闭。48–239 字节的回复与旧 KMD 逐字节相同。NVK 测试通过同一套 KMT 替身访问新旧两版 KMD，还对 11 种不一致的尾部做了负面校验。
  - **`--baseline 5b22548e…` 和 `--baseline dfe995e8…`**：用旧代码跑同一组请求，400 MiB 被拒，之后只能分配 4 块 32 MiB，各配置上限是 312/496/512 MiB。这证明旧上限确实导致失败。
- 变异检查（临时工具，未入库）：35 个单点破坏全部被检出。其中 33 个由运行时检查发现。另外 2 个（StartDevice 在引擎就绪前发布、StopDevice 跳过释放）只能由调用顺序的文本检查发现，因为这两个函数要依赖 WDK 才能编译。
- `tools/check_memory_ceiling.py`（schema 2）及 `tests/test_memory_ceiling.py` 共 45 项通过。回放同一场景：旧 KMD 时 NVK 宣称还有 384 MiB 余量，KMD 实际只剩 24 MiB；新 KMD 两者都是 24 MiB。工具新增了 `--kmd older`、`--legacy-start`、`--low-memory-below-mib` 和 `--physical-mib` 选项，`probe` 模式能读取 `nvk-windows-memory-check.exe` 新增的 `memory trailer` 行。
- 已更新但本机无法编译运行：`tests/test_context_windows.c`（WDK）和 `nvkmd/windows/test-win32-owner.c`（Windows meson）。前者对 `MmGetPhysicalMemoryRanges` 返回 NULL，因此保持 128 张页表的旧断言，并检查 240 字节尾部；后者检查设备计数器取自 KMD 上限。

## 残留风险与待实机确认

- **VidMm 行为**：普通计费接近 1.8 GiB 时，VidMm 的驻留、换页、提交上限以及 DWM 的表现都没有实测。KMD 上限只是本驱动自己的准入规则，VidMm 自身的限制照常生效。
- **实际 RAM**：Switch 上 `MmGetPhysicalMemoryRanges` 的实际返回值（4 GiB 减去固件保留区）没有读回。3840 MiB 时工作集为 1856 MiB。
- **页表池是经验值**：每 64 MiB 增加 2 张页表是估计。如果应用在很多 64 MiB 区间里稀疏映射，页表仍可能耗尽，后果参照 `.150`。启动时较大连续池分配失败会回退，但运行中的耗尽没有自动回退。
- **低内存阈值**：阈值由系统决定。信号到达前已经接纳的分配会保留，因此在置位前的那段时间内仍可能占用较多内存。
- **项目所有者此前的选择**：所有者曾选定"最大 512 MiB 工作集"，并撤回了 1 GiB 压力测试目标（`docs/DRIVER.md`）。本候选按最新指示在独立分支上提高上限，日常使用前需要所有者验收和实机测试。
- **未改动的部分**：tgd3d/D3D 单个资源 ≤512 MiB 的检查，以及 tgd3d 报告给 D3D 应用的预算，都没有改。

## 合并前复核

在 4 GiB、DirectFlip 的主机模型中，已有 400 MiB 普通分配时触发低内存信号，准入上限降至 312 MiB。此前只创建显示主表面的批次也会被拒绝。现在仅对新增普通字节检查该上限，显示主表面继续使用已预留的扫描段。回归验证了单独创建主表面成功、额外一页普通分配失败、混合批次整体失败且计费保持不变。

ARM64 交叉编译通过的范围包括内核库、上下文测试、KMT 接口和显存探针。上下文测试在 ARM64 模拟器中通过。完整 ICD、系统实际预算和桌面压力仍需 Windows 实机验证。
