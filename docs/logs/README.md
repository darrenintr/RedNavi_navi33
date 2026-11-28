# Raw logs

These files are dumps from real runs, copied as they came out. They are not
edited, and the card names inside them are the cards the runs were made on.
Vendor firmware and monitor serial numbers are left out.

| Directory | Card | What it holds |
|---|---|---|
| `linux-reference/` | the **RX 7800 XT** (Navi 32, `1002:747E`) | the Linux amdgpu reference capture: the IP discovery, the display pipes, the mode captures, the doorbell and the memory hub registers, the DRM state, the firmware versions. `amdgpu_info_raw_navi32.txt` is the raw answer of the kernel to the DRM info queries, and `RedNavi/linux_info_navi32.h` was generated from it |
| `navi33/` | the **RX 7600** (Navi 33, `1002:7480`) | the runs of the card in the machine: the IP discovery, the display pipes, the native boot ladder, the accelerator and the scanout trials |
| `navi31/` | the **RX 7900 XTX** (Navi 31, `1002:744C`) | the IP discovery and the display pipes of the third card, read for the register differences between the three |
| `ioreg-rednavi-*.txt`, `vbios-display-objects.txt`, `accel_first_load.txt` | the **RX 7800 XT** | the properties of the probe and the accelerator in the registry, the first load of the accelerator |

A number in here is a number of that card. The RX 7600 has 32 CU where the
RX 7800 XT has 60, its GC is 11.0.2 where the other is 11.0.3, its GB_ADDR_CONFIG
is 0x343 where the other is 0x444, and its firmware versions are the ones in
`RedNavi/navi33_dev_info.h`. `docs/navi33/NAVI33_HARDCODING_AUDIT.md` lists the
differences that cost a driver bug.
