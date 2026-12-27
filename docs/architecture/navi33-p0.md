# Navi 33 的 rn-m2v 桌面輸出

這份實作針對 RX 7600（1002:7480）。現有桌面可繼續使用 CPU 掃描輸出。實體 DCN 路徑預設關閉。主機測試使用真正的 IOSurface，並以測試替身模擬 GPU 和顯示服務。

## 建置和相依性

| 目標 | 包含內容 | 與既有驅動的關係 |
| --- | --- | --- |
| `make mtl-m2v` | 共用影像、待完成版本、局部回寫、同佇列交接與桌面 VCN | 沿用既有 Accel2／P4 的 CPU 輸出。桌面及通用探測版均不引入 DCN 傳輸庫 |
| `make mtl-m2v-p0 RN_OUT_SUFFIX=-p0` | 另在桌面套件加入 `librn_targets.dylib` 和 `RNMetalDCNTargets`。保留 VCN | 只在核心提供新能力且合成器主動授權時可直接顯示。輸出在 `build/Release-p0/m2v-p0/unsigned` |
| `make mtl-m2v-fsr314` | FX314 專用候選版 | 該配方獨立建置，沒有 VCN 或 DCN 傳輸庫。分段提交與插幀均保留正常發布順序 |

外置來源由 `RN_M2V_DIR` 指定，預設為同層 `../rn-m2v`。保留其固定的上游版本與授權邊界。每次變更來源後要重新建置整對套件，核對來源清單、runtime 匯出、子程式庫和 Info.plist。P0 目標只產生未簽署候選版，不能直接安裝。需要簽署時，由部署流程以 `RN_M2V_DCN_TARGETS=1` 呼叫 `tools/rn_m2v_build.sh`，指定外置來源、獨立輸出路徑和簽署參數 `1`。沿用 AMFIAnchor 完整憑證鏈，先簽所有巢狀 dylib 再簽套件。本次沒有安裝、重啟、修改 EFI 或切換顯示。

## 直接渲染至 DCN

1. [P4](../../RedNavi/kern_probe.cpp) 需要符合桌面韌體設定的 Navi 33 建置、現有原生模式與 CPU flip 能力。新增的 `rednavi_navi33_render_targets=1` 預設關閉。Accel2 沿用既有的顯示擁有者登記、完整表面條件與 ID／seed 呈現協議，並在 Busy 時保留上一幀。舊 P4 沒有 `RN_CAP_DCN_TARGETS`，會維持主機路徑。
2. 只有桌面配方識別的系統合成器會掛接目標池。[傳輸庫](../../RedNaviDisplay/rn_target_transport.c) 必須取得由核心核實的顯示角色。初次遇到的目的地照常呈現。上一幀曾被顯示、大小相同或使用 render-target usage 都不足以授權。
3. 合成器須為這一次最終繪製呼叫外置 `plugin/target_output.h` 的 `rnFinalEncoder:contract:`，同時保證 `displayOnly`、`noOtherReaders` 和 `unmodifiedOutput`。限單一 BGRA8 1920×1080、列距 7680、完整 clear／store、無別名、裁切、縮放、轉換、截圖或插幀。後續要給主機讀取之前必須完整重畫。未確認原生 WindowServer 會提供此私有承諾，單靠更換套件或啟動參數不會使一般繪製自動走零拷貝。
4. 重用 `rn_m2v_target_new` 配置三個可原地繪製的 Private VRAM 目標。[核心登記](../../RedNavi/rn_dcn_target_binding.h) 只從同一任務的唯一工作 VM 查找實際 BO、映射偏移、連續範圍、對齊和所有權。GPU 虛擬位址只用於查詢。核心固定 BO，DCN 僅接收解出的 VRAM 位址。任一目標解除映射、工作連線結束或權限失效會撤銷綁定。
5. [租約](../../RedNavi/rn_dcn_bound_targets.h) 4 至 6 和 CPU 槽 1 至 3 分開。新 ACQUIRE 請求長度為 48 bytes，lease.reserved 回傳 epoch，FINISH.reserved 必須為零。GPU 完成、實際 IOSurface 解鎖後才交付 READY。Accel2 對上正確 seed 才能呈現。仍在掃描、等待切換、已排定、被較新請求取代但未確認釋放、尚未消費或仍有 GPU 寫入的目標都不能重用。
6. 無權、舊版、忙碌或格式不合時，正常編碼原畫面。GPU 已完成但交付失敗時，由獨立佇列完整讀回 8,294,400 bytes，寫回並重新解鎖後才交給 CPU。無法確認完成或回復失敗會回報錯誤並停用該池。模式切換和休眠撤銷舊代次。連線結束時需確認已離開掃描才能解釘。核心按目的地保留尚無有效主機畫面的 seed，32 筆用盡時拒絕新的直接目的地。

## 共用影像、局部回寫與交接

- 同一裝置的匯入表按 IOSurface ID、位址和長度找出相同匯入。描述、偏移和列距都符合的包裝共用同一份 GPU 紋理及描述符。不同描述、紋理視圖、CPU 改寫或無法確認原地綁定時停用局部回寫或使基準失效。
- 只在已成功回寫、非零 seed 連續且與同一根影像一致的情況下，單一 LOAD／STORE 可按所有已知繪製的裁切矩形外框回寫。外框最多為整幅的四分之一。完整 clear、多個通道、未追蹤的寫入、未完成的前一筆、不同步的 seed 或大範圍更新都保留完整同步。
- 同佇列可依提交順序讀取待完成的 GPU 版本，後續命令繼承前項錯誤。跨佇列、別名或依賴深度達上限時，在提交鎖外等待。失敗內容需新的外部版本或已證實的完整覆寫才能恢復。
- 只有合成器明確以 `rnKeepOutputOnQueue:` 指定、沒有事件和 drawable 的唯一合格輸出可提早返回及略過回寫。生產者要保留紋理，在主機或外部讀者接手前完成一般的完整回寫。普通命令保持原有的 fence、解鎖、呈現與回呼順序。這個機制不提供跨程序 fence。

## 驗證及讀數

`make test` 包含核心狀態機與 macOS 傳輸 ABI 測試。設有外置配方的 macOS 主機也會執行 `make test-m2v-p0`，以真實 IOSurface 驗證資格選擇、失敗、整幅回復和交接。主機測試不向實機提交顯示工作。

`rn_m2v_ws_compositor BUNDLE --p0` 是需在獨立測試環境顯式執行的離屏 GPU 測試。傳入通用探測版套件的絕對路徑。測試驗證整幅綠底、右下角 576×360 紅區、第二個包裝讀取佇列上的藍色畫面和主機恢復。這次只編譯了此測試。既有[原地目標離屏驗證](direct-scanout.md)另有獨立紀錄。

`rnOutputUsage:` 和 pacing 的 `region_exports`、`region_bytes`、`local_outputs`、`chained` 反映編碼選擇與邏輯位元組數。核心的 `navi33-render-targets` 依序記錄取得、完成、取消、拒絕、提交呈現和撤銷狀態。實體驗收仍須另核對 DCN latch、回退、GPU 傳輸、主機與 CPU 寫入量和實際畫面。實機工作需保留 SSH、獨立顯示和復原 EFI。
