# Navi 33 的 rn-m2v 桌面輸出

這份實作針對 RX 7600（1002:7480）。現有桌面可繼續使用 CPU 掃描輸出。一般建置預設關閉 DCN 目標池。測試建置可啟用原生 WindowServer 路徑。它直接掃描 GPU 繪製的 VRAM，另保留一份完整 IOSurface 給截圖、其他讀者和 CPU 回退。

## 建置和相依性

| 目標 | 包含內容 | 與既有驅動的關係 |
| --- | --- | --- |
| `make mtl-m2v` | 共用影像、待完成版本、局部回寫、同佇列交接與桌面 VCN | 沿用既有 Accel2／P4 的 CPU 輸出。桌面及通用探測版均不引入 DCN 傳輸庫 |
| `make mtl-m2v-p0 RN_OUT_SUFFIX=-p0` | 另在桌面套件加入 `librn_targets.dylib` 和 `RNMetalDCNTargets`。保留 VCN | 需有新版核心、已核實的顯示角色及符合條件的 Metal 輸出。輸出在 `build/Release-p0/m2v-p0/unsigned` |
| `make mtl-m2v-fsr314` | FX314 專用候選版 | 該配方獨立建置，沒有 VCN 或 DCN 傳輸庫。分段提交與插幀均保留正常發布順序 |

外置來源由 `RN_M2V_DIR` 指定，預設為同層 `../rn-m2v`。保留其固定的上游版本與授權邊界。每次變更來源後要重新建置整對套件，核對來源清單、runtime 匯出、子程式庫和 Info.plist。P0 目標只產生未簽署候選版，不能直接安裝。需要簽署時，由部署流程以 `RN_M2V_DCN_TARGETS=1` 呼叫 `tools/rn_m2v_build.sh`，指定外置來源、獨立輸出路徑和簽署參數 `1`。沿用 AMFIAnchor 完整憑證鏈，先簽所有巢狀 dylib 再簽套件。同時設定 `RN_M2V_INTEGRATED_FX=1` 可把已建好的 FSR 3.1.4 物件連至桌面套件。通用探測版仍使用獨立的預設 runtime，沒有顯示傳輸或 FX。

### 合成與渲染整合版

[外置 rn-m2v 0.0.73](https://github.com/darrenintr/rn-air2spirv/tree/c4d3c311bec79496903e2577d1028e6ed38957fa/rn-m2v) 使用 metal2vulkan `dd023e0effed020921639f3ac2a0729971b63fd1`。在外置目錄依 README 準備上游後，從驅動目錄執行 `make test RN_M2V_DIR="$(cd ../rn-air2spirv/rn-m2v && pwd)"`。外置套件包含多區域回寫、單一輸出追蹤和命令內資源重用。內置 Vulkan 後端的頂點和索引綁定由 `make test-metal-pipeline` 另行驗證。

本版配對 P4 0.0.133 和 Accel2 0.0.24。P4 若同時宣告 `RN_CAP_DCN_HOST_TARGETS` 和 `RN_CAP_DCN_WIDE_TARGETS`，傳輸庫也支援以 72 位元組請求六個有主機副本的槽（4 至 9）。未協商時仍用 48 位元組的三槽請求。外置適配層亦可在最後一輪合格繪製後將完整畫面複製至租用槽，局部回寫只影響主機副本。每個槽的 FINISH 都必須對上取得時的 token 和 epoch。

## 直接渲染至 DCN

1. [P4](../../RedNavi/kern_probe.cpp) 使用 Navi 33 桌面韌體、原生顯示模式和 CPU 翻頁。`NAVI33_NATIVE_DCN=1` 令測試版預設只接受有完整主機副本的目標。開機參數 `rednavi_navi33_render_targets=0` 明確停用，值 2 只允許有主機副本的路徑，值 1 另允許私有的獨佔輸出。舊 P4 未宣告 `RN_CAP_DCN_HOST_TARGETS` 時，原生編碼器保留一般繪製。
2. 桌面配方辨識系統 WindowServer 的實際執行檔，才將目標池掛到 Metal 裝置。[傳輸庫](../../RedNaviDisplay/rn_target_transport.c) 優先在 Accel2 開啟控制連線。P4 要求呼叫者是 Accel2 登記的顯示管線任務。Accel2 只為完整、無轉換、深度索引 0、1920×1080、每行 7680 bytes 的 BGRA 平面發出確認。首次看到的目的地走 CPU 路徑。每次呈現都重新檢查平面、IOSurface ID 和解鎖 seed。
3. 原生 WindowServer 使用標準 `renderCommandEncoderWithDescriptor:`，無須呼叫外置私有介面。第一個編碼器的單一 BGRA8 輸出必須完整清除並儲存。允許以清除實作 DontCare。LOAD、裁切、縮放、解析、轉換、實際啟用 FX 或插幀的裝置不符合資格。若出現額外讀者、其他編碼器或無法直接回寫，先把內容寫回原有紋理，等 GPU 退休再取消租約。
   - 合格幀在同一筆提交把渲染槽直接回寫至匯入的主機頁面一次，每幀 8,294,400 bytes。原有 GPU 鏡像及局部回寫基準失效，下一個讀者等候這一代完成並重新匯入。DCN 掃描同一塊 VRAM，省去 CPU 經 BAR 複製至掃描槽。這不代表所有 PCIe 傳輸都已消除。
   - 外置適配層 0.0.56 另支援提交時複製最終畫面。符合幾何及格式限制的 LOAD／STORE 或較後的合格繪製輪次會繼續使用原有 IOSurface。最後一個編碼器結束後再向核心申請 HOST_VALID 槽，GPU 把完整紋理複製至該槽，保留一般主機同步和 seed 更新。多一個編碼器或事件會使先前的候選失效。額外讀者、缺乏唯一輸出證據、槽忙或複製失敗都保留主機路徑。不確定 GPU 是否已退休時隔離目標池。
   - 診斷時在 WindowServer 的 org.rednavi.m2v 日誌比對兩筆 `rn-m2v dcn totals`。passes 和 load 為繪製與載入計數，direct 為第一輪直接請求，candidates、attempts、copies、ready 為提交時複製各階段。ready 僅代表 FINISH 成功。必須另行檢查同一時段 `native_latched` 及 CPU 寫入量。
   - 只有另行實作的合成器能用 `rnFinalEncoder:contract:` 同時保證 `displayOnly`、`noOtherReaders` 和 `unmodifiedOutput`，從而略過主機回寫。WindowServer 不能靠表面名稱或尺寸取得此資格。
4. 重用 `rn_m2v_target_new` 配置可原地繪製的 Private VRAM 目標。P4 0.0.130 與外置適配層 0.0.57 透過 `RN_CAP_DCN_WIDE_TARGETS` 協商六槽的 HOST_VALID 池，額外配置 23.73 MiB。舊版、獨佔池或額外配置失敗時沿用三槽。綁定後不可變更池大小或位址。[核心登記](../../RedNavi/rn_dcn_target_binding.h) 只從同一任務的唯一工作 VM 查找實際 BO、映射偏移、連續範圍、對齊和所有權。GPU 虛擬位址只用於查詢。核心固定 BO，DCN 僅接收解出的 VRAM 位址。任一目標解除映射、工作連線結束或權限失效會撤銷綁定。
5. [租約](../../RedNavi/rn_dcn_bound_targets.h) 4 至 6（擴充時 4 至 9）和 CPU 槽 1 至 3 分開。ACQUIRE 請求長度為 48 或 72 bytes，lease.reserved 回傳 epoch，FINISH.reserved 必須為零。GPU 完成、實際 IOSurface 解鎖後才交付 READY。Accel2 對上正確 seed 才能呈現。仍在掃描、等待切換、已排定、被較新請求取代但未確認釋放或仍有 GPU 寫入的目標都不能重用。未消費的獨佔輸出也要保留。只有附帶完整主機畫面的 READY 幀可在未消費時被取代。
   - Accel2 持有 `gXferLock` 依序處理呈現、CPU 槽申請及翻頁或取消。P4 保留該次 CPU 複製的來源 ID。只在同一模式代次、已知來源與目的地不同、完整主機鏡像且通過全部權限及掃描檢查時，允許私有槽申請與 CPU 複製重疊。
   - P4 0.0.131 在同一已綁定六槽池內，容許同一張 IOSurface 有兩次未完成的 HOST_VALID 輸出。兩次租約使用不同的私有 VRAM 槽。下一次提交可能早於上一次解鎖，此時拒絕第二個快照會令最新的 seed 只出現在主機端。保留兩份快照後，等待所有寫入完成才以實際 ID 及 seed 配對。若後一個租約先交付 READY，兩份私有影像均不採用，待同一表面所有寫入完成後才可讀取主機副本。三槽介面與獨佔輸出仍只准單一寫入。
6. 無權、舊版、忙碌或格式不合時，正常編碼原畫面。原生路徑交付失敗時使用同次提交已寫好的主機畫面。獨佔路徑在 GPU 已完成但交付失敗時，由獨立佇列完整讀回 8,294,400 bytes，寫回並重新解鎖後才交給 CPU。無法確認完成或回復失敗會回報錯誤並停用該池。模式切換和休眠撤銷舊代次。連線結束時需確認已離開掃描才能解釘。核心按目的地保留尚無有效主機畫面的 seed，32 筆用盡時拒絕新的直接目的地。

## 共用影像、局部回寫與交接

- 同一裝置的匯入表按 IOSurface ID、位址和長度找出相同匯入。描述、偏移和列距都符合的包裝共用同一份 GPU 紋理及描述符。不同描述、紋理視圖、CPU 改寫或無法確認原地綁定時停用局部回寫或使基準失效。
- 局部回寫要求主機影像已成功發布，非零 seed 連續且仍與 GPU 副本一致。連續的 LOAD／STORE 必須寫入同一個原地綁定的根影像。每個新編碼器都要重新指定裁切範圍。讀取同一目標、清除、其他寫入、未完成的前一筆、外部修改或未能確定範圍時，仍然完整同步。多輪繪製不取得佇列獨佔資格。
- 所有裁切矩形的外框不超過畫面的四分之一時，只複製一次。若外框較大，改用最多四個分離區域，合計面積同樣不得超過四分之一。接觸或相交的矩形會合併。加入第五個分離區域時，若整個外框過大，就從五個區域中合併額外像素最少的一對，再檢查是否碰到其他區域。最後仍超出面積上限則完整同步。這項優化只減少 IOSurface 回寫，輪換的 DCN 槽仍取得完整畫面。
- 顏色附件可使用不連續的索引。沒有來源紋理的空位不會送到轉譯層，也不會更新其 resolve 目的地的 IOSurface seed。次要附件只有 resolve 目的地時，仍排除直接顯示。
- 每筆命令只有一張輸出時直接保留該 IOSurface。出現第二個不同 ID 才建立字典。完成後仍按每張表面發布一次，失敗時不發布。沒有待完成生產者的唯讀命令可省去建立寫入版本的成本。
- 同佇列可依提交順序讀取待完成的 GPU 版本，後續命令繼承前項錯誤。跨佇列、別名或依賴深度達上限時，在提交鎖外等待。失敗內容需新的外部版本或已證實的完整覆寫才能恢復。
- 只有合成器明確以 `rnKeepOutputOnQueue:` 指定、沒有事件和 drawable 的唯一合格輸出可提早返回及略過回寫。生產者要保留紋理，在主機或外部讀者接手前完成一般的完整回寫。普通命令保持原有的 fence、解鎖、呈現與回呼順序。這個機制不提供跨程序 fence。

## 驗證及讀數

`make test` 包含核心狀態機與傳輸 ABI 測試。Linux 的 IOKit 替身與 macOS 測試共用正式 C 傳輸和 UAPI 結構。單獨執行 `make test-display-host` 不需要 Vulkan。設有外置配方的 macOS 主機也會執行 `make test-m2v-p0`，以真實 IOSurface 驗證資格選擇、失敗、整幅回復和交接。主機測試不向實機提交顯示工作。

若外置轉譯層位於同層的 `rn-air2spirv/rn-m2v`，可在 RedNavi 根目錄執行下列 CPU 測試。第一組量度槽位取得、交付和消費。第二組使用 Metal 描述符和真實 IOSurface，以測試替身接收 GPU 與顯示要求。兩組均不計實機畫面延遲。

```sh
export RN_M2V_DIR="$(cd ../rn-air2spirv/rn-m2v && pwd)"
make test-display-host DISPLAY_OUT=build/p0-host DISPLAY_FLAGS=-O2
build/p0-host/navi33_bound_targets_test --bench
export CARGO_TARGET_DIR="$RN_M2V_DIR/target"
make test-m2v-p0
bash "$RN_M2V_DIR/tools/test-target-output.sh" "$PWD" --bench
```

[顯示重播與驗收](navi33-display-replay.md) 說明如何核對三層 Accel2 UUID、區分 CPU 寫入與原生鎖存、重播多種桌面更新，以及檢查斷線後的槽位生命週期。下列實機紀錄保留當時的版本與測試條件。

`rn_m2v_ws_compositor BUNDLE --p0` 是需在獨立測試環境顯式執行的離屏 GPU 測試。傳入通用探測版套件的絕對路徑。測試驗證整幅綠底、右下角 576×360 紅區、第二個包裝讀取佇列上的藍色畫面和主機恢復。既有[原地目標離屏驗證](direct-scanout.md)另有獨立紀錄。

`rnOutputUsage:` 和 pacing 的 `region_exports`、`region_bytes`、`local_outputs`、`chained` 反映編碼選擇與邏輯位元組數。一張表面即使拆成多個區域也只計一次。`sparse_outputs` 是其中使用多區域或多輪局部回寫的輸出數，`sparse_saved_bytes` 是該報告區間內這些輸出的完整同步長度減去實際請求的區域長度。這兩欄不計入 DCN 複製，也不能量出實體 PCIe 流量。

完整回寫鏡像時，新版 pacing 記錄可附加 `patch_miss_root_complex_pending_clear_alias_seed_bounds_area`。八欄依序計算缺少合格根影像或使用原生匯出、複雜寫入、前項未完成、清除、別名或前次佇列獨佔、缺少已確認的相同 seed、裁切範圍不明、面積超額。每份完整回寫只歸入一欄。全零、記錄空間不足或舊版轉譯層都可能省略這個欄位。

核心的 `navi33-render-targets` 依序記錄取得、完成、取消、拒絕、提交呈現和撤銷狀態。實體驗收仍須另核對 DCN latch、回退、GPU 傳輸、主機與 CPU 寫入量和實際畫面。實機工作需保留 SSH、獨立顯示和復原 EFI。

外置測試 `tests/native_output.m` 使用 RX 7600 真實 GPU、標準編碼器和 IOSurface，只有顯示連線使用測試替身。依序驗證槽忙碌、完整繪製、追加編碼、交付拒絕及恢復，逐像素檢查主機與下一個 GPU 讀者。這項測試無法驗證 DCN。

重啟後先確認載入的 P4、Accel2 及 WindowServer 所用的 Metal 映像 UUID。以同一段動畫前後的 `navi33-render-targets` 計數差值判讀。`native_planes` 是 Accel2 確認過的平面，`native_requests` 是合成器要求的租約，`pin_misses` 記錄 VM 或實體頁驗證失敗。`native_ready` 代表 GPU 完成並解鎖，`native_presented` 代表提交翻頁。只有 `native_latched` 增加才證明 DCN 已鎖存這類目標。另核對 Accel2 的 `rednavi-accel2-dcn-flips`、`rednavi-accel2-cpu-flips` 和佇列停滯計數。

## 2026-12-29 RX 7600 離屏合成對照

1920×1080 BGRA8。兩處分散更新分別為 576×360 和 64×64，分別測試在一輪或兩輪 LOAD／STORE 內繪製。每次請求的主機回寫量從 8,294,400 降至 845,824 位元組，減少 89.8%。外部 CPU 改寫或後續公開 blit 仍請求完整回寫。主機與輪換槽均逐像素比對，沒有錯誤。顯示端由測試程式模擬，沒有量測 WindowServer 幀率或整機功耗。

| 提交間隔與工作量 | 每版樣本數 | 中位數，舊 → 新（ms） | P95，舊 → 新（ms） |
| --- | ---: | ---: | ---: |
| 連續測試，兩處分散更新 | 256 | 1.066 → 0.522 | 1.653 → 1.422 |
| 目標間隔 10 ms，兩處分散更新 | 256 | 1.186 → 0.601 | 2.466 → 1.743 |
| 連續測試，全部八種情況 | 1,024 | 0.919 → 0.580 | 1.819 → 1.918 |
| 目標間隔 10 ms，全部八種情況 | 1,024 | 1.065 → 0.687 | 2.456 → 2.060 |

分散更新的中位數在兩種間隔均下降約一半。連續測試中，原有單區域更新的 P95 從 1.157 升至 1.639 ms，全部八種情況合計的 P95 也略升。間隔約 10 ms 時，單區域的 P95 為 1.872 和 1.873 ms。未能確認尾端差異的原因。

測試以外置倉庫 `7592831` 為 A，單獨加入本次合成變更為 B，上游固定在 `dd023e0`。兩版皆以 release 建置。用 `tests/native_output.m` 的八個 snapshot 案例做額外循環量測，每種間隔按 ABBA、BAAB 執行。每個程序暖身四輪後量 32 輪，逐輪交換兩種顏色，計時從建立命令緩衝區前至等待完成返回。每筆間隔等待、像素比對和槽位讀回都在計時外。八種情況包括四個單區域、兩個分散更新及兩個完整回寫對照。表內為各版本合併樣本，P95 採最近秩。

一般回歸測試可在外置 rn-m2v 目錄執行 `bash tools/test-native-output.sh "$HOME/RedNavi_navi33" --build-only`。在備妥復原措施的 RX 7600 測試機改用 `--rx7600` 可檢查單輪的回寫量與像素。這個入口預設讀取已建好的 debug runtime，可用 `RN_NATIVE_TEST_RUNTIME` 指定剛建置的 release 程式庫。

## 2026-12-27 實機結果與後續工作

RX 7600，macOS 26.7.4（25G429），1920×1080，100 Hz，BGRA8，每列 7680 位元組。驅動提交 `146cf72` 配合外置 [rn-m2v 0.0.54](https://github.com/Helemen7/rn-air2spirv/tree/ec8432350cc91ea351e1e028d99460e089de388f/rn-m2v)。外置倉庫的分支為 `translator(darren)`。並排放置兩個倉庫後，依外置 README 準備上游快照，在 macOS 的驅動目錄執行 `make test RN_M2V_DIR="$(cd ../rn-air2spirv/rn-m2v && pwd)"`。沒有 macOS 或 GPU 的開發環境可先執行可攜式主機測試。

| 項目 | 實測 |
| --- | --- |
| 離屏 | 使用已安裝的 runtime，10 幀主機與後續 GPU 讀取均符合預期。7 幀就緒，3 幀刻意回退，顯示端為測試替身 |
| 重啟後 | P4 0.0.128 已載入，WindowServer 的日誌映像 UUID 符合 rn-m2v 0.0.54。Accel2 在磁碟上為 0.0.22，正式 AuxKC 與執行中版本均為 0.0.21 |
| 12 秒 Core Animation | `rn_anim_pacing --mode ca --seconds 12 --size 1280x720`，24 層。每秒確認換頁 68.84 次，890 次 CPU 翻頁請求，每次寫入 7.91 MiB，原生目標鎖存為零 |
| 測試後的普通桌面 | 16.84 秒內鎖存 1094 次，約 65 次／秒。1167 個提交間隔中，351 個落在 16.7 ms 以上的兩組。未見佇列停滯、重設或遺失。最近 16 筆 CPU 拷貝與排空抽樣中位數為 4.89 ms |

此輪只驗證了混合版本的 CPU 回退。啟動以來曾有 27 次原生請求，已確認平面、取得租約及原生鎖存均為零。舊版 Accel2 未傳遞 `kPackedBgraPlane`。整體換頁率包含 CPU 輸出，不能據此判斷零拷貝效益。

1. 主機端可先補強部署檢查，分開報告磁碟、正式 AuxKC 與實際載入的 UUID。新增舊集合與新版檔案並存的測例，避免把暫存集合或系統核准提示當成啟用成功。
2. 實機續測先透過 macOS 正常核准流程更新 AuxKC，用 `kmutil inspect -V release --no-variant-extension -A /Library/KernelCollections/AuxiliaryKernelExtensions.kc --show-kext-uuids` 核對 Accel2。此輪 0.0.22 的 UUID 為 `6AF196F2-865C-3348-8648-EF60619B6958`，重建後應改以該次產物為準。由使用者重啟，再用 `kmutil showloaded --list-only` 核對。不要在現用桌面熱換驅動。
3. 重跑相同動畫。若 `native_planes` 有增量但 `native_requests` 未持續增加，檢查標準編碼器資格、目標池狀態及後續編碼的回退原因。若已有請求，沿著取得租約、GPU 完成、交付及 DCN 鎖存逐步判讀。保留平面身分、讀者一致性與不可重用槽位的檢查。
