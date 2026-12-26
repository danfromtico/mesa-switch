# ResetFromTimeout：隔离已读回后的延迟归还（2026-12-26）

初版基于 `f8492741`，由 `fable/woa-audit-fixes-f849274` 分支提交。初版验证与合并前复核分开记录。两轮均未部署或操作 Switch。

**本轮没有证明任何一次历史 0x116 的根因。** 下面修的是代码中可以确定的一条路径：隔离已经读回，复位却仍然返回致命状态。[KMD160-STAGE2-STARTUP-TDR-156665](q35-faults-20261204/stage2-kmd160-startup-tdr-156665.json) 的 Param3 是 `STATUS_DEVICE_DATA_ERROR`，与这条路径的返回值相同，但那份照片没有模块基址和步骤记录，不能据此认定就是它。

## 依据

- `tg_gpu_power_down`（[t214_power.c](../platform/t214_power.c)）的顺序是：MC 排空 → 置 PMC 钳位并读回 → 置 CAR 复位并读回 → 恢复 CAR 时钟、PLLP_OUT5、MC_FLUSH → 归还电源轨。只有两次读回都通过之后，才可能返回 `TG_GPU_POWER_PMIC_ERROR`。
- `tg_gpu_clock_stop`（[t214_clock.c](../platform/t214_clock.c)）恢复的 13 个寄存器（GPCPLL、DVFS、SVOP 等）全部位于 `0x57000000` 起的 GPU 寄存器块内。钳位和复位生效后这些寄存器既不可达，也已被复位清掉；下一次冷启动由 `tg_gpu_power_up` 重新走一遍复位，`tg_gpu_clock_start` 遇到未清零的 PLL 会以 `BAD_STATE` 拒绝。
- 修复前，队列路径 `TgGpuResetContextWork` 在独立读回钳位和复位之前，就把 `PMIC_ERROR` 当作失败返回；时钟恢复失败则是在工作退休之后仍返回 `STATUS_DEVICE_DATA_ERROR`。空闲路径 `TgGpuIsolateHardware` 对这两种情况同样返回失败。按[微软文档](https://learn.microsoft.com/windows-hardware/drivers/ddi/d3dkmddi/nc-d3dkmddi-dxgkddi_resetfromtimeout)，ResetFromTimeout 返回非 `STATUS_SUCCESS` 时系统 bugcheck 并重启；本项目记录到的是 `0x116`，Param3 为返回的状态。也就是说，GPU 已被证明停止访问内存，系统仍然蓝屏。
- 同一模型下对未修改的 `f8492741` 的观察（见“修复前后对照”）还显示两处附带问题：
  - 复位重试时，对已钳位并处于复位的 GPU 做了 66 次寄存器访问（`tg_gpu_clock_stop` 不看 `Power.ready`）。
  - 重启被 `RestoreResult` 拒绝之前，预检已经再次声明了电源轨（`claims` 为 2、3）。
- 平台层 [platform_io.c](../windows/platform_io.c) 的 `failure()` 只锁存首个错误，不阻断后续请求；归还失败时 `RailClaimed` 保持，`RailOwnershipUncertain` 置位，之后成功的 RELEASE 会把两者清掉。因此重试的归还请求确实能送到供电方（仅为读码结论）。

## 契约

三件事分别有各自的证据，互不替代：

| 结论 | 证据 | 没有证据时 |
| --- | --- | --- |
| 隔离 | `tg_gpu_power_down` 读回钳位和复位，调用方再独立读回一次 | 复位失败，状态和步骤与修复前相同 |
| DMA 退休 | 隔离成立之后才释放在途工作、围栏和上下文引用 | 工作及其后备内存继续保留 |
| 可以重启 | 电源轨已归还（重试前再读一次钳位和复位）；时钟记录只在钳位和复位仍读回时才丢弃 | 重启在 `RestoreResult` 被拒绝，不声明电源轨、不加载固件、不启动硬件 |

- ResetFromTimeout 只回答“GPU 是否已停止访问内存”。隔离读回之后，电源轨没还掉或时钟镜像没恢复不再让复位失败。未归还的东西留在 `Power.owned`/`release_pending` 和 `Status.restore_result` 里，并以复位步骤 14（`DeferredRail`）或 15（`DeferredClock`）记录：常驻状态字为 `0xC000009C`，Event 8 返回事件带 `ResetSiteValid`。这两个值只随成功返回出现。
- `release_pending` 状态下再次调用 `tg_gpu_power_down`，只重读钳位和复位并重试归还，不写任何 GPU、CAR、PMC、MC 寄存器。任一读回不成立则返回 `RESET_ERROR`，电源轨继续持有，不回退到完整下电序列。
- RestartFromTimeout 和 D0 唤醒在预检之前先调用 `TgGpuResolveIsolatedHardware`。原有的重启守卫（`Power.owned`、`restore_result`）没有改动。
- 以下情况与修复前完全一致，仍然失败：MC 排空超时、钳位或复位读回失败、独立读回失败、各处 BUSY。挂起（suspend）仍如实报告未归还的电源轨。终态关机原有的“仅 PMIC 归还失败可放行”规则不变，只是现在有在途工作时也能走到这一步。
- 没有调整任何等待时限，没有关闭 TDR，也没有丢弃错误：原来由 DDI 返回值表达的两种情况，现在由常驻字、事件和重启前的门禁表达。

## 改动

- [t214_power.c](../platform/t214_power.c)、[t214_power.h](../platform/t214_power.h)：新增 `release_pending` 和只重试归还的分支。
- [submit_worker.c](../windows/submit_worker.c) `TgGpuResetContextWork`：`PMIC_ERROR` 且 `release_pending` 时继续做独立读回；读回通过即退休工作并返回成功。时钟恢复失败不再改写返回值，记录留在 `clock->owned`。只在 `power->owned && power->ready` 时访问时钟寄存器。
- [hardware.c](../windows/hardware.c)：`TgGpuIsolateHardware` 同样只在 GPU 仍上电时访问时钟寄存器；新增 `TgGpuResolveIsolatedHardware`。
- [reset_backend.c](../windows/reset_backend.c)：新增 `reset_hardware`，只用于 TDR 复位。`TgGpuRestartBackendEx` 的清理复位若留下未归还记录，`DiagRestartCleanup` 仍记为 `0xC000009C`。
- [adapter_reset.c](../windows/adapter_reset.c)：成功但有延迟归还时写常驻字并发返回事件；重启前先解决未归还记录。
- [reset_backend.h](../windows/reset_backend.h)、[diagnostic_events.h](../windows/diagnostic_events.h)、[decode_recovery.py](../tools/decode_recovery.py)、[decode_debug_report.py](../tools/decode_debug_report.py)：步骤 14、15 及其校验规则（成功返回只能带这两个值，失败返回不能带）。

## 初版测试（814d161e）

已在本机执行（gcc 15.2 经包装脚本替代 clang，`-Wall -Wextra -Werror`，ASan/UBSan）：

- [test_reset_isolation.py](../tests/test_reset_isolation.py)（新增）：切出实际的 `adapter_reset.c`、`reset_backend.c`、`hardware.c`、`submit_worker.c`、`work_queue.c`、`context.c` 片段，链接实际的 `t214_power.c` 和 `t214_clock.c`，运行在寄存器级模型上（[reset_isolation_model.h](../tests/reset_isolation_model.h)）。模型自己判定 GPU 是否被钳位并处于复位，并统计七类违例：访问已隔离的 GPU、未隔离时归还电源轨、未持有时归还、未隔离时释放内存、重复声明、未持有时解除钳位、持自旋锁做 I/O。
  - 35 个复位/重启流程，覆盖空闲、应用提交在途、分页操作在途三种负载，注入时钟恢复失败、归还失败 1 次/2 次/一直失败、两者同时、MC 超时、钳位或复位写不上、独立读回失败、重试前读回丢失、PLL 未被复位清掉、重启失败后的清理。
  - 另有终态关机 5 例、挂起 3 例、延迟归还之后的关机/停止 3 例，以及 `TgGpuResolveIsolatedHardware` 的守卫。
  - 全部通过，七类违例计数全为 0。
- [test_reset_attribution.py](../tests/test_reset_attribution.py)：32 条路径（新增 3 条延迟归还成功、7 条仍然致命的隔离失败）。
- `test_power.c`、`test_clock.c`、[test_debug_report.py](../tests/test_debug_report.py)、`test_recovery_decode.py` 及 `tools/build.py` 中其余主机测试：通过。全量主机测试 45 行通过记录，修复前为 44 行，多出的一行是新测试。
- 修复前后对照：同一测试以 `--tree <f8492741 副本> --observe` 运行，只报告不判定。46 个场景中 20 个结果相同，包括无故障的 3 个和“隔离未读回”的 11 个。其余 26 个的差别：

  | 场景类别 | 修复前 | 修复后 |
  | --- | --- | --- |
  | 仅时钟镜像未恢复 | 复位 `0xC000009C`（Isolate 或 WorkQueue） | 复位成功（DeferredClock），重启成功 |
  | 归还失败后恢复 | 复位 `0xC000009C` | 复位成功（DeferredRail；有在途工作时同一次复位内的重试即可成功），重启时重试归还后成功；空闲路径连续失败两次时第一次重启被拒绝，第二次成功 |
  | 归还一直失败 | 复位 `0xC000009C` | 复位成功，重启 `0xC000009C`（RestoreResult），未重新声明 |
  | 重启前钳位或复位读不回 | 复位 `0xC000009C` | 复位成功，重启 `0xC000009C`（RestoreResult） |
  | PLL 未被复位清掉 | 复位 `0xC000009C` | 复位成功，冷启动在 StartHw 拒绝 |
  | 两种失败叠加后重试复位 | 访问已隔离 GPU 66 次 | 0 次 |
  | 重启失败且其清理复位未能归还 | 再次重启在 Guard 被拒绝 | 再次重启时重试归还后成功 |
  | 挂起时时钟镜像未恢复 | D3、D0 均 `0xC000009C` | D3 仍 `0xC000009C`，D0 成功 |
  | 终态关机、有在途工作、归还失败 | `0xC000009C`，未隔离 | 成功并移交电源轨 |

  表中凡是重启被拒绝的情况，在 TDR 流程里都是 RestartFromTimeout 失败。按[微软文档](https://learn.microsoft.com/windows-hardware/drivers/ddi/d3dkmddi/nc-d3dkmddi-dxgkddi_restartfromtimeout)，它返回非 `STATUS_SUCCESS` 时系统同样 bugcheck 并重启。所以下面三类没有变得可恢复，只是蓝屏从复位阶段推后到重启阶段，并留下步骤记录：

  - 到第一次重启为止的归还尝试全部失败。空闲路径共 2 次（复位 1 次、重启 1 次），有在途工作时共 3 次（复位 2 次、重启 1 次）。
  - 重启前钳位或复位读不回。
  - PLL 未被复位清掉。这一类要走到冷启动才被拒绝，此时电源轨已经重新声明。

  前两类在重启被拒绝之前不访问 GPU，也不重新声明电源轨。TDR 流程里本轮真正能恢复的是：仅时钟镜像未恢复，以及归还在上述次数内成功。模型里“第一次重启被拒绝、第二次成功”的场景（`idle-rail-twice`、`idle-clock-unreadable`、`idle-restart-fails`）只说明记录没有丢，只在系统会再次调用重启时才有意义，例如 D0 唤醒。

- 变异检验：17 个单点改动全部被测试断言发现，逐项确认是断言失败而非编译失败。改动包括：重启前不解决记录、解决时直接清记录、复位放行任意 DATA_ERROR、队列路径跳过独立读回、队列路径放行任意下电错误、两处时钟访问去掉上电判断、丢弃时钟记录前不读回、放行任意所有权状态、重试归还前不读回、关机放行前不读回、延迟归还不记录、清理错误不上报、挂起也放行、预检先于解决、停止时丢掉电源轨持有记录、允许在已持有的电源轨上冷启动。

未执行：

- ARM64 clang-cl/WDK 构建和全部 `*_windows.c` 控制测试：本机没有这些工具。[test_hardware_windows.c](../tests/test_hardware_windows.c) 新增的 `TestResetDeferred` 和 [test_context_windows.c](../tests/test_context_windows.c) 新增的夹具函数及 4b 段只做过逐行推演和替身声明下的语法检查，**没有编译，也没有运行**。
- 签名、部署、实机 TDR、ETW 和转储。

## 合并前复核

对初版追加 6 个重试场景，复现了 10 处断言失败。空闲和提交在途两条路径都可能再次归还已释放的电源轨。钳位已生效而复位位没有置位时，重试仍会访问 GPU。叠加时钟恢复故障的场景记录到 68 次不可达寄存器访问。

- 发起钳位之前清除 `Power.ready`。通道、执行引擎、时钟和诊断驱动的清理路径在重试时不再访问已经钳位的 GPU。MC 排空失败仍然保留工作和内存。
- 如果归还已成功、独立读回失败，`proof_pending` 保留资源所有权。重试只读取 PMC 和 CAR，不重复写寄存器或归还电源轨。若归还本身失败，仍按 `release_pending` 处理。
- 再次复位时重新核实隔离，冷启动时拒绝全 1 的无效读数。只有明确标记的归还失败和 `TG_GPU_CLOCK_READBACK_ERROR` 可延迟处理。未知时钟错误不会被清除。
- Clang 和 ASan/UBSan 主机模型通过 41 个复位与重启流程，另有 11 个关机、挂起和停止场景。34 条复位返回路径通过，补测了未标记的电源轨和未知时钟错误。原来的 6 个重试问题场景均通过。
- 用 Windows 10.0.26100 头文件及 ARM64 WDK 库交叉编译、链接内核库、18 个 Windows 测试程序以及显示、渲染和诊断驱动。没有运行 Windows 程序、组装固件包、签名或部署。

## 尚需实机验证

1. 供电方（SwitchFan/Fan33 一侧）在一次失败或超时的 `RELEASE_RAIL` 之后，对重复的 `RELEASE_RAIL` 如何处理，包括令牌是否仍然匹配，以及“实际已释放但回报失败”的情形。
2. 电源轨为 EMC 保留时，GPU 复位是否确实清掉 GPCPLL 寄存器。若没有，冷启动会在 StartHw 以 `BAD_STATE` 失败，方向是安全的，但恢复不了。
3. RestartFromTimeout 返回失败后 Windows 的实际表现。文档写明同样致命（见“修复前后对照”表后的说明），实机上没有观察过，包括 bugcheck 代码和参数。
4. 时序：有在途工作且归还一直失败时，一次复位内会有两次归还尝试，每次受平台层 1 秒时限约束；重启时还有一次。
5. D3 失败之后 dxgkrnl 是否还会发 D0。[微软文档](https://learn.microsoft.com/windows-hardware/drivers/ddi/dispmprt/nc-dispmprt-dxgkddi_set_power_state)写明 DxgkDdiSetPowerState 不应失败，没有说明失败之后的行为；挂起时返回失败是本轮之前就有的做法，本轮没有改变 D3 的返回值。

## 剩余风险

- 挂起时归还失败，D0 仍在 `Guard` 被拒绝，适配器停在 Suspended。
- 延迟归还之后若收到 StopDevice，`TgGpuStopHardware` 会释放已隔离 GPU 的后备内存并返回 `0xC000009C`，电源轨仍记在 `Power.owned` 和平台层；之后由 `TgGpuClosePlatform` 记入未决电源轨台账。这条链在主机模型中只覆盖到 `TgGpuStopHardware` 和“不允许在其上冷启动”，`TgGpuDdiStopDevice` 和台账部分是读码结论。
- 模型不包含 Windows 内核、Dxgkrnl、调度器、真实时序、SPB、固件和 GPU。
