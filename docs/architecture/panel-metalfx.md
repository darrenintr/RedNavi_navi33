# RedNavi 控制面板、MetalFX 升頻及補幀

2026-12-27，主要目標為 RX 7600（Navi 33，`1002:7480`）。兩個實驗版都可透過 MetalFX 描述器建立 FSR 3.1.4 升頻器和補幀器。SwiftShader 已在 CPU 執行 AMD 的運算程式。**現有桌面版未換裝，外置 M2V 的真實遊戲、GPU 傳輸、畫面與幀率仍待實機驗證。**

| 版本 | 可轉接的呼叫 | 輸出位置 |
| --- | --- | --- |
| 倉庫內 RedNaviMTL 離屏版 | 一般 MetalFX 和 Metal 4 的升頻與插幀工廠，另有顯式擴充方法 | `build/fsr314/Offscreen/RedNaviMTLDriver.bundle` |
| 外置 rn-m2v 的 `fx314` 候選版 | 一般 MetalFX 與 `MTLCommandBuffer`，沒有 Metal 4 前端 | `build/fsr314/M2V/RedNaviMTLDriver.bundle`，未簽署、不含 VCN 和 DCN 直送 |
| 預設桌面版 | 維持原有行為，面板仍可儲存轉接偏好 | 以上兩個目標都不會修改安裝目錄 |

## 面板

在 Intel Mac 上使用 macOS 13 或以上的 SDK 和系統。建置只產生獨立的 App，無需重建或安裝 kext、Metal bundle，也無需管理員權限。

```sh
make panel
open build/Release/RedNaviPanel.app
```

功能參考 AMD Adrenalin 的[效能監測](https://www.amd.com/en/resources/support-articles/faqs/DH3-038.html)和[個別遊戲設定](https://www.amd.com/en/resources/support-articles/faqs/dh3-012.html)。

- **效能監測**每秒讀取一次 `RedNaviAccel2` 的 `PerformanceStatistics`，保留約 60 秒。顯存分母是驅動記憶體池已用加尚餘容量。溫度優先採用邊緣溫度，缺少時驅動改報熱點。時脈、溫度、功率和風扇是快取值，沒有獨立時間戳。缺值顯示「—」。暫停會停止讀取。
- **應用程式**列出 `RedNaviUsageSubmitter` 的顯存和各引擎累計提交次數。圖形欄包含運算，提交次數不能換算成 FPS。程序可能已結束。參見 [Accel2 統計發布](../../RedNaviAccel2/kern_accel2.cpp)和 [Probe 快取來源](../../RedNavi/kern_probe.cpp)。
- **啟動設定**按 `.app` 路徑儲存在當前使用者的偏好設定。選取應用程式、切換選項並按「啟動」。面板只透過 `NSWorkspace` 向新程序傳入下表中的變數，已執行的程式須先退出。重設後重新啟動即可恢復預設。從 Finder 開啟不會套用設定。子程序可能不繼承環境。
- **MetalFX** 按 [AMD 的五種比例](https://gpuopen.com/manuals/fidelityfx_sdk/techniques/super-resolution-upscaler/)試算渲染尺寸、像素佔比和抖動週期。遵照 3.1.4 的計算方式逐軸向下取整。1920 × 1080 的 Quality 為 1280 × 720，輸入佔 44.4%，抖動週期為 18 幀。試算不會修改遊戲解析度、顯示模式或升頻器。實際轉接開關在「應用程式」。

| 允許的啟動設定 | 何時提供 | 作用 |
| --- | --- | --- |
| `MTL_HUD_ENABLED=1` | 所有配置 | 請求 [Apple Metal 效能 HUD](https://developer.apple.com/documentation/xcode/monitoring-your-metal-apps-graphics-performance/)，由應用程式及系統決定能否顯示 |
| `RN_VT_DECODER_REGISTER=0` | 倉庫內版，或含 `MacOS/librn_vcn.dylib` 的外置版 | 停用 RedNavi 的 VideoToolbox 解碼器註冊。外置桌面版只在符合條件的 Chrome GPU 輔助程序讀取 |
| `RN_METAL_REQUEST=1` | 倉庫內版 | 在 gate 1 請求准入，仍受停用與排除規則限制 |
| `RN_MTL_EXPERIMENTAL_METAL4=1` | 倉庫內版、macOS 26+、選中 Navi 33 | 請求實驗性 API。仍需通過准入與 RADV 裝置檢查，並由應用程式主動使用 |
| `RN_METALFX_FSR314=scale` 或 `generate` | 標示 `RNMetalFXVersion=3.1.4` 的相容版、macOS 26+、Navi 33 | 只轉接時間升頻，或同時允許遊戲建立插幀器。倉庫內版會一併請求實驗性 Metal 4 |
| `RN_METALFX_EXECUTABLE` | 與上一項同時提供 | 選取的 App 主執行檔絕對路徑。程序會比對實際檔案的裝置編號和 inode |

[辨識邏輯](../../RedNaviPanel/PanelModel.swift)只讀取標準安裝位置的 Info.plist 和檔案佈局。優先辨識 `Contents/MacOS/librn_m2v.dylib`，其次是 `Contents/Resources/vk/librn_air2spirv.dylib`。磁碟版本可能與現有程序載入的版本不同。`RedNaviMetalGate=2` 也不代表外置版會接受一般遊戲。面板不寫入准入清單、boot-args、SMU、EFI 或 WindowServer 設定。

## 遊戲自動轉接

在「應用程式」選取遊戲的 `.app`，把「MetalFX 轉接」設為「FSR 3.1.4 升頻」或「升頻及補幀」，然後從面板啟動。預設為關閉。從啟動器另開的遊戲需要選擇實際執行遊戲的 App。面板沒有對系統框架或其他程序注入程式碼。

1. [轉接程式](../../RedNaviFX/RNFXRouting.m) 只接受指定執行檔與兩種明確的模式，拒絕 root。外置版還要通過 `plugin/fx314.m` 和 `plugin/plugin_ws.m` 的檢查，包含非系統 App、停用與排除規則、正確的加速器服務、gate 2 及 Navi 33 Vulkan 裝置。倉庫內版仍需通過 [Metal 4 准入](../../RedNaviMTL/rn_mtl4.inc)。
2. 在該程序中，透過 Objective-C runtime 暫時替換 Apple 時間升頻及插幀描述器的支援查詢和建立方法。只有指定的 RedNavi 裝置類別及通過檢查的實例會走 FSR，其他裝置呼叫原有方法。外置版保留 Apple 的 Metal 4 方法。關閉轉接後重新啟動遊戲即可還原。
3. 遊戲須已使用相容的 MetalFX API。只選升頻時，目標裝置對插幀查詢回覆不支援。選擇補幀時，遊戲仍須建立 [MTLFXFrameInterpolatorDescriptor](https://developer.apple.com/documentation/metalfx/mtlfxframeinterpolatordescriptor)，編碼中間幀及安排兩幀的顯示順序。沒有深度、運動向量或插幀呼叫的遊戲不會自動多出畫面。每次 drawable 提交仍只發布一次。
4. 一般時間升頻 API 缺少相機參數。自動模式預設近遠平面為 0.1 和 1000、垂直視角 60°、每單位一公尺、線性 SDR。以相鄰兩次編碼的時間差估算幀時間，第一幀約 16.67 ms，間隔超過 250 ms 會重設歷史。投影或時序不同時可能產生殘影。可修改的遊戲可直接傳入 `RNFXCamera`。

## FSR 3.1.4 與補幀實作

採用 [AMD FidelityFX SDK v1.1.4](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/releases/tag/v1.1.4) 的 [FSR 3.1.4 時間升頻器](https://gpuopen.com/manuals/fidelityfx_sdk/techniques/super-resolution-upscaler/)。此處是 RedNavi 的實驗移植，未使用 Windows DLL。SDK 維持獨立 Git checkout，原始碼及編譯輸出均不納入版本控制。產出的離屏 bundle 包含 [AMD 的 MIT 授權](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/blob/v1.1.4/LICENSE.txt)。LGPL 翻譯器依然分開管理。

1. [RNTemporalScaler](../../RedNaviFX/RNTemporalScaler.m) 實作 Apple 的 [MTL4FXTemporalScaler](https://developer.apple.com/documentation/metalfx/mtl4fxtemporalscaler)。除轉接一般工廠外，倉庫內渲染器也可主動選用 [RNFSR314Device](../../RedNaviFX/RNFSR314.h) 的擴充方法。這個方法只在專項建置中註冊，保留 [Metal 4 的准入檢查](../../RedNaviMTL/rn_mtl4.inc)。需要 `RN_MTL_EXPERIMENTAL_METAL4=1`、已准入的程序及 Navi 33 RADV 裝置。
2. [RNFSR314.mm](../../RedNaviFX/RNFSR314.mm) 實作 AMD `FfxInterface` 中升頻器需要的回呼，建立 context、內部歷史紋理及三張共用深度和運動紋理。每幀呼叫實際 `ffxFsr3UpscalerContextDispatch`。依次記錄輸入準備、亮度金字塔、明暗變化金字塔、明暗變化、反應遮罩準備、亮度不穩定度及時間累積七個計算步驟。
3. [倉庫內驅動接合程式](../../RedNaviFX/RNFSR314Bridge.inc) 使用編譯時內嵌的 SPIR-V，在原有裝置建立管線。資料經 Metal 4 argument table 記錄到呼叫端的命令緩衝區。升頻前後加入可見性屏障，步驟間沿用 [RedNavi 的串行運算屏障](../../RedNaviMTL/rn_vk.c)。不另開 Vulkan 裝置，不把 Metal ID 當作 Vulkan handle。
4. [著色器建置工具](../../tools/rn_fsr314_shaders.py) 使用 glslang 編譯 FP32 路徑及四組 HDR／反向深度組合，從 SPIR-V 讀取工作群組大小和資源綁定。暫存標頭把亮度歷史改為與 SDK 分配一致的 RGBA16F，見 [AMD 問題單 #161](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/issues/161)，並明確指定輸出格式。[macOS 相容標頭](../../RedNaviFX/RNFSR314Port.hpp) 補上陣列與字串函式，為四位元組 `wchar_t` 增大 context 容量，保留 AMD 的編譯期大小檢查。
5. [RNFrameInterpolator](../../RedNaviFX/RNFrameInterpolator.h) 實作 [MTL4FXFrameInterpolator](https://developer.apple.com/documentation/metalfx/mtl4fxframeinterpolator)。依次呼叫 AMD 的 `ffxFrameInterpolationPrepare`、`ffxOpticalflowContextDispatch` 與 `ffxFrameInterpolationDispatch`。SDK 1.1.4 內的 [Frame Interpolation](https://gpuopen.com/manuals/fidelityfx_sdk/techniques/frame-interpolation/) 為 1.1.3，Optical Flow 為 1.1.2。建置七個光流步驟、十個插幀步驟的正反深度版本和九個清除程式。暫存標頭用工作群組共用原子操作合併 64 個執行緒的結果，兼容 SwiftShader 較小的子群組。SDK 未供應的光流信心紋理採用空資源讀值 0。

### 外置 M2V 命令與輸出

外置倉庫的 `fx314` Cargo 功能及 `plugin/fx314.h` 只增加 `rn_m2v_fx_device` 一個 C 入口。`src/abi/fx314.rs` 提供同一 Vulkan 邏輯裝置的函式查找、記憶體類別及受佇列鎖保護的提交回呼。等候專屬 fence 時會先釋放佇列鎖。LGPL 翻譯器與其原始碼留在外置倉庫。

[外置 Vulkan 接合程式](../../RedNaviFX/RNFXVulkan.mm) 自行管理效果所需的 Vulkan 映像及管線。`plugin/fx314.m` 在編碼時加入輸入 blit，提交時等候前段完成，從共用緩衝區複製資料至 FX 暫存區，執行 Vulkan 工作，再把讀回結果交給下一段 blit。此法有同步和 CPU 複製成本。外層的排程、發布、錯誤及完成回呼順序保持不變。傳輸或運算失敗後不再發布輸出。

每個公開命令緩衝區最多兩次效果呼叫，可在同一緩衝區依序升頻和補幀。每個公開名額保留三個底層緩衝區，避免佇列上限為一時等待自己的未提交工作。呼叫 FX 前不可已有 IOSurface 寫入。讀回、補幀及重用輸出均保留完整主機路徑，停用 DCN 直送和 `keep_local`。

### 應用程式端

下列片段適用於可修改的渲染器。每個視角只建立一次 scaler，固定使用同一串行佇列並依序提交。先檢查方法是否存在和建立結果。無法使用時繼續用應用程式原本的升頻路徑。Apple 原生路徑仍須自行檢查 [supportsMetal4FX](https://developer.apple.com/documentation/metalfx/mtlfxtemporalscalerdescriptor/supportsmetal4fx%28_%3A%29) 及建立結果。顯式方法不需要開啟工廠轉接，也不改變裝置對 Metal 4 家族的回覆。

```objc
#import "RNFSR314.h"

static RNTemporalScaler *createScaler(id<MTLDevice> device) {
    if (![device respondsToSelector:@selector(rn_fsr314TemporalScalerWithDescriptor:)]) return nil;
    MTLFXTemporalScalerDescriptor *d = [MTLFXTemporalScalerDescriptor new];
    d.inputWidth = 1280;
    d.inputHeight = 720;
    d.outputWidth = 1920;
    d.outputHeight = 1080;
    d.colorTextureFormat = d.outputTextureFormat = MTLPixelFormatRGBA16Float;
    d.depthTextureFormat = MTLPixelFormatDepth32Float;
    d.motionTextureFormat = MTLPixelFormatRG16Float;
    d.autoExposureEnabled = YES;
    return [(id<RNFSR314Device>)device rn_fsr314TemporalScalerWithDescriptor:d];
}

static void encodeFrame(RNTemporalScaler *s, id<MTL4CommandBuffer> commands,
                        id<MTLTexture> color, id<MTLTexture> depth,
                        id<MTLTexture> motion, id<MTLTexture> output,
                        RNFXCamera camera, float jitterX, float jitterY,
                        float preExposure, BOOL reversed, BOOL cut) {
    s.colorTexture = color;
    s.depthTexture = depth;
    s.motionTexture = motion;
    s.outputTexture = output;
    s.motionVectorScaleX = s.motionVectorScaleY = 1; // motion already in pixels
    s.jitterOffsetX = jitterX;
    s.jitterOffsetY = jitterY;
    s.preExposure = preExposure;
    s.depthReversed = reversed;
    s.reset = cut;
    s.camera = camera;
    [s encodeToCommandBuffer:commands];
}
```

| 遊戲傳入的資料 | 轉換規則及限制 |
| --- | --- |
| 顏色及輸出 | 線性 RGBA16Float，單層單樣本 2D，輸出為 private 可寫紋理。輸入寬高各至少 64，固定尺寸、等比例 1 至 3 倍，容許 SDK 逐軸取整 |
| 深度與運動 | Depth32Float、RG16Float，皆為渲染尺寸。運動從當前位置指向上一幀，保留 X/Y 的正負比例。渲染使用亞像素抖動，運動向量不包含抖動 |
| 抖動、曝光與遮罩 | 傳入像素單位抖動、正的 preExposure、選用 R8Unorm 反應遮罩。只接受自動曝光，避免把 MetalFX 的 R16F 曝光紋理當作 AMD 的 R32F |
| 逐幀相機資料 | 一般時間升頻協定沒有完整的相機與計時欄位。顯式介面需要應用程式每幀額外提供毫秒、有限的物理近遠距離、垂直視角弧度、每單位公尺數與線性 HDR 狀態。反向深度時設定反轉旗標並交換傳給 SDK 的平面值 |
| 歷史與同步 | 第一幀、相機切換的 reset、深度方向或 HDR 改變、上次記錄失敗均要求捨棄歷史。切換 HDR 或深度方向會重建 context。明確傳入的 Metal fence 暫不支援 |

使用同一裝置上的獨立紋理，避免 heap、別名、IOSurface、紋理視圖和 buffer 紋理。輸入需具備 `MTLTextureUsageShaderRead`，輸出具備 `MTLTextureUsageShaderWrite`。結束前一個 encoder 後再呼叫升頻器。第一幀按實際資料延遲建立管線和 context。輸入不合規或記錄失敗會拋出例外，須棄用該命令緩衝區，不能拿未完成的輸出顯示。取消或提交失敗後應重新建立 scaler。目前未加入降噪、RCAS 銳化或動態解析度。

### 插幀資料和時序

- 遊戲每個視角建立一個插幀器。可用獨立的插幀器，或把同一裝置、相同尺寸的 RedNavi scaler 傳給 `descriptor.scaler`。每個視角必須依序提交，取消或失敗後重新建立效果。
- `colorTexture` 和 `prevColorTexture` 為顯示尺寸、尚未合成介面的線性 RGBA16Float，採 scRGB 的 SDR 白點 80 cd/m²。輸入深度和運動向量仍為渲染尺寸。補幀輸出和供補幀讀取的升頻輸出均要可讀寫，使用獨立 private 紋理。暫不支援 UI 紋理、已合成 UI 或顯式 fence。
- 傳入真實近遠平面、寬高比、垂直視角（度）、`deltaTime`（秒）、抖動和運動比例。轉接器會換算成弧度與毫秒。鏡頭切換時設 `shouldResetHistory`。首幀及重設幀可省略前幀，其餘幀須提供前幀。AMD 內部保留上一張已編碼的顏色作為歷史。重設和光流暖機時輸出可能等於當前幀。
- 可參考[一般 MetalFX 串接範例](../../tests/host/rn_fsr314_vulkan_test.m)和[倉庫內 Metal 4 範例](../../tests/host/rn_fsr314_test.m)的描述器與逐幀編碼。測試中的模擬裝置和傳輸只供 CPU 測試。

## 重現建置與測試

面板與一般 host 檢查都不需要下載 AMD SDK。以下額外項目需要 Intel macOS 26、相應 SDK、專案既有的 Vulkan 標頭及 glslangValidator。初次可單獨取得 SDK 指定目錄，也可用 `FSR314_SDK` 指定既有 v1.1.4 checkout 的根目錄。工具核對 Git HEAD 為 `c6efa6bf7f2027b3ec94f28578bb5965eabb9e55`。原始 checkout 應保持未修改。

```sh
git clone --depth=1 --branch v1.1.4 --filter=blob:none --sparse \
  https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK.git build/fsr314/amd
git -C build/fsr314/amd sparse-checkout set sdk/include sdk/src/components/fsr3upscaler \
  sdk/src/components/frameinterpolation sdk/src/components/opticalflow sdk/src/shared \
  sdk/src/backends/vk/shaders/fsr3upscaler sdk/src/backends/vk/shaders/frameinterpolation \
  sdk/src/backends/vk/shaders/opticalflow
export FSR314_GLSLANG=/path/to/glslangValidator
export RN_SWIFTSHADER_ICD=/path/to/libvk_swiftshader.dylib
make test-panel test-metal4fx test-metal4fx-legacy
make test-metal4fx-fsr314 test-metal4fx-m2v
make mtl-fsr314
make mtl-m2v-fsr314 RN_M2V_DIR=../rn-m2v
make test-panel-fx-launch
```

- `make fsr314` 只建置靜態庫及著色器。專項測試和離屏 bundle 都會自動建置它。
- [`make test-panel-fx-launch`](../../tests/host/rn_panel_fx_launch.swift) 需在非 root 的圖形工作階段、完成外置候選包後執行。它透過面板設定和 NSWorkspace 啟動暫存背景 App，載入本地候選包，在沒有建立 GPU 裝置的情況下檢查三種模式及錯誤執行檔。測試遵守現有停用和排除規則。
- 兩個像素測試透過 [CPU 啟動器](../../tools/rn_fx_cpu.py) 和 [SwiftShader 防護](../../tests/host/metal_swiftshader_guard.h) 查核 ICD 路徑和裝置。測試在程序內編入驅動原始碼，沒有載入系統外掛或安裝測試版。
- `make test-metal4fx-fsr314` 使用替身裝置身分測試 Apple 描述器、倉庫內紋理、Metal 4 佇列、Vulkan 與 AMD 升頻和插幀程式。實機准入仍須拒絕此裝置。
- `make test-metal4fx-m2v` 測試一般 MetalFX 描述器與外置版使用的 Vulkan 管線。遊戲紋理及 M2V blit 傳輸使用替身，未把 SwiftShader 當成通過准入的 M2V 裝置。
- `make mtl-fsr314` 的產物是 `build/fsr314/Offscreen/RedNaviMTLDriver.bundle`，識別碼為 `org.rednavi.RedNaviMTLPreflight`。使用單獨的建置目錄。RADV 預設取自原來的 `$(OUT)/vk`。這次建置只用內嵌 SPIR-V，AIR 清單為 `mode=none`，未搭載外部翻譯器。若另有相符的翻譯器，可透過原有 `RN_AIR_DIR` 及其驗證程序提供。這個產物僅供離屏驗證，不能放入桌面驅動目錄。
- `make mtl-m2v-fsr314` 執行[獨立建置腳本](../../tools/rn_m2v_fx.sh)。外置倉庫需有 `fx314` 適配程式、已核對的 `.upstream` 和離線 Cargo 依賴。預設載入器在 `$HOME/rednavi/inputs/vk/libvulkan.1.dylib`，RADV 取自已安裝的 bundle，可用 `RN_M2V_LOADER` 和 `RN_M2V_VK_DIR` 指定。腳本在外置 `target/` 下複製並核對來源快照，隔離 Cargo 輸出。通過 ABI 及佇列測試後才更新 `build/fsr314/M2V` 連結。
- 原先 [FSR 4.1.2 描述測試](../../RedNaviFX/RNFSR41.hpp) 仍可用 `make test-metal4fx-fsr FSR_SDK=/path/to/sdk-2.4/Kits/FidelityFX` 重跑。它只用標頭及模擬 dispatch，沒有連到 3.1.4 的執行路徑。

### 與 WindowServer、VCN 和 P0 合併時的條件

- 一般桌面建置維持原有 ABI。選配版的 Rust runtime 要用 `--features fx314`，外掛要同時使用 `RN_M2V_DESKTOP`、`RN_M2V_FX314`、`plugin/fx314.m`、`RNFXVulkan.o`、`libRNFSR314.a`、MetalFX framework 和 libc++。ABI 驗證需一併核對 `plugin/fx314.h`，例如 `tests/runtime_entries.py` 的 `--fx-header plugin/fx314.h`。不能只替換現有桌面版的 dylib。
- WindowServer 保留既有准入及鏡像。合併 VCN 需沿用 `RN_M2V_VCN`、對應的 `video_profile.h`、`librn_vcn.dylib`、FFmpeg 及 Chrome GPU helper 註冊條件。面板在 `Contents/Info.plist` 查核識別碼 `org.rednavi.RedNaviMTLDriver` 與字串 `RNMetalFXVersion=3.1.4`，在 `Contents/MacOS` 分別檢查主程式、`librn_m2v.dylib` 和選配的 `librn_vcn.dylib`。只有真正帶有轉接功能的版本才應寫入 FX 欄位。
- P0 可與 FX 一同連結，但本次快照在 `RN_M2V_FX314` 建置下會停用目標池和 `keep_local`。需要測試 DCN 直送效能時，應使用獨立 P0 版。任何保留額外讀者的畫面都不可當作 `displayOnly`。
- 合併建置要重新產生完整來源與 runtime 清單、納入 SDK 授權，並依 [AGENTS.md](../../AGENTS.md) 重新簽署及驗證相依庫和 bundle。兩個實驗產物均未部署。

## 驗證結果與限制

在 x86_64、macOS 26.7.4、SDK 26.5，使用 glslang 16.7.0 完成下列測試。

| 檢查 | 結果與範圍 |
| --- | --- |
| 面板 | 辨識到 RX 7600、gate 2 及磁碟上的 `rn-m2v 0.0.49` 和 VCN。唯讀取得效能及程序紀錄。測試 App 收到 HUD 與停用解碼器註冊兩個變數。未確認 Chrome 子程序繼承 |
| `test-metal4fx` | Apple 描述器加測試替身，檢查兩種效果的格式、拒絕條件和歷史重設。[路由測試](../../tests/host/rn_metal4fx_routing_test.m)另檢查程序選擇、只升頻模式和其他裝置的原有工廠 |
| `test-metal4fx-legacy` | 僅測倉庫內編碼器，以替身管線檢查紋理槽及保留生命週期。沒有提交工作 |
| [FSR 3.1.4 像素測試](../../tests/host/rn_fsr314_test.m) | SwiftShader CPU 執行 7 次 1280 × 720 → 1920 × 1080 升頻。使用移動的雙色條紋、深度、運動向量、抖動和選用遮罩。各次讀回的 RGB 都是有限值且左右色區正確。相同輸入下，重設歷史令 2,073,600 個像素中的 1,593,440 個綠色通道差值超過 0.001。這項檢查能分辨歷史生效，不能量化畫質提升 |
| 倉庫內插幀 | SwiftShader CPU 執行 14 幀 512 × 256。邊緣從 296 移到 304 時生成位置為 300，重設後輸出回到 160 |
| [外置版 Vulkan 串接](../../tests/host/rn_fsr314_vulkan_test.m) | SwiftShader CPU 執行 9 幀反向深度 256 × 128 → 512 × 256 升頻及補幀。邊緣從 272 移到 280 時生成位置為 276，重設幀為 160。M2V 傳輸用替身 |
| 外置版 ABI 和佇列 | 預設 224/224，FX 225/225 個入口通過邊界檢查。外置 `tests/fx314.m` 使用實際 Objective-C 佇列搭配模擬的傳輸及 FX 工作，檢查單名額串接、錯誤停止、單次發布及回呼 |
| 桌面相容性 | WindowServer + VCN + FX 及再加 P0 的組合均通過離線連結。未載入這兩個組合，未驗證聯合運作 |
| 佇列同步 | 初次用 `MTL4CommitOptions` 等待回呼逾時。本機 SDK 的 options 沒有倉庫內後端讀取的 `feedbackHandlers`。測試改用佇列發出 shared event 訊號並檢查命令狀態，未修改全域回呼行為 |

尚未在 RX 7600 執行這組著色器，沒有遊戲畫質、幀時間、FPS 或功耗結論。硬件測試需要檢查 M2V blit、Vulkan 格式、屏障、邊界像素、長時間歷史穩定性和原生畫面對照，保留 SSH、獨立顯示及救援 EFI。外置 `rn-m2v` 的原生 Metal 4 前端仍待開發。
