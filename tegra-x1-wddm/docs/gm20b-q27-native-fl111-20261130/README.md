# Q27 native FL11_1 qualification

The integrated source `dd119d8a267b` has the same complete tracked tree as the actual build `ddf4e1c19570`. It retains the accepted four-board GPU platform code and asynchronous Trim/DDI lifetime repair. The signed ARM64X user-mode implementation and all three NVK implementations were tested on Switch Lite under one-use permission at boot **131625**. [Qualification](qualification.json) · [Source equivalence](source-equivalence.json)

Default native FL11_1 now requires and provides the color-TIR/MSAA/typed-resolve contract. Four ABI clients passed 25,600 MSAA reference words, 1,536 raw sRGB words, 2,560 TIR words and 8,192 MRT channel comparisons. Four identical predecessor clients, five NVK entry points, full target builds and three sets of 117 Windows CPU groups also passed. [Pixel results](current-boot-hardware-qualified.json) · [Build and CPU results](builds-and-cpu-qualified.json)

LibreQuake Lite v0.09-beta/FTEQW used the system D3D11 runtime, full ARM64X tgd3d and ARM64EC NVK. The uncapped, VSync-off scene, menu input, resize/restore and exit0 passed; the desktop and DWM stayed available. No FPS improvement was measured. [Game](game-result-131625.json) · [Scene](game-scene.png) · [Menu](game-menu-after-F8.png)

The former forced16 color rejection, missing MSAA SRV binding and Forced1 coverage errors have explicit current pixel evidence. Historical DWM fallback and the independent DC faults remain recorded; no other-board physical test, column scan, rotation transition or recovery-stress qualification is implied. The prior accepted `b8bda/287fed` package is the rollback target. The original failed test-controller invocation and all earlier candidate evidence remain preserved.
