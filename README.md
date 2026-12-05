# Mesa Switch for Windows ARM64

This repository contains the GM20B WDDM kernel driver, the `tgd3d` Direct3D user-mode driver and the Mesa NVK Vulkan driver for Windows 11 ARM64 on Nintendo Switch. On the tested Switch Lite configuration, DWM uses `tgd3d` from the `tgd3d-vulkan` branch to render through NVK on the Tegra X1 GPU. This configuration uses WinX firmware and ACPI tables. The companion Windows driver project supplies its board drivers and NVDEC clocks. [WinX firmware](https://github.com/ruje0504-2/winx) · [Windows board drivers](https://github.com/ruje0504-2/Windows-for-Switch-Drivers)

## Game progress

**PAL4 (Chinese Paladin 4 / 仙剑奇侠传四)** now starts and reaches a game scene
on the tested Switch Lite. **Warcraft III** reaches a map through Mesa NVK on
GM20B. **Frame rates still need optimization**: CPU/D3D translation overhead
and NVK/KMD driver performance remain to be distinguished. PAL4 game audio
also remains unresolved. [Game results and remaining work](tegra-x1-wddm/docs/game-runs-20261127/README.md).

## Hardware status

### Switch Lite (HDH-001): selected daily GPU baseline

The owner confirmed acceptance of **KMD 0.1.0.161 (`5b390fa9`) and tgd3d
`4358074b`**, and waived the remaining workload suites on December 4, 2026.
The source integration is `4f6d7dfa`. One-use activation **159314** reached
**11/11 Code 0**; DWM/Explorer responded with six matching native module
paths and full hashes. All **26 files and four directories** passed explicit
ACL checks, and the ICD JSON points into the selected permanent directory.
Permanent boot **159404** also reached **11/11 Code 0**, with matching desktop
modules and all 30 ACL objects. Permanent permission is active; trial tokens
and the trial bookmark are absent. The recorded interval has no abnormal
events. [Permanent readback](tegra-x1-wddm/docs/owner-baseline-20261204/permanent-readback.json).
[Owner selection](tegra-x1-wddm/docs/owner-baseline-20261204/qualification.json) ·
[Current baseline](tegra-x1-wddm/docs/graphics-baseline.json)

After the owner reported a manual restart, boot **159477** retained **11/11 Code 0** and permanent permission. **85 temporary tasks and all three task temp directories were removed** after a SHA-256-verified host archive. Pacecar, Switch Power and WindowsUpdateLock remain. [Final readback](tegra-x1-wddm/docs/owner-baseline-20261204/owner-restart-readback.json) · [Cleanup](tegra-x1-wddm/docs/owner-baseline-20261204/cleanup.json)

| Component | Implementation / entry | SHA-256 prefix |
| --- | --- | --- |
| WDDM kernel driver **0.1.0.161** | Integrated event-driven DVFS and WDDM 2.6 repairs | `db7d5743d288` |
| tgd3d **4358074b** | Complete ARM64X with native ARM64 and ARM64EC implementations | `442910bd889c` |
| NVK native ARM64 | `tg_nvk_arm64.dll`, reused accepted implementation | `c119460f005b` |
| NVK x64 / ARM64EC clients | ARM64EC implementation in `tg_nvk_x64.dll` | `f2a8739e4e50` |
| NVK system entry | Existing ARM64X routing `libvulkan_nouveau.dll` | `3ca2d9eb0fdf` |
| Private x86 tgd3d / NVK | Existing private ICD entry | `85f93a0ce204` / `cccce2d2d9bd` |

This is **owner-confirmed acceptance**, not a measured D3D9Ex 5/5 pass or a
proven same-clock FTE performance improvement. The standalone KMD 161 graphics
matrix and remaining ABI/game checks were waived. All **86 fault records**
remain, including **75 open faults**: historical `4358074b` watchdog/restart
observations and the SIO 0.2.8.0 War3 restart are not closed by this decision.
[Complete fault ledger](tegra-x1-wddm/docs/open-faults.json) · [Next queue](NEXT_QUEUE.md)

The platform baseline is SD 0.5.1.12, SIO 0.2.8.1, I²C 1.0.0.12, Fan 1.0.0.38
and the retained Stage 1 v2 drivers/Pacecar. SD dump capture remains unverified
and was waived; I²C boot159040 still recorded one `0x3C` timeout. SIO idle RX
no longer uses high-resolution slices, but new steady-idle/War3 interrupt-rate
measurements were waived. [Platform acceptance table](https://github.com/ruje0504-2/Windows-for-Switch-Drivers/blob/e48c732002eff7a9ba7c5fddab8159c932818654/README.md)

Prior Q35/KMD158 measurements remain in the [original qualification](tegra-x1-wddm/docs/q35-desktop-0x133-20261203/qualification.json).
The earlier War3/FTE and Q27 results belong to their original packages.
DC column scan, four-direction transitions, dock/DP output and unresolved
interactive cases retain their previous status; the owner selection does not
supply new physical-display evidence.

### FL11_1 exposure and the open WebGL fault

Desktop and ordinary application processes default to **FL11_0**, without
advertising the WDDM 2.0 / DXGI 1.4 path. FL11_1 implementation remains in the
source. The supplied manual WebGL launcher opts only its child environment in
with `TGD3D_WDDM20_APPLICATION=1` and `TGD3D_FL11_1_APPLICATION=1`; it uses a
separate browser profile and does not change machine or user settings.
The installed desktop launcher was not updated or run during this closing task.

**WebGL freezing/watchdog failures remain open.** The owner reports that they
appeared after FL_11.1 and NAK/NVK Windows adaptation. This chronology does not
establish the introducing commit or causal subsystem. **“Complex concurrent
shaders overwhelm NAK” remains an unproven hypothesis.** Investigation is
deferred until the driver is more complete; WebGL was not rerun for this selection.
[Open faults](tegra-x1-wddm/docs/open-faults.json) ·
[Recorded limitations](tegra-x1-wddm/docs/mpo-disabled-20261201/qualification.json)

At the owner's request, the roughly 12 GB local DC historical evidence directory
was deleted to recover disk space. Tracked fault summaries, their existing hashes,
and the current/previous rollback packages remain. Deleted raw ETL and old build
artifacts are not represented as still available.

### Initial Switch, revised Switch and OLED

The GPU source is shared across Icosa (T210), Iowa, Hoag and Aula (T210B01),
with board and power differences kept at their corresponding interfaces.
The companion WinX preparation prefers **SwitchFan + SPB** and retains the
existing **SwBatt** route as an alternative. Conflicting owners of the same
I2C/power endpoint must not run together. Local builds and source-based board
integration do not establish hardware support for an untested model; the Lite
qualification above does not qualify Icosa, Iowa or Aula or the new WinX
peripheral packages.

OLED contributors [Tsunami714!](https://github.com/Tsunami714a) and
[DanilKhmyrov](https://github.com/DanilKhmyrov) supplied independent bring-up
results. The November 30, 23:40 report, based on merging `3bd9dcba12c` at
`55569987d88`, reports GPU DWM, successful hardware D3D11 creation at FL11_0
and correct Clear pixel readback. It attributes the reported Code 43 to an
unarmed one-use boot permission. That report also records one process-exit hang
in three tests. The owner subsequently reported a smooth SwBatt desktop after
the `step.log` fix; the earlier stutter should not be attributed to SwBatt itself.
These are contributor/owner observations, not OLED acceptance performed with
this Lite. Historical hangs and the separately reported `0x10E` bugcheck are
retained in the port records.
[Earlier OLED review](tegra-x1-wddm/docs/OLED_WDDM_QUERY_REVIEW_20261127.md) ·
[Contributor repository](https://github.com/DanilKhmyrov/windows-switch)

### Switch Lite feature tests

| Area | Result on the build linked for each test |
| --- | --- |
| Desktop and internal panel | The fixed 90° desktop uses GPU prerotation and row scan, with a 1280×720 desktop on the native 720×1280 panel. The mode persisted across restart. An ordinary DWM window passed move, resize, minimize, restore and close checks. DC column scan and reliable switching between all four orientations remain open. [Display baseline](tegra-x1-wddm/docs/ROW_SCAN_BASELINE_20261116.md) · [Window checks](tegra-x1-wddm/docs/VKCUBE_ACCEPTANCE_20261116.md) |
| Native Win32 Vulkan | On the earlier fixed-landscape build, ARM64 `vkcube` rendered through NVK on GM20B in a GDI/DWM window. The timed run lasted 300.289 seconds and exited normally. Resize and recovery after occlusion were observed on the panel. [Components, timing and observations](tegra-x1-wddm/docs/VKCUBE_ACCEPTANCE_20261116.md) |
| H.264 hardware decoding | D3D11VA drove NVDEC in separate 720p and 1080p runs. Each decoded six frames that matched an independent NV12 reference. The 1080p test presented all six in a 640×360 window, showed the color pattern on the panel and closed to the desktop. Sustained playback and load-related restarts remain under investigation. 2K and 4K device tests are deferred. [720p run](tegra-x1-wddm/docs/NVDEC_720_COMPOSITOR_OPEN_20261117.json) · [1080p run](tegra-x1-wddm/docs/NVDEC_1080_D3D11VA_20261117.json) · [Restart observations](tegra-x1-wddm/docs/LOAD_STABILITY_FOLLOWUP_20261116.json) |
| Direct3D 9/10/11 games | FTEQW loaded a LibreQuake map through x86, x64 and ARM64EC DXVK on the tested Lite. Each run handled input and returned to the desktop with exit code zero. [Game measurements](tegra-x1-wddm/docs/DXVK_ZINK_GAME_MATRIX_20261118.json) PAL4 now reaches a scene after the paging fix; Warcraft III reaches a map through NVK at roughly 12 FPS in the owner's photo. Both need performance investigation; PAL4 audio remains unresolved. [November 27 game runs and photo](tegra-x1-wddm/docs/game-runs-20261127/README.md) |
| Earlier driver milestones | The `.87` KMD passed native Vulkan triangle readback. The `.130` display driver showed verified RGB bars. The `.144` driver passed Win32 Vulkan sharing, GPU access after producer release and re-export, with 32,768 payload words and 512 guards checked. [Display evidence](tegra-x1-wddm/docs/NATIVE_STARTUP_RESULT.md) · [Sharing evidence](tegra-x1-wddm/docs/VULKAN_WIN32_MEMORY.md) |
| OpenGL and the earlier desktop frontend | FTEQW also ran the LibreQuake map through x86 and x64 Zink. Development of the earlier Gallium/Zink desktop path on `main` is paused. [Application tests](tegra-x1-wddm/docs/DXVK_GAMES.md) [Earlier desktop results](tegra-x1-wddm/docs/NATIVE_DESKTOP_158.md) |

The 1080p run retained the Handheld profile, CPU DFLL, fan mode 1 and the 85% charge target. Direct Flip is deferred. Full Vulkan conformance remains a long-term goal, with version-appropriate VK-GL-CTS coverage still pending. [Power and display readback](tegra-x1-wddm/docs/NVDEC_1080_D3D11VA_20261117.json) · [Development handoff](tegra-x1-wddm/docs/TGD3D_COLD_BOOT_HANDOFF_20261113.md)

The Windows NVK backend uses KMT for allocations, GPU virtual addresses,
submissions and monitored fences. The KMD uses dynamically allocated system
memory under VidMm with a **512 MiB** adapter ceiling.

- [Windows NVK backend](src/nouveau/vulkan/nvkmd/windows/) and its ARM64 build.
- [Tegra X1 WDDM source and board integration](tegra-x1-wddm/).
- [Build and porting guide](tegra-x1-wddm/docs/PORTING.md) and [hardware status](tegra-x1-wddm/docs/STATUS.md).
- [Native scanout evidence](tegra-x1-wddm/docs/NATIVE_STARTUP_RESULT.md) and [Direct3D/DWM work](tegra-x1-wddm/docs/PORTING.md#direct3d-umd-and-dwm).
- [RADV `wddm2` reference and compatibility notes](tegra-x1-wddm/docs/PORTING.md#radv-windows-reference) for WDDM, Win32 presentation, Direct3D and Zink.
- [Upstream and downstream](tegra-x1-wddm/UPSTREAM.md) and [license map](tegra-x1-wddm/LICENSE.md).
- [Horizon OS documentation from mesa-switch](README.rst).

The Windows NVK code retains Mesa's MIT license. Each source file retains
its existing license and notices. [Mesa license policy](https://docs.mesa3d.org/license.html)
