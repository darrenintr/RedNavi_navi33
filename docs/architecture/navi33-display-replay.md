# RX 7600 顯示路徑與離線重播

這份驗收流程針對 Navi 33（1002:7480、GC 11.0.2）。1920×1080、BGRA8、每列 7680 bytes 的可見內容為每幀 8,294,400 bytes。100 Hz 的週期為 10 ms。主機重播只能驗證演算法、邏輯流量與排程規則。真實桌面的歷史資料見 [Navi 33 P0](navi33-p0.md)。

## 什麼畫面可以交給原生 DCN

- Accel2 在 `performTransaction` 使用 `transactionPlane` 檢查格式、列距、大小與有效來源矩形。只有來源和輸出同為 1920×1080、列距皆為 7680、已知深度索引 0、完整無偏移 BGRA8 且無轉換，才附帶原生平面標記。1280×720 即使補齊至每列 7680，仍使用既有整幅縮放。一般 HiDPI 與色彩轉換規則保留。
- 更新髒區（damage）不改變取樣範圍。現有交易介面沒有提供可按 IOSurface 辨識的同尺寸裁切矩形。全域 `gRegion` 將四個座標分量以一次 64 位元原子操作發布，只有尺寸相異的舊路徑會讀取。同尺寸測例向共用判定函式傳入真實偏移或裁切，確認拒絕標記。未在 Mac 證實額外的私有裁切欄位。
- P4 要求實際觀察過該目的地與合格平面。第一次綁定時核對顯示任務、唯一工作 VM、映射代次、BO 類型、範圍與實體位址。已綁定的正常取得只進一次模式鎖，仍檢查擁有者、幾何、位址與當下掃描狀態。裁切或不合格平面會撤回原生資格。
- 保留 48／16／24 bytes 的 ACQUIRE、lease、FINISH 結構。一般 `RN_DCN_TARGET_HOST_VALID` 繪製仍須在同次 GPU 提交同步完整的 8,294,400 bytes 至 IOSurface。只有另行授權的顯示獨佔契約使用 flags 0。舊核心或拒絕時不能自動降為獨佔。額外讀者、FX、插幀、回寫及錯誤恢復仍由外置轉譯器按原契約處理，本庫不擴大 Metal 能力宣告。
- CPU 槽 1–3 和私有槽 4–6 分開。掃描中、待切換及被取代的位址須等顯示器確認。消費 READY、換模式、取消或關閉控制連線，都不能視為 GPU 已退休。排定中的翻頁僅保留同槽、同擁有者、同序號已確認的 EOP，下一次租用立即清除。斷線時尚未完成的私有租約要等原工作連線的 fence 及 VM 拆除均確認後才能解釘。若 DCN 恢復失敗或 DMA／TLB 結果不確定，保留隔離。
- 一般直接掃描共用槽 1–3。換解析度或色深前已取得、仍未交付的租約，只接受原 token 解除占用。延後回報的 EOP 仍須確認，舊模式的畫面不會交付。若控制連線在回報 FINISH 之前消失，這份舊契約沒有足夠資訊辨識 GPU 寫入者，該槽隔離至本次驅動生命週期結束。`target_state.direct_quarantined` 顯示隔離槽數，仍可使用其他安全槽或 framebuffer 回退。
- 遺失獨佔 FINISH 時，主機內容沒有可核實的解鎖代次。維持上一畫面，直到同一目的地有完整同步的 HOST_VALID 交付。一般 CPU 差分只比較主機記憶體。即使已逐位元組確認一樣，仍要執行 `sfence` 並請 P4 核實目前或待切換的槽和該次成功發布的編號。任何一項無法確認都不能照此省去翻頁。

## 第一層　Linux 主機與 RAM 重播

在倉庫根目錄、x86_64 主機執行。前三行不需要 Vulkan、韌體或 GPU。

```sh
make test-display-host HOST_CXX=g++
make test-display-sanitize HOST_CXX=g++
make build/rn_scanout_replay build/rn_scanout_bench HOST_CXX=g++
build/rn_scanout_replay 240 5 > /tmp/rn-replay.csv
build/rn_scanout_bench --padded-720p
build/rn_scanout_bench --paired-rows
make test HOST_CXX=g++
```

完整測試需保留 Git 基線和 `build/toolchain/vulkan-headers/include`。缺少標頭時依 CI 取 KhronosGroup/Vulkan-Headers 的 `753d0fa284e803beabb4d5d1ab91a4f2d8a4a6a9`。勿清除隨包的標頭。Clang 可將主機編譯器改為 `CC=clang-19 HOST_CXX=clang++-19`。更換編譯器測量時用 `make -B` 重建兩個基準程式。

### 讀取重播 CSV

每輪每個場景先跑 12 幀暖機，再記錄指定幀數。每幀完整比對 RAM 目的地與獨立全幅副本。流量統計與計時各跑一次，輪替、反轉執行次序。計時包括寫入 fence，排除資料生成、統計用的副本和像素核對。百分位使用最近秩，跨輪取各百分位的中位數。沒有對寫合併（WC）目標做讀回。

| 路徑 | 行為 |
| --- | --- |
| `full` | 每次完整串流寫入 |
| `delta` | 原有單張主機快照與 64-byte 槽位遮罩，使用相同安全排程 |
| `repeat` | 加入全幅精確比對和成功發布編號，省去已確認的重複提交 |
| `sparse` | 再加入每槽最多 256 筆位移與完整 64-byte 內容，並分散 1080p 密集變化的取樣位置 |

`written_B` 為目標寫入量，`sampled_B` 為密集變化篩選取樣，`compare_limit_B` 為比較範圍單側的上限。比較可以提早停止。`shadow_B` 計主機影像和歷史資料的像素寫入，不含遮罩或位移。這些值均非記憶體控制器或 PCIe 計數。`redundant_copies` 表示該槽原有的整幅影像已與要求相符卻仍有寫入。`submits` 是提交數。`wait_events` 是槽位用盡須等一次模擬顯示邊緣的次數。重播不做實際睡眠。另列暖機期的目標與主機寫入量。

以下為 Linux 上每輪 240 幀的暖機後結果。完整複製每個場景均寫 1,990,656,000 bytes。箭頭由 `delta` 指向 `sparse`。

| 場景 | 目標 bytes | 重複寫入幀 | 提交 | 模擬等待 |
| --- | ---: | ---: | ---: | ---: |
| 靜止 `still` | 0 → 0 | 0 → 0 | 240 → 0 | 0 → 0 |
| 固定 64×64 `small64` | 3,932,160 → 3,932,160 | 0 → 0 | 240 → 240 | 0 → 0 |
| 每幀捲動 8 列 `scroll8` | 1,990,656,000 → 1,990,656,000 | 0 → 0 | 240 → 240 | 0 → 0 |
| 所有像素變動 `motion` | 1,990,656,000 → 1,990,656,000 | 1 → 1 | 240 → 240 | 0 → 0 |
| 三槽週期 `abc` | 3,932,160 → 0 | 240 → 0 | 240 → 240 | 0 → 0 |
| 四次交易共用一幅內容 `burst4` | 2,949,120 → 983,040 | 0 → 0 | 240 → 60 | 60 → 0 |
| 移動 64×64 `move64` | 7,695,744 → 7,695,744 | 0 → 0 | 240 → 240 | 0 → 0 |
| 只改最後一個像素 `tail1` | 15,360 → 15,360 | 0 → 0 | 240 → 240 | 0 → 0 |
| 固定四條分隔線 `dividers` | 1,990,656,000 → 1,990,656,000 | 0 → 0 | 240 → 240 | 0 → 0 |

捲動與全動態在暖機後每幀取樣 256 bytes，不做全幅比較或快照重建。全動態序列中有一次與三幀前同槽內容相同，仍按保守規則整幅寫入。靜止時暖機寫入從三幅降為一幅。曾試過先不配置快照，靜止與小更新都會額外寫約一幅，故未採用。

原有等距取樣在 1080p 只落在 x = 240、720、1200、1680。若這四處各有寬兩像素的固定直線，其餘像素全變仍會漏判。新取樣在 32 個區段各取一個不同橫向位置。在此合成案例，240 幀的比較上限從 2,052,864,000 bytes 降至 0，主機快照更新從 1,990,656,000 bytes 降至 0。仍可能有其他圖案避開取樣，屆時沿用精確比較。

下表取 Linux x86_64、Xeon Platinum 8573C、GCC 14.2、`-Os -fno-builtin` 五輪的 p50／p95／p99 中位數，單位為 µs。這些數字包含雲端排程差異，沒有量到 BAR 排空、IOKit 呼叫或真實 GPU 等待。

| 場景 | `full` | `delta` | `sparse` |
| --- | ---: | ---: | ---: |
| 靜止 | 880.9／2432.9／3597.2 | 1164.7／3001.2／3912.1 | 1156.3／2934.5／4019.8 |
| 四次交易一幅 | 845.1／2482.2／3490.9 | 1159.8／3097.4／4646.2 | 1100.6／2880.4／4308.7 |
| 捲動 | 823.2／2534.7／3952.4 | 895.2／2871.4／3804.4 | 814.0／2776.1／4683.9 |
| 全動態 | 852.3／2431.6／4133.0 | 815.8／2590.8／3826.2 | 791.3／2083.3／3727.6 |
| 固定分隔線 | 927.7／2636.0／3621.1 | 5451.5／7873.2／10899.9 | 889.1／2587.8／5265.9 |

`--padded-720p` 比較一般串流縮放與 3:2 專用迴圈。`--paired-rows` 只比較垂直方向共用結果的影響。在 Linux x86_64、Clang 19、五輪各 120 幀的配對測量中，垂直共用使 l10r 與 PEXT 轉色時間分別降低 23.9% 與 24.0%，直接 BGRA 則增加 8.2%。所以只對兩軸比例都精確為 3:2 的轉色啟用。每次輸出仍寫 8,294,400 bytes，先寫第一列再讀回的做法不適用於 WC。

差分配置從 8,424,000 增至 8,476,224 bytes，保留 16 MiB 上限。比較主機影像仍可能比 RAM 全幅寫入慢，故沿用預設關閉的差分選項。原有串流選項可回退至一般複製與純量縮放。詳細條件見 [CPU scanout](cpu-scanout.md)。

## 第二層　macOS 主機

在具備相符 SDK 與外置 rn-m2v 依賴的驗證環境，先跑 `make test-display-host` 與 `make test`。若外置來源放在 `../rn-air2spirv/rn-m2v`，可另指定 `make test-m2v-p0 RN_M2V_DIR=../rn-air2spirv/rn-m2v`。核實一般 IOSurface、額外讀者、FX／插幀排除、拒絕與回復。此層不驗證 DCN 鎖存。

以唯讀命令保存並離線核對 Accel2。第一行限 Mac，第二行可在 Linux 執行。

```sh
python3 tools/rn_verify_navi33_deploy.py --capture-accel2 > /tmp/rn-accel2.json
python3 tools/rn_verify_navi33_deploy.py --accel2-evidence /tmp/rn-accel2.json
```

核對磁碟 x86_64 映像、正式 release AuxKC、執行中映像三者的唯一 UUID。暫存集合、核准提示、命令失敗、無法辨認或多筆資料均不能通過。三層相同仍可能全是舊版。若有該次候選二進位檔的 x86_64 UUID，在第二行加上 `--expected-accel2-uuid "$CANDIDATE_UUID"`。不要沿用舊實測紀錄的 UUID。還須獨立核實 P4 和 WindowServer 使用的 rn-m2v 映像與該次候選產物相符。

## 第三層　離屏 GPU

只在另行核准的 RX 7600 測試環境執行 `make test-scanout-offscreen RN_M2V_DIR=../rn-air2spirv/rn-m2v` 與外置的 `tests/native_output.m`。核對每個像素、下一個 GPU 讀者、實際寫回 bytes、同步順序、槽忙、額外讀者和拒絕時的恢復。使用顯示替身的成功紀錄不能證明桌面鎖存。

## 第四層　真實桌面

須有 SSH、獨立顯示和可用的復原 EFI。保留 AMFIAnchor。先完成影像核對，勿在現用桌面熱換驅動。已核准並備妥相符版本後，再用同一解析度、更新率和場景執行。以下命令未在雲端啟動。

```sh
make build/Release/rn_anim_pacing
python3 tools/rn_display_replay.py --capture > /tmp/rn-before.json
build/Release/rn_anim_pacing --mode ca --seconds 12 --size 1280x720 --layers 24
python3 tools/rn_display_replay.py --capture > /tmp/rn-after.json
python3 tools/rn_display_replay.py --require-native /tmp/rn-before.json /tmp/rn-after.json
```

最後一行也可離線讀取兩份單一 P4 服務的 IORegistry plist。計數器缺失或無效時回傳 `null`。開機、服務、模式、epoch 變化，時鐘倒退或 P4 計數器減少會使該區間失效。只有在可辨識開機或服務的同一區間內，**`native_latched` 正增量**才算原生鎖存。`--require-native` 只在確認時傳回 0，沒有確認傳回 1，輸入錯誤傳回 2。

1. `native_planes` 計合格交易，`native_requests` 計合成器請求。少了前者先看 Accel2 與輸入幾何，少了後者再核對編碼器及額外讀者。兩者不一定一一對應。
2. `pin_misses` 計工作 VM 或 BO 固定失敗。`acquired` 含兩種契約，`native_acquired` 僅含 HOST_VALID。對已通過基本檢查的 HOST_VALID 請求，`native_unobserved` 表示尚無合格觀察，`native_pin_misses` 是該契約的固定失敗，`native_va_mismatches` 表示與已綁定的位址或槽位數不符，`native_blocked` 包含模式、工作中、無空槽及其餘拒絕。跨鎖的固定作業可能跨過取樣邊界。舊版缺欄位不能推成零。另看 `target_state` 的撤銷、等待工作連線、未知主機內容等狀態，這些值會正常下降。
   - 自 P4 0.0.130 起，`native_cpu_busy` 與 `native_writing_busy` 細分 CPU 複製保護與同一目的地寫入中的拒絕。`native_overlap` 計已獲准與 CPU 複製並行的私有槽申請。每次呈現前可能有多次申請。
   - `native_evicted` 計尚未消費就重用的完整鏡像。`native_displaced` 計呈現未命中且相同 ID 和 seed 可在最近 16 筆被取代記錄中對上。餘下的未命中若池內有相同 ID 的其他 seed，計入 `native_other_seed`，否則計入 `native_absent`。`native_held` 計同一目的地仍在寫入而保留上一幀。這些欄位只作診斷，不改動提交資格。舊記錄沒有這些欄位時不補零。
   - 自 P4 0.0.131 起，`native_followers` 計同一 IOSurface 的第二個在途租約，`native_follower_latched` 只計這些租約實際鎖存的次數，已包含於 `native_latched`。`native_out_of_order` 計第二個租約先交付 READY 而撤下兩份私有影像的次數。兩個同源寫入都完成前不可回讀主機。比較時一併檢查 `native_held`、`native_other_seed`、`native_writing_busy`、`cpu_flips` 和全系統鎖存速率，避免把保留上一幀誤判為減少回退。
3. `native_ready`、`native_presented`、`native_latched` 依序表示完成並解鎖、提交、確認鎖存。上下游可能跨取樣邊界。系統 `latched`、VBlank、應用回呼或 CPU 寫入下降均不能取代最後一項。
4. P4 成功 CPU 槽只計 `cpu_written_bytes` 和 `cpu_skipped_bytes`。上述模式兩者之和應等於 `cpu_flips × 8,294,400`。`cpu_repeats` 計已證實重複，`cpu_slot_waits` 計取得槽時的睡眠。Accel2 另列 framebuffer 與已寫入但遭拒的 bytes，首次和每八次才發布。P4 快速路徑最多每 250 ms 發布一次。兩組資料採樣時點不同，不直接相加。

重複交付、持續拒絕或等待也會嘗試限頻發布。最後一次事件仍可能落在 250 ms 內，讀取 IORegistry 本身不會強制刷新。保留同樣長度的前後空白期，多跑幾輪並分開記錄普通桌面、固定動畫及其他前景程式。這些服務計數器涵蓋整個系統，不能當成單一應用程式的 FPS。
