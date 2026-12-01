# Lite acceptance, 2026-12-01

Selected source: `b8bda034c02e6675d4529218a6a6f22f031576ff`.
Production driver code matches the built and tested `287fed4d6edc69b06029f33dc6a35124fb3acf49`; the integration also retains the published predecessor and complete fault history.

- One-use boot 131085: Code 0, exact loaded KMD/tgd3d/NVK hashes, unchanged DWM PID 1432.
- ARM64, x64 and ARM64EC: hardware FL11_0, 280 triangle pixels / 309 untouched pixels, exit 0.
- Existing private x86 entry: 16/16 correct pixels, three runs, normal cleanup.
- LibreQuake: visible 960×540 level; the first long run's collector failed while saving its final PID list. Its image and loaded-module evidence are retained, without claiming a durable exit status. The corrected collector replay recorded normal exit 0 with unchanged driver bytes and unchanged DWM.
- Recorded trial interval: System 131068–131156, one explained restart into boot 131085; no unexpected restart, TDR or resource-exhaustion event in that interval.
- Source builds, native CPU contracts and hardware results are separately retained. The 60 FPS setting is a cap, not a measured result.

The prior candidate DWM descriptor-pool crash remains in the ledger. The final implementation adds device DDI serialization and removes cached pools from shared state before destruction. The private x86 queue regression has three same-client hardware proofs and a technical closure. The old live-PnP-disable black-screen investigation was ended at the owner's explicit request; its unknown cause is retained without a false technical-fix claim. Use the established closed-permission cold-boot replacement procedure.

Acceptance covers the existing Lite row-scan desktop and recorded clients/workload. It excludes DC column scan, orientation switching, dock/DP, other models and replacement WinX/peripheral firmware. Audio 1.0.0.11 and Wi-Fi 0.5.8.0 remain selected. The previous accepted GPU package remains the rollback combination.

See [qualification.json](qualification.json), [raw hardware receipt](raw-hardware3-terminal.json), [visible game](librequake-visible.png), [normal exit](raw-foreground4-process-exit.json), [builds and source equivalence](local-build-validation.json), and the [open fault ledger](../open-faults.json). [Permanent permission receipt](permanent-permission.json): `QualifiedPromotion` succeeded on boot131085, the one-use grant was removed, and the old accepted profile was retained for rollback. This operation did not restart the device; a later permanent boot is not claimed here.
