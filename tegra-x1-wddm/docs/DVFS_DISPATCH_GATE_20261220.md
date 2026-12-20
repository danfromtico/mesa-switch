# DVFS 不再持 DispatchGate 做 PMIC I/O（2026-12-20）

本轮修复的是 0x116 复位失败相关的运行时同步缺陷。修复用生产函数和可控线程交错做了修复前后对照，未上实机。下文分开写已证明的代码缺陷、与历史蓝屏的关联，以及仍需真机确认的部分。

## 1. 缺陷（已用生产代码复现）

1. **DVFS 持门跨 PMIC 事务。**
   - worker 空闲时执行 `step_clock`。旧代码从取得 `DispatchGate` 起一直持有到 `tg_gpu_clock_set_rate` 返回，其间包括 V-up、V-down、读回和 reconcile，最多约 8 次 PMIC 事务。
   - 每次 PMIC 事务都走 `TgGpuPlatformRequest`。挂起的 IRP 最多等 1 秒（`platform_io.c` 中的 `TG_PLATFORM_TIMEOUT_100NS`）。
   - 下面三处等同一把门，预算都是 1 秒：
     - 提交 DDI：`submit_ddi.c:33`。超时后丢弃这次提交并请求恢复，也就是 TDR。
     - NVDEC 停止：`nvdec_adapter.c:183`。
     - 复位后端：`reset_backend.c:74`。

     后两处超时都返回 BUSY，ResetFromTimeout 随即失败，即 0x116。
   - 由此形成的链条是：一次慢的稳压器写 → 提交被丢弃，引发 TDR → 复位等门得到 BUSY → 0x116。这就是先前台账中的 H6。
2. **门争用会终止 worker。**
   - `step_clock` 等门 1 秒超时，返回 `STATUS_IO_TIMEOUT`，worker 循环随即 `break`（`worker.c:42`）。
   - 结果是队列被置为失败并暂停，同时请求恢复。可此时并没有 GPU 工作，也没有任何故障。门的另一个持有者只是正常地多占了一会儿，比如 NVDEC 解一帧、坞站切时钟或提交准入。
3. **复位等待期间仍会发起新的 DVFS 步骤。**
   - ResetFromTimeout 依次执行 DockStop、DisarmFaultIsr、NVDEC 停止，然后才到后端。DVFS 准入（`Dvfs.Configured`）要到后端的 StopWorker 才关闭。
   - 在此之前，worker 仍可能开始一次新的时钟或 PMIC 步骤，拖住随后的 worker 汇合（预算 1 秒）。

## 2. 修复（生产代码）

- `platform/t214_clock.c`：把时钟切换拆成 `begin_rate`（仅 V-up）、`program_rate`（仅 PLL 编程、计数校验和回滚，无 PMIC）、`finish_rate`（仅 V-down）三步。
  - `set_rate` 就是这三步依次执行。原有测试未改动，全部通过；同一升降序列下，寄存器文件、轨电压和时钟状态逐字节相同。
  - 在 begin 之后、program 之前，轨电压总不低于新旧两个频点的需求，所以放弃一次已开始的切换是安全的，无需撤销。
  - 如果 begin 之后时钟或轨电压有变化，program 返回 BAD_STATE，且不访问寄存器。
- `windows/dvfs.c` `step_clock`：
  - 先在自旋锁下做一次空闲快照，用的是与门内相同的谓词。通过后执行 begin，然后取门，在门内只执行 program，释放门后再 finish，并应答或拒绝 EMC 投票。
  - 门等待超时（另一持有者）与引擎忙同样处理：设置 `ClockRetryDueUs` 后返回 SUCCESS，不再结束 worker。Stop（CANCELLED）和门损坏（UNSUCCESSFUL）仍照原样返回。
  - 若 Stop、复位、挂起或恢复请求已关闭本代（`clock_closing`），PLL 步骤之后不再发 PMIC 或 EMC 请求。留下的较高轨电压对较低频率是安全的，由后端在汇合 worker 之后下电。
- `windows/adapter_reset.c`：ResetFromTimeout 通过入口检查后，在 DockStop 之前关闭 DVFS 准入。StopWorkerEx 和 IsolateHardware 原有的关闭保留不变，重启时由 `TgGpuDvfsAttach` 重新挂接。

没有加大任何超时，没有关闭 TDR 或 DVFS，没有改动频率表和电压表，也没有吞掉真实错误：轨电压无法核实时仍返回 DATA_ERROR，并走恢复路径。

## 3. 修复前后对照（可复现）

`tests/test_dvfs_gate_threads.py` 从源码切出生产代码编译：`dvfs.c` 的 `step_clock` 及 EMC 辅助函数、`dvfs.h` 的 `TG_GPU_DVFS`、`worker.c` 的线程循环、`dispatch_wait.h`、`t214_clock.c`。运行时用真线程，PMIC 写可以挂起到测试放行为止。加 `--baseline REV` 时，用 REV 的源码编译同一套场景，并改用修复前的期望值。

```
python3 tests/test_dvfs_gate_threads.py --cc gcc --out <dir>                     # 修复后
python3 tests/test_dvfs_gate_threads.py --cc gcc --out <dir> --baseline 5b22548e3f9   # 修复前
```

| 场景 | 修复前 5b22548e3f9 | 修复后 |
| --- | --- | --- |
| worker 卡在 V-up 的 PMIC 写中，提交侧和复位侧等门 | 两处均为 `0xc00000b5`（IO_TIMEOUT），共等 2000 ms；持门期间发生 PMIC 事务 2 次 | 两处立即成功（0 ms）；持门期间 PMIC 事务 0 次；放行后切到 768 MHz / 800 mV，EMC 应答 1 次 |
| 另一持有者占门超过 1 秒，此时有一次降频 | worker 退出；队列 Failure 为 IO_TIMEOUT 并暂停；请求恢复 1 次 | worker 存活，未请求恢复；门释放后完成 460.8 MHz / 590 mV |
| PLL 步骤中准入被关闭 | 之后仍有 3 次 PMIC 事务，并发出 1 次 EMC 应答 | 之后 0 次 PMIC 事务，0 次应答；轨电压保持 800 mV |
| 时钟不变时有 EMC 投票待应答 | 平台请求在持门期间发出 | 测量在门内，应答在门外 |
| 恢复请求已暂停队列 | 不做 PMIC（门内谓词拒绝） | 不做 PMIC，也不取门 |
| Stop 与持门同时发生 | CANCELLED | CANCELLED（延后处理只针对超时） |

此外，6 个单点变异在工作区之外的临时副本中逐一运行，全部被该测试检出：

- 超时重新变为致命；
- 去掉 closing 判断；
- 去掉门前空闲快照；
- finish 放回门内；
- EMC 应答放回门内；
- 门内追加一次 PMIC 读。

`test_reset_attribution` 在 DockStop 处记录 `Dvfs.Configured`。22 个复位路径都要求它在第一处有界等待之前已为 0，只有入口检查失败的路径保持 1。把 `adapter_reset.c` 换回修复前版本后，这两条检查共失败 28 次。

`test_clock.c` 新增的拆分边界测试覆盖以下几点：

- PMIC 只出现在 begin 和 finish 中；
- V-up 后放弃切换，下一次无需再做 V-up；
- 切换记录过期时 program 拒绝执行，且不访问寄存器；
- 升频计数失败时回滚 PLL 并保留已升高的轨电压。

## 4. 与历史蓝屏的关联（未经实机证实）

- 这组修复切断了 H6 链条，同时消除了“门争用把 worker 变成 TDR”的路径。
- 本机台账中有 `SWITCH-I2C5-033-TIMEOUT-158870`：I2C5 在地址 0x33 记到一次超时，0x33 正是本路径写的 GPU 轨 PMIC。还有 `GM20B-TDR-RESTART-IOSTATUS-PREFLIGHT`（I2C5 仲裁丢失）。两者都说明慢事务或失败事务确实出现过，但**没有一次蓝屏能凭现有资料唯一归因到 H6**。
- 实机上能区分 H6 的信号：TGDB v4 的复位步骤（5b22548e）显示 VideoDispatch、StopWorker 或 DispatchGate，且 WorkerStage 为空闲。
- .160 那次 0x116（DATA_ERROR）仍无法区分是 Isolate 失败还是重启失败，本轮没有改动该路径，包括 `restore_result` 与 PMIC 下电相关的部分。

## 5. 残留风险与缺口

- WDK 和 clang-cl 不在本机，`test_dvfs_windows.c` 只按新语义修改了两处期望，没有运行：
  - 门超时现在返回 SUCCESS；
  - Stop 在门处被观察到时，门前已有 1 次 V-up 写，PLL 未动，投票未应答。

  驱动也没有用 WDK 编译。
- 复位开始时，如果 worker 正处在**一次**门外 PMIC 事务中，worker 汇合仍可能超过 1 秒。本轮把这种情况限制为至多一组进行中的事务，且不再由它引发 TDR，但没有中止进行中的 IRP。
- 有三点保持不变：
  - `work_queue.c` 的服务路径等门超时后，仍会结束 worker；
  - `TgGpuDvfsAttach` 等门超时后，本代不启用 DVFS；
  - 挂起路径对门外 PMIC 事务只能依靠 StopWorker 汇合。门外 PMIC 并非本轮新增，原有的 `poll_platform_state` 就在门外。
- 门前 V-up 之后，如果引擎变忙，轨电压会暂时高于当前频率所需，直到下一步完成。这是安全方向，功耗略升。

## 6. 合并前复核

复位可以在策略计算后、升压前关闭调频，也可以在降压写入期间关闭。前一种情况现在会在升压前退出。后一种情况会在电压读回后重新检查关闭状态，避免用操作前的状态应答 EMC。拒绝投票时，先恢复上次确认的投票和电压下限，再向平台报告失败。Windows 测试同时检查首次报告和重试时的状态，并要求应答和失败报告都在释放 DispatchGate 后发出。

新增的两种关闭时序通过主机线程测试。使用 WDK 和 SDK 10.0.26100.0 交叉编译了 ARM64 内核库和 18 个 Windows 测试程序。18 个程序均在 Unicorn ARM64 模拟器中返回 0，Win32 输出、进程退出和内存分配由测试环境模拟。尚未在 Windows 上运行，历史蓝屏仍需同机复测。
