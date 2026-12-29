#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Render the two release descriptions from the validated package and archive checksums."""
import json
from pathlib import Path
import sys

package, out = map(Path, sys.argv[1:])
meta = json.loads((package / 'metadata/build.json').read_text())
driver, adapter = meta['driver'], meta['adapter']
versions = meta['components']
names = ('RedNaviNavi33P4.kext', 'RedNaviFB.kext', 'RedNaviAccel2.kext', 'RedNaviMTLDriver.bundle')
components = ' · '.join(f"{label} `{versions[name]['version']}`" for label, name in
                        zip(('P4', 'FB', 'Accel2', 'Metal'), names))
refs = (f"[RedNavi `{driver[:7]}`](https://github.com/darrenintr/RedNavi_navi33/commit/{driver})"
        f" · [rn-m2v `{adapter[:7]}`](https://github.com/darrenintr/rn-air2spirv/commit/{adapter})")
checks = (out / 'SHA256SUMS').read_text().strip()
filename = package.name + '.zip'
footer = f"\n{components}\n\n{refs}\n\n```text\n{checks}\n```\n"
en = f"""## RedNavi for RX 7600 · macOS Tahoe developer preview

Download **`{filename}`** for the precompiled driver. This experimental build targets Intel macOS Tahoe 26.x and Radeon RX 7600 (Navi 33, `1002:7480`). The companion `-sources.tar.gz` contains library sources, patches and license information for developers.

### Changes since V0.1

- The Metal plug-in now uses the external rn-m2v runtime. The driver and adapter are built together from pinned revisions.
- The desktop path can present matched render targets directly through DCN and fall back to CPU copies. The update also changes buffer sharing, command submission and synchronization.
- Hardware video decoding drains pending work when previews close. This addresses a teardown problem seen with YouTube previews.
- The installer can preview changes, verify the Auxiliary Kernel Collection and restore the most recent set of changes under `/Library`. The EFI has a separate recovery procedure.

### Before installing

**Use a test machine. A failed boot may leave you without display output.** Keep a bootable rescue EFI, a separate display and SSH access. Back up the full EFI. Check `SHA256SUMS`, extract the driver ZIP, read `README.md` and preview with `bash ./install.sh --dry-run`. Keep all four components together.

The archive is ad hoc signed. A live install requires your own AMFIAnchor three-certificate chain and rcodesign 0.29.0. No signing keys are included. Restore the EFI separately during rollback.

The portable profile omits user-specific Simulator and icon-service registration. MetalFX is experimental. Staging checks do not establish live display stability or game FPS.
"""
zh = f"""## RedNavi RX 7600 · macOS Tahoe 開發者預覽版

請下載 **`{filename}`** 取得預編譯驅動。適用於 Intel 架構的 macOS Tahoe 26.x 及 Radeon RX 7600（Navi 33，`1002:7480`）。另附 `-sources.tar.gz`，供開發者查閱相依元件原始碼、修補檔和授權資料。

### 相較 V0.1 的更新

- Metal 外掛改用外部 rn-m2v 執行環境，驅動與翻譯器按指定版本配套編譯。
- 桌面顯示在條件符合時可透過 DCN 直接顯示渲染結果，並保留 CPU 複製後備路徑。同步更新緩衝區共享、命令提交及等待機制。
- 關閉影片預覽時會先處理已送出的解碼工作，修正 YouTube 預覽結束時的解碼器釋放問題。
- 安裝程式支援預覽變更、核對 AuxKC，以及還原最近一次寫入 `/Library` 的元件。EFI 另行還原。

### 安裝前必讀

**請在測試機使用。開機失敗可能令顯示器沒有輸出。** 先完整備份 EFI，備妥可啟動的救援 EFI、獨立顯示輸出及 SSH。核對 `SHA256SUMS` 後解壓驅動 ZIP，閱讀 `使用說明.md`，先執行 `bash ./install.sh --dry-run`。四個元件須配套使用。

壓縮包採用 ad hoc 簽章。正式安裝需要本機 AMFIAnchor 三層憑證及 rcodesign 0.29.0，套件不含私鑰。回退版本時須另行還原 EFI。

公開版不綁定編譯者的 Simulator 或圖示服務設定。MetalFX 仍屬實驗功能。暫存安裝檢查無法證明實機顯示穩定性或遊戲 FPS 提升。
"""
(out / 'PRERELEASE.md').write_text(en + footer)
(out / 'PRERELEASE.zh-Hant.md').write_text(zh + footer)
