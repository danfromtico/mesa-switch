# NVK Windows portability baseline, 2026-12-01

The owner selected this exact runtime as the baseline after Switch hardware acceptance and explicitly waived the standard promotion workflow. Production source is `87a1e88e32c09b8ea4fa76edf27b69c509b7b98e`; `ac954ad6cab024f879c3cc2d3a48bdc8c24eb643` changes only the Windows cache test. The selected package is `C:\ProgramData\SwitchWOA\GpuUpdate\nvk-portability-87a1e88e32c`.

`owner-acceptance.json` retains the direct acceptance and publication instructions. `automatic-gate-result.txt` retains the prior automated rejection. The open presentation/watchdog faults remain open: this manual selection is not an automated gate pass or a root-cause closure. Shared policy code, the installed pre-push hook, and future approval requirements were not edited for this exception.

Hardware evidence:

- Native ARM64, x64 through ARM64EC NVK, ARM64EC, and private x86 clients rendered verified pixels and exited normally on boot134966. Each receipt records the actually loaded full DLL hashes.
- The complete ARM64X UMD has distinct native and EC entry implementations; the small existing NVK router remains separately identified as a forwarder.
- Native ARM64 Vulkan Win32 WSI completed600frames with zero failed presents, verified candidate NVK loading, and normal exit. The temporary loader settings were restored.
- LibreQuake Lite v0.09-beta through the FTEQW x64 D3D11 client passed scene, menu, resize, restoration and normal-exit checks on boot135149.
- At640x360, with VSync and frame caps disabled, two measured fixed-demo runs returned48.7 and50.6FPS (mean of reported FPS49.7). One warmup was excluded. No clock policy was changed; this is not a before/after performance comparison.
- The signed Windows CPU controls passed66checks. Local build and CPU summaries are retained alongside the hardware receipts.

`owner-permanent-result.json` confirms Code0, unchanged loaded candidate hashes, permanent permission enabled, and the one-use permission removed. The existing atomic grant writer and Q27 rollback record were retained. No reboot was performed after the owner acceptance.

The one publication command uses a command-scoped hook exception for this explicit manual acceptance. It does not modify the shared hook or report the standard automated gate as passed. The previous accepted Q27 remains available as the rollback package if a retained browser or presentation fault occurs.
