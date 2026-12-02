# RedNavi documentation

Start with the [project status](../README.md#status) for the latest dated hardware results. The [architecture](ARCHITECTURE.md) describes how the kernel driver, Mesa bridge and Metal plug-in fit together.

| Task | Where to start |
| --- | --- |
| Build Mesa and run RADV on macOS | [Build recipe](M5_MESA_BUILD.md) and [Mesa bridge](../mesa-bridge/README.md) |
| Bring up the RX 7600 | [Native boot ladder](NAVI33_NATIVE_BOOT_LADDER.md), [Linux boot order](NAVI33_LINUX_BOOT_PARITY.md) and [initialization resources](INIT_RESOURCES.md) |
| Investigate a specific Navi 33 stage | [Checkpoint records by stage](navi33/checkpoints/) and [hardware investigations](navi33/) |
| Understand Navi 33 VM ownership | [Virtual VM multiplexing](navi33/NAVI33_VM_MULTIPLEXING.md) and the live lazy-VMID harness |
| Validate video decode | [Navi 33 video decode](navi33/NAVI33_VIDEO_DECODE.md) and [decode vectors](../tests/video/README.md) |
| Qualify the RX 7600 Preview | [Preview configuration, installation and rollback](PREVIEW.md) |
| Trace the display path | [Display controller](DC_PLAN.md), [DMCUB](DMUB_BRINGUP.md) and [DisplayPort](DP_BRINGUP.md) |
| Work on Metal and WindowServer | [Accelerator handoff](M6_ACCEL_HANDOFF.md), [Metal on RADV](M6_METAL_ON_RADV.md) and [desktop performance measurements](DESKTOP_PERFORMANCE.md) |
| Add or validate a GPU | [Porting guide](ADDING_A_GPU.md), [test machines](TEST_MACHINES.md) and [hardware captures](logs/README.md) |
| Review architectural debt and proposed contracts | [Source inventory](architecture/AUDIT.md) and [architecture decisions](architecture/CONTRACTS.md) |
| Revisit an earlier result | [Dated worklog, code reviews and compositor research](history/) and [original captures](logs/) |

The [roadmap](ROADMAP.md) tracks milestones. When comparing results, check the card and checkpoint recorded in each document. The RX 7600 uses Navi 33 and the RX 7800 XT uses Navi 32.
