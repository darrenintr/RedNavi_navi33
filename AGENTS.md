# RedNavi
Primary chip: RX 7600 (Navi 33, `1002:7480`, GC 11.0.2); legacy: RX 7800 XT (Navi 32, `1002:747E`, GC 11.0.3).
Run `make test` for host checks.
Bench safety: read live blocks only; keep SSH, independent display, and recovery EFI ready.
Never fabricate unrun hardware results. BSD-3 clean-room; LGPL translator stays external.
Signing: AMFIAnchor (no `amfi=0x80`) is active; before installing any rebuilt `RedNaviMTLDriver.bundle`, re-sign `Contents/Resources/vk/*.dylib` then the bundle with `~/.rednavi-anchor-ca/` + `rcodesign 0.29.0` (full 3-cert chain incl. root). Keep private keys out of git and EFI.
