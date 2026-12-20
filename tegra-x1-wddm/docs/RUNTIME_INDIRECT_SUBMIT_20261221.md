# 运行时队列上的间接提交（2026-12-21）

范围：NVK Windows 后端、tgd3d 运行时传输、KMD 捕获路径的源码修复与主机回归。
本轮未接触实机，没有部署、浏览器运行或 GPU 执行证据。

## 已证实的缺陷

1. tgd3d 给所有 NVK 支持的 D3D11.1 DDI 和 WDDM 2.0 DDI 设备使用运行时队列：
   上下文由 D3D runtime 创建，提交通过 `pfnSubmitCommandCb` 完成
   （`src/nouveau/tgd3d/tgd3d_device.cpp:405`）。前提是 runtime 提供了所需回调。
   桌面默认的 FL11_0 和 WebGL 启动器的 WDDM2/FL11_1 应用级启用都属于这一范围。
2. 在这种模式下，旧代码 `win_ctx_exec_indirect()` 对每个间接 GPFIFO 包都直接返回
   `VK_ERROR_FEATURE_NOT_PRESENT`，报错为 “The D3D runtime submit callback cannot carry
   indirect parameters”（基线 `5b22548e` 的 `nvkmd_windows_queue.c:438`）。
   KMT 自有队列走 `D3DKMTSubmitCommand`，可以携带同样的包。
3. GM20B 是 Turing 之前的架构。在这类硬件上，NVK 遇到以下情况会生成间接包：
   - 带计数缓冲的 `vkCmdBeginTransformFeedbackEXT`（`nvk_cmd_draw.c:6143-6150`）。
     tgd3d 在绑定了 SO GS 和 SO 目标时，每个 draw 都会这样调用（`tgd3d_draw.cpp:1053-1057`）。
     ANGLE 的 D3D11 后端用 stream output 实现 WebGL2 transform feedback。
   - DrawAuto（`nvk_cmd_draw.c:5785-5796`）。
   - DrawInstancedIndirect 和 DrawIndexedInstancedIndirect（`nvk_cmd_draw.c:5438,5553`）。
   - DispatchIndirect（`nvk_cmd_dispatch.c:676`）。
4. 后果链：
   - 旧代码返回错误后，`nvk_queue_submit()` 调用 `vk_queue_set_lost("Submit failed")`（`nvk_queue.c:610`）；
   - tgd3d 的 `QueueSubmit2` 随之失败，设置 `uncertainSubmit`，并报告 `DXGI_ERROR_DEVICE_REMOVED`（`tgd3d_cmd.cpp:929-934`）；
   - 对 WebGL2 页面而言，这表现为 WebGL 上下文丢失或 GPU 进程重建。

   这是确定性的设备移除，不是挂起：失败的提交不会排入等待。

## 修复

- `vk_wsi_win32_runtime.h`：传输版本升为 2，新增 `submit_payload`。
  它接收 NVK 已经序列化好的私有数据，即请求头、可选的间接描述和命令字。
- NVK：运行时上下文改为把与 KMT 路径字节完全相同的载荷交给 `submit_payload`。
  `nvkmd_windows_set_runtime()` 要求该回调存在，并继续精确匹配版本号。
- tgd3d：`submit_payload()` 按 NVK `tg_native_payload_command_bytes()` 的规则检查完整跨度，
  再把原载荷作为 `pPrivateDriverData` 转交，不复制。其余参数如下：
  - `Commands` 为前缀 VA，`CommandLength = command_bytes`，与 `D3DKMTSubmitCommand` 相同；
  - 与线性提交共用同一个上下文锁和 `RenderCBSequence` 计数。
- KMD 不改动：
  - `TgGpuCaptureCommandSnapshot()` 已对任意虚拟上下文接受版本 2；
  - `context.c` 给应用上下文预留的私有数据空间是 `TG_GPU_QUEUE_ENTRY` 加请求头、间接描述和 64 KiB。
  D3D runtime 创建的上下文也走这一分支。
- 以下内容不变：
  - FL11_0 桌面默认和应用级 WDDM2/FL11_1 启用；
  - KMT 路径；
  - 线性提交的字节；
  - KMD 校验；
  - 超时、TDR、频率和全局开关。

## 主机验证（非 GPU）

`tegra-x1-wddm/tests/test_runtime_indirect_submit.py` 已加入 `tools/build.py` 主机段。
它用生产源码构建三段程序，全部使用 ASan/UBSan：

1. NVK 段：`win_ctx_exec()`、`win_ctx_exec_indirect()` 与真实的 `exec_transport.h`、
   `indirect_payload.h`、`native_payload.h`。
   - 6 个场景：线性合并、SO 恢复、DrawAuto、两种间接绘制、DispatchIndirect；
   - 每条路线 10 次提交，其中 5 次线性、5 次载荷；
   - 运行时路线与 KMT 路线逐字节一致；
   - 失败、参数缓冲失效、映射失败都能传播，且不泄漏引用、映射或分配；
   - 畸形前缀在两条路线上都被拒绝，包括 `test-win32-sync.c` 用到的同一组字。
2. tgd3d 段：生产 `submit()`、`submit_payload()`、上下文守卫和 `result()`。
   - 按顺序重放 NVK 记录，两类提交共用一个序号；
   - 载荷按原指针转交，`CommandLength` 等于 `command_bytes`；
   - 28 个畸形、越界或无主令牌的情况在回调前被拒绝，且不消耗序号；
   - 最大 64 KiB 的情况可以通过；
   - runtime 回调失败映射为 `DEVICE_LOST` 或 `OUT_OF_HOST_MEMORY`；
   - 4 个线程在 2 个上下文上提交 800 次，回调按上下文串行。
3. KMD 段：生产 `TgGpuCaptureCommandSnapshot()` 与 `core/command_stream.c`。
   - 按 dxgkrnl 的映射，把 tgd3d 回调参数转成 `DXGKARG_SUBMITCOMMANDVIRTUAL`；
   - 10 次提交（5 次间接，其中 1 次含 QMD）全部被接受，快照与 KMT 路线一致；
   - 20 个错误形态被拒绝：错误 DMA 长度、截断私有数据、空间不足的上下文、版本误标。

运行结果：

- `--baseline 5b22548e3f9e`：5 个间接场景在运行时上下文上全部返回 `VK_ERROR_FEATURE_NOT_PRESENT`，
  KMT 上下文正常提交。
- 正常路径保真：10 次 KMT 提交与基线完全相同；基线已接受的 3 次运行时提交不变。
- 变异测试：10 个变异全部被检出（NVK 4 个、tgd3d 5 个、KMD 1 个）。
- 现有测试：`test-runtime-fallback.py`、`test-runtime-submit-scratch.py`、其余 tgd3d 主机测试、
  `test-exec-transport`、`test-native-payload`，以及 `build.py` 主机段都通过。
  `build.py` 在缺少 `clang-cl` 处按预期停止。
- 未运行：
  - `test-display-primary.py` 仅因 gcc 特有的 `-Werror` 警告无法编译。它不读取本次修改的文件。
  - `test-win32-sync.c` 与 `runtime_queue_contracts.cpp` 的更新需要 Windows SDK 或 WDK，
    本机无法编译。前者的期望已由 NVK 段用同一组字验证。

## 与历史故障的关系（未证实）

- 现有 WebGL 记录没有说明页面是否使用 transform feedback。`browser-fixture.html` 不在仓库中。
  记录里也没有 tgd3d 提交失败或 device-removed 痕迹。
  因此不能断言所有者遇到的 Edge 崩溃就是这个缺陷。能确定的只有：使用 transform feedback 的
  WebGL2 页面，以及使用 DrawAuto、间接绘制或间接分派的 D3D11 程序，在旧代码上必然被移除设备。
- 135785 的“第一次通过、第二次冻结”不符合本缺陷：本缺陷在每次启动的第一个相关操作上必然发生。
  该次冻结的形态是 KMD 侧提交已排队未完成：fence 10489、ctx 44、Status 259、Polls 0。
- 0x133 DPC watchdog（134176、134606、135344、136146）和 Kernel-Power 41
  （141788/141862/141932）发生在内核层或整机层。UMD 侧的设备移除不能解释它们，这些故障仍然开放。
- 本缺陷位于 NVK Windows 提交适配和 tgd3d 运行时传输，不在 NAK 编译器内。
  这与所有者记录的出现时间（FL11_1 与 NAK/NVK Windows 适配之后）一致，但时间先后不等于因果。

## 需实机确认

1. 用 WDDM2/FL11_1 启动器打开使用 transform feedback 的 WebGL2 页面，确认：
   - 不再出现设备移除；
   - `TGD3D_TRACE_RUNTIME_TRANSPORT` 出现 `(10 << 32) | count` 记录，结果为 `S_OK`；
   - KMD 接受版本 2 的私有数据。
2. 在 FL11_0 默认路径下，通过 tgd3d 分别验证 SO 加 DrawAuto、DrawInstancedIndirect 和
   DispatchIndirect 的像素与完成情况。
3. 回归检查 DWM、Explorer 和既有 D3D11 场景。它们只使用线性提交，字节不变。
4. 重复启动和关闭浏览器。本修复不针对 135785 类冻结，需要单独判断。

## 残留风险与部署要求

- NVK（`libvulkan_nouveau.dll`/`tg_nvk_*.dll`）与 tgd3d（`TegraGpuD3DVk.dll`/`tg_d3d_*.dll`）必须来自同一构建。
  传输版本精确匹配，任何一方不匹配都会让设备创建失败，而不是错误调用。KMD 无需更换。
- runtime 对 `PrivateDriverDataSize` 的实际上限尚未在实机上用版本 2 测量。
  线性路径已经携带 16 B 加最多 64 KiB，版本 2 只多 16 B。
  如果 runtime 拒绝，结果仍是 `DEVICE_LOST`，与旧行为相同，不会引入新的挂起路径。
- 主机场景的推送字按 NVK 的 Windows 发射代码手工构造，不是 `nvk_cmd_buffer` 录制的输出。
  KMT 路线上的同类包已有实机记录（`DXVK_GAMES.md`）。

## 合并前复核

队列回退测试原先将接口版本写死为 1。现在直接读取生产头文件中的版本号，并在运行时队列被采用时检查版本 2 和末尾的 `submit_payload` 回调。21 个队列初始化与回退用例、6 种间接提交场景和 10 项变异检查全部通过。以上用例覆盖主机上的提交路径，浏览器 WebGL 和实机 GPU 仍待验证。
