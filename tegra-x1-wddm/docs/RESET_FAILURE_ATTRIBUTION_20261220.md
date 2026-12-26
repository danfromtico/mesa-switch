# ResetFromTimeout 失败步骤归因（2026-12-20）

本轮基于 `8217b79b7cf467f2ba2dbcfdfe1e0eb84b9d8100`，只做源码分析、主机测试和离线核对，没有连接或操作 Switch，也没有部署、启用、取证或改动日用组件。日用 KMD 0.1.0.161（`db7d5743d28805f606ff2b8dba777b121c315a4b811bffa0f51604be424061f4`，源码 `5b390fa9186290048dd82d20af7c192252b5500d`）保持不变。本分支是候选：要采用，仍须按 AGENTS.md 完成 ARM64 WDK 构建、签名、一次性许可实机验证和恢复核对。

**本轮只补诊断，没有治好蓝屏。** `TgGpuDdiResetFromTimeout` 的返回状态、等待时限（每处 1 秒）、执行顺序、恢复和清理行为都没变。改动只是把“哪一步返回了致命状态”记录下来。

## 依据

- 照片证据 [Q35-5D45-IDLE-VIDEO-TDR-152957](q35-faults-20261203/q35-5d45-idle-video-tdr-152957.json)：`0x116`，Param2 为 `tegragpurender.sys` 加载基址 + `0x18428`（即 `TgGpuDdiResetFromTimeout`），Param3 为 `STATUS_DEVICE_BUSY`（`0x80000011`），Param4 为 3。没有新增或改变的转储文件，Event 41 的错误检查字段为 0；记录写明“首次停顿的工作与失败的 BUSY 返回路径未定位”。同一版本 5d45 在日用预检中另有一次蓝屏（Q35-5D45-PREFLIGHT-BUGCHECK-153477），但没有停止码，不能并入本条。
- 照片证据 [KMD160-STAGE2-STARTUP-TDR-156665](q35-faults-20261204/stage2-kmd160-startup-tdr-156665.json)：`0x116`，Param3 为 `STATUS_DEVICE_DATA_ERROR`（`0xC000009C`），Param4 为 4。没有模块基址，无法确定是哪个例程。之后加入的重启失败步骤记录（`1851cc47`）已覆盖 RestartFromTimeout，但复位路径一直没有同类记录。
- 微软 [DxgkDdiResetFromTimeout](https://learn.microsoft.com/windows-hardware/drivers/ddi/d3dkmddi/nc-d3dkmddi-dxgkddi_resetfromtimeout)：返回任何非 `STATUS_SUCCESS` 的值，系统都会蓝屏。[Bug Check 0x116](https://learn.microsoft.com/windows-hardware/drivers/debugger/bug-check-0x116---video-tdr-failure) 的 Param2 指向负责的驱动模块，Param3 只给出最后失败操作的错误码，Param4 是未公开的内部数据。文档也列出 0x116 的另外两种来源：复位期间线程没有在时限内退出，以及一分钟内超过五次 TDR。本例 Param2 指向复位 DDI、Param3 为 BUSY，最直接的解读是该 DDI 返回了 BUSY；另两种来源没有照片以外的证据可以排除。
- 复位路径中至少有 11 个调用点会返回同一个 `STATUS_DEVICE_BUSY`，从照片无法区分：
  - DockStop：无线程但仍持有（[dock.c:409](../windows/dock.c)）。
  - NVDEC 停止：
    - Video.Gate 等待超时、DispatchGate 等待超时（两处都经 [nvdec_adapter.c:17](../windows/nvdec_adapter.c) 的 `lock_gate` 映射为 BUSY）；
    - 解码器销毁返回 BUSY（[nvdec_backend.c:176](../windows/nvdec_backend.c)–182）；
    - 时钟释放或重新加锁失败（nvdec_adapter.c:144）。
  - worker 汇合超时（[worker.c:100](../windows/worker.c)）。
  - 后端 DispatchGate 等待超时（[reset_backend.c:77](../windows/reset_backend.c)）。
  - `TgGpuResetWorkQueue` 仍在 Servicing（[work_queue.c:613](../windows/work_queue.c)）。
  - `TgGpuStopWorkQueue` 仍有工作，或仍有创建中的上下文或预留（work_queue.c:681、688）。
  - `TgGpuIsolateHardware` 仍有所有者（[hardware.c:74](../windows/hardware.c)）。
- 从函数定义行到闭合括号逐字节比较，`TgGpuDdiResetFromTimeout`、NVDEC `adapter_stop`、`reset_engine` 和 `query_group` 在 5d45（`5d45f201a2f440faf9414209b0b20f5091855f7a`）、日用源码 `5b390fa9` 和 `8217b79b` 三个版本中完全相同。`isolate_backend` 自 5d45 起只多了一处：在汇合 worker 前关闭 DVFS 准入（`1851cc47`）。此外 `971d5a94` 让 `TgGpuStopWorkerEx` 在汇合前关闭 DVFS 准入并取消平台事件（[worker.c:98](../windows/worker.c)）。这两处改动可能减少 worker 汇合超时，但没有实机数据，也没有涉及 NVDEC 和后端门等待。因此 0x116 #1 的失败点在日用基线下仍未定位，也不能算已修复。
- 原代码在 DockStop 失败时直接返回：有入口事件（phase 0）却没有返回事件，看上去像 DDI 卡住了。
- 另一项目截图中的 `0x119`/`0x8`，在本项目证据中未出现。全库扫描时，`0x119` 只在 [MEMORY_CEILING_REVIEW_20261220.md](MEMORY_CEILING_REVIEW_20261220.md) 的引述中出现。按[微软 0x119 文档](https://learn.microsoft.com/windows-hardware/drivers/debugger/bug-check-0x119---video-scheduler-internal-error)，参数一 `0x8` 是 `INVALID_NODE_MASK`：引发复位的节点没有设置自己的位。本驱动只上报 1 个节点（[query.c:183](../windows/query.c)），`DependentNodeOrdinalMask` 为 1（[adapter_reset.c:377](../windows/adapter_reset.c)），满足这一条件。本轮为此补了回归检查，但这不证明本机与截图问题有任何关系。

## 改动

| 值 | 名称 | 失败步骤 | 可能状态 |
| --- | --- | --- | --- |
| 0 | None | 未失败或尚未调用 | `0` |
| 1 | Guard | 适配器状态检查 | `0xC0000184` |
| 2 | DockStop | `TgGpuDockStop` | BUSY、IO_TIMEOUT、锁或关闭失败 |
| 3 | DisarmIsr | `TgGpuDisarmFaultIsr` | 其失败状态 |
| 4 | VideoGate | NVDEC `Video.Gate` 1 秒等待 | BUSY |
| 5 | VideoDispatch | NVDEC 持有 Video.Gate 后的 `DispatchGate` 1 秒等待 | BUSY |
| 6 | VideoClose | 解码器销毁、时钟释放或重新加锁 | 销毁状态或 BUSY |
| 7 | Backend | 后端未标注步骤的兜底值（当前无路径产生） | — |
| 8 | BackendArgs | 后端参数或所有权检查 | `0xC000000D` |
| 9 | StopWorker | worker 汇合 | BUSY 或等待失败 |
| 10 | DispatchGate | 后端 `DispatchGate` 1 秒等待 | BUSY 或等待失败 |
| 11 | WorkQueue | `TgGpuResetWorkQueue` | BUSY 等 |
| 12 | StopQueue | `TgGpuStopWorkQueue` | BUSY |
| 13 | Isolate | `TgGpuIsolateHardware` 失败，或已分离硬件未隔离 | BUSY、IO_TIMEOUT、DATA_ERROR、`0xC0000184`、`0xC00000A3` |

2026-12-26 起另有 14（DeferredRail）和 15（DeferredClock）。它们只随成功返回出现，表示隔离已读回、但电源轨或时钟镜像尚未归还，常驻状态字为 `0xC000009C`，见 [RESET_DEFERRED_RETURN_20261226.md](RESET_DEFERRED_RETURN_20261226.md)。下文关于“只出现在失败返回事件上”的描述以该文为准。

- [reset_backend.h](../windows/reset_backend.h) 定义 `enum tg_gpu_reset_site`。每次进入 ResetFromTimeout 都先清零，失败时先写状态、后写步骤。这两个常驻字位于非分页的适配器上下文中，由 `InterlockedExchange` 写入，CollectDbgInfo 用 `InterlockedCompareExchange` 读取。
- [reset_backend.c](../windows/reset_backend.c) 新增 `TgGpuResetBackendEx`，通过出参指明失败步骤。Suspend、Shutdown 和重启清理路径传入 NULL，不写复位字。[nvdec_adapter.c](../windows/nvdec_adapter.c) 新增 `TgNvdecAdapterStopEx`，`Stop`/`Shutdown` 的行为不变；测试夹具 `nvdec_inactive_fixture.c` 同步提供该符号。
- [adapter_reset.c](../windows/adapter_reset.c) 中，每条失败路径都经过 `reset_failed`：写入常驻字，发出 phase 1 返回事件，然后原样返回状态。DockStop 失败现在也有返回事件。成功路径和守卫失败路径的事件与原来一致。
- Event 8 v1 保持 64 字节，新增标志 `TgGpuTdrResetSiteValid = 0x2000`，只出现在失败的 reset_adapter 返回事件上，此时 `Result` 即为上表中的值。旧解码器遇到该标志会整条拒绝，不会误读。
- TGDB 增加尾部 v4（344 字节）：偏移 336 为 ResetSite，340 为 ResetStatus。缓冲区只有 336 字节时，写入 v3 前缀并把版本改为 3；只有 320 字节时，写入 v2 前缀，行为与原来相同。CollectDbgInfo 中不加锁、不分配内存、不访问 MMIO，这一点没有改变。
- [decode_recovery.py](../tools/decode_recovery.py) 输出 `reset_site`，并检查该字段只出现在失败的 reset_adapter 返回事件上、取值在范围内。[decode_debug_report.py](../tools/decode_debug_report.py) 接受 344 字节报告，输出 `reset_site_name` 和 `reset_status`；各尺寸只接受对应的版本。

## 测试

已在本机执行（gcc 15.2 替代 clang，开启 ASan/UBSan）：

- [test_reset_attribution.py](../tests/test_reset_attribution.py)：从树中切出实际的 `adapter_reset.c`、`reset_backend.c`、`nvdec_adapter.c` 片段、Event 8 布局和 `dispatch_wait.h`。外部被调函数换成按脚本返回的替身（[reset_attribution_model.h](../tests/reset_attribution_model.h)），共 22 个场景。逐个断言：
  - 返回状态完全一致；
  - 常驻步骤和状态正确；
  - phase 1 事件携带该步骤；
  - 完整调用顺序中不出现后续步骤；
  - 所有门都已释放；
  - 成功时围栏推进，失败时不推进；
  - 关闭跟踪时仍记录步骤；
  - 下一次成功会清除旧步骤。

  另外核对：未标注的调用方不写复位字；NVDEC 三个入口返回同一状态；依赖节点掩码（0x119/0x8 条件）；两个解码器的步骤名与 C 枚举一致。
- [test_debug_report.py](../tests/test_debug_report.py)：v4、v3、v2 按容量逐字节回退，且不写越界；解码器拒绝尺寸与版本不符、截断以及不合法的步骤标志。[test_recovery_decode.py](../tests/test_recovery_decode.py) 和其余主机测试照常运行。
- 修复前后对照（离线，与上面同一模型和场景，只替换生产代码片段）：18 个场景中，返回状态、围栏、锁和调用顺序全部一致，唯一差别是 DockStop 失败多了返回事件。
  - 11 条 BUSY 路径：修复前 ETW 只能分成 3 类（DockStop 无返回事件；NVDEC 阶段返回的 5 条；后端阶段返回的 5 条），修复后分成 9 类。
  - 16 条过守卫的失败路径：修复前可区分 8 类，修复后 14 类。
  - 修复前有 2 条失败路径没有返回事件，修复后为 0。
- 变异检验：10 个单点改动全部被测试发现，未改动的副本通过。改动分别是：
  - DockStop 失败时静默返回；
  - Video.Gate 超时标成 VideoDispatch；
  - 后端门等待超时不再映射为 BUSY；
  - 进入时不清旧值；
  - StopQueue 失败标成 WorkQueue；
  - 漏释放 Video.Gate；
  - worker 汇合超时后继续执行；
  - 解码器步骤名错位；
  - 成功事件带上步骤；
  - 依赖节点掩码去掉自身的位。
- 保留的两份 TDR ETW 摘要（[organic](tdr-recovery-e9981cfb/tdr-organic-etw-summary.json)、[fault ISR](tdr-fault-isr-1d7fcf5d/tdr-fault-isr-etw-summary.json)）共 18 条 TdrContract 记录，逐条对照契约，0 违例：
  - reset_adapter 成功后完成围栏等于提交围栏；
  - reset_engine 只在非空闲时失败；
  - 围栏单调；
  - 入口与返回成对。

未执行：

- ARM64 WDK/clang-cl 构建和 Windows 控制测试：本机没有 WDK。[test_context_windows.c](../tests/test_context_windows.c) 的新增断言未编译。
- 签名、部署、实机 TDR、真实 0x116、转储。
- 系统实际传给 CollectDbgInfo 的缓冲区大小（不足 344 字节时会回退）。

## 剩余风险与取证计划

1. 照片上的 0x116 参数仍然分不出是哪一步：新增信息只存在于 ETW 和 TGDB 中。本机转储写入不可用（SWITCH-CONTROLLED-CRASH-DUMP-MISSING-97176），所以首要任务是修复转储路径。在此之前，只有实时导出到主机的 ETW 会话（`--live-jsonl`）有机会在蓝屏前收到 phase 1 事件，而且不保证送达。
2. 待证假设：worker 的 DVFS 步骤在空闲时持有 DispatchGate，期间执行时钟和 PMIC 操作（[dvfs.c:647](../windows/dvfs.c)、[worker.c:38](../windows/worker.c)），每个挂起的 PMIC 请求最多等 1 秒（[platform_io.c:9](../windows/platform_io.c)）。新提交因此无法得到服务，引发 TDR；接着 NVDEC 停止或 worker 汇合在 1 秒内等不到，返回 BUSY。
   - 出现 VideoDispatch、StopWorker 或 DispatchGate，且 WorkerStage 为空闲：与该假设相符。下一步应给 DVFS 持门区域补一个常驻阶段字，再一次性验证。
   - 出现 WorkQueue 或 Isolate：指向队列服务或硬件隔离，与该假设不符。
3. 把“关闭 DVFS 准入、停止 worker”提到 NVDEC 停止之前，属于运行时顺序改动，目前没有证据支持，本轮没有做。是否要做，等步骤归因结果出来后再定，并且需要一次性实机验证。
4. 不调整时限，不禁用 TDR，不掩盖或改写返回状态。
