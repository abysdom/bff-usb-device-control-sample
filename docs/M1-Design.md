# M1 (Discovery) 設計文件

本文件記錄 M1 的決策與各檔案職責。程式碼註解一律使用英文。

## 1. 已定案的決策

| 項目 | 決策 |
|---|---|
| S1 | 假設在 `BFF_DEVICE_ADD` 同步送出 `IOCTL_INTERNAL_USB_GET_DEVICE_CONFIG_INFO` 不會卡住。不實作 work item 備案 |
| S2 | **原假設已證偽,已修正。** 實測:callback 回傳 `STATUS_NOT_SUPPORTED` 時 usbccgp **不會**沿用預設分組,PnP manager 會移除整個 composite 裝置(裝置管理員 code 10)。改為一律回傳 `STATUS_SUCCESS` 且不提供 function descriptor,composite 裝置可正常啟動(實測)。見第 10 節 |
| S4 | 以 Extension INF 安裝,比對 hub(取代 USB class `UpperFilters`) |
| S5 | 最小版本:不代理其他廠商的 interface,只做惰性逾時保底 |
| S6 | `BffDeviceWdmAcquireRemoveLock` 回傳 `NTSTATUS`(假設 `STATUS_SUCCESS` / `STATUS_DELETE_PENDING`) |

## 2. 型別命名

所有型別改用 `USBBFF_` 前綴(例如 `USBBFF_DEVICE_CONTEXT`),避免與 WDK USB 標頭已定義的名稱衝突。Spec 範例中的 `USB_DEVICE_CONTEXT` 等名稱視為概念名稱。

## 3. M1 檔案

| 檔案 | 狀態 | 職責 |
|---|---|---|
| `UsbBffClient.h` | 已完成 | 型別、旗標、原型 |
| `UsbClassification.c` | 已完成 | 字串/ID 解析、類別對應、descriptor 走訪(純函式) |
| `UsbIdentity.c` | 已完成 | Path A;以 PnP 查詢(QUERY_ID / QUERY_DEVICE_TEXT / QUERY_CAPABILITIES)取得 instance id、serial、container id、location、port |
| `Inventory.c` | 已完成 | client 自有 child list、snapshot、惰性逾時判斷 |
| `Device.c` | 已完成 | 上層 filter `WDFDEVICE`、`BFF_DEVICE_ADD` / `BFF_DEVICE_REMOVE` |
| `Pnp.c` | 已完成 | `START_DEVICE`(記錄啟動時間)、`SURPRISE_REMOVAL`、`QUERY_INTERFACE` 與 `USBC_START_DEVICE_CALLBACK`(Path B;M1 一律回傳 `STATUS_SUCCESS`;M2 起僅在已強制的 Block 且 `FailCallback` 時回傳 `STATUS_NOT_SUPPORTED`,見 `M2-Design.md` §6.3)、`QUERY_ID`(hub compatible ID 注入) |
| `Driver.c` | 已完成 | `DriverEntry`、BFF 初始化(目前以 `USBBFF_LOG` 代替 WPP) |
| `Control.c` | 已完成 | `GET_VERSION` / `ENUM_DEVICES`;M2 起另含 `GET_CAPABILITIES` 與 policy IOCTL(見 `M2-Design.md` §9;SDDL 限 SYSTEM 與 Administrators) |
| `shared/UsbBffProtocol.h` | 已完成 | user/kernel 共用的 IOCTL 與 V1 結構 |
| `app/UsbDeviceControlConsole/main.c` | 已完成 | 最小 user-mode 主控台:`-v` 詳細、`-w` 監看變化(需以系統管理員執行) |
| `install/UsbBffClient.inx` | 已完成 | Extension INF(UTF-16LE with BOM,符合 `.gitattributes`) |
| `install/install.vcxproj`、`driver/UsbBffClient/UsbBffClient.vcxproj`、`UsbBffSample.sln` | 已完成 | x64 only 的建置專案;BFF 以原始碼直接編入(未使用 BFF 的 static library 專案) |
| `docs/M1-Bringup.md` | 已完成 | 測試機 bring-up 與失敗判斷 |

## 4. Identity 取得流程

```text
BFF_DEVICE_ADD (PASSIVE_LEVEL, before inventory insert; the child PDO is NOT yet reported to PnP)
  1. NodeKind = Device                      (Path A promotes it to Hub when the device class is 09)
  2. UsbBffIdentityQueryHubConfigInfo()     Path A: internal IOCTL -> VID/PID/REV, compatible ids, description
  3. UsbBffIdentityQueryConnection()        PnP queries sent down the child stack:
                                              QUERY_ID (DeviceID, InstanceID, ContainerID),
                                              QUERY_DEVICE_TEXT (location), QUERY_CAPABILITIES (port)
  4. non-composite -> IdentityReady; composite -> IdentityPending
  5. insert into inventory

Composite devices
  Only the hub-provided ids are available (VID/PID/REV, USB\COMPOSITE) -> Category = Composite,
  no interface-level information. After 10 seconds the inventory reports IdentityComplete with
  the U flag (descriptors unavailable). See section 10.
```

**時序規則:** `BFF_DEVICE_ADD` 在 BusRelations 後處理中被呼叫,此時 child PDO 尚未回報給 PnP manager,**沒有 devnode**。因此這裡不得使用 `IoGetDeviceProperty` / `IoGetDevicePropertyData`;所有資訊都改為向 child stack 往下送請求取得(與 PnP manager 稍後所做的查詢相同)。這同樣是一個假設(性質與 S1 相同):hub driver 在 PDO 尚未回報時就會回答這些請求。

**不做 root hub 判斷:** 本 driver 只安裝在 root hub 與 hub 上(見 INF),它的 child 一律是一般裝置或 hub,不會是 root hub。`UsbBffIdentityClassifyNode` 已移除;`UsbBffNodeRootHub` 僅保留為協定數值,不會被指派。若有人手動把 filter 裝到 host controller 上,root hub 會被當作一般裝置處理(Path A 可能失敗,屬非致命)。

規則:`BFF_DEVICE_ADD` 一律回傳 `STATUS_SUCCESS`。回傳失敗會讓 BFF 遮蔽該 PDO,裝置會從系統消失。Identity 查詢失敗只降低 `IdentityFlags` 的完整度。

## 5. S5 最小版本:惰性逾時

- `UsbBffPnpStart` 在向下轉送成功後記錄 `StartTime100ns = KeQueryInterruptTime()`,並設定 `State = Started`。
- 不使用 timer。`InventorySnapshot` 在 inventory lock 之下計算 `IdentityComplete`:non-composite 或已收到 descriptor 為 TRUE;composite、已 Started、尚無 `USBBFF_ID_SRC_DESCRIPTORS` 且超過 10 秒,也為 TRUE,並在快照中加上 `USBBFF_ID_DESCRIPTORS_UNAVAILABLE`;其餘為 FALSE。儲存的 `State` 與 `IdentityFlags` 不被修改。
- 這與先前版本不同:不再把已 Started 的裝置回報成 `IdentityReady`(那會讓狀態倒退),改用獨立的 `IdentityComplete` 欄位。
- 目前 composite 裝置沒有 descriptor 來源,所以逾時必然發生(`U` 旗標)。若日後實作 URB 方式(第 10 節 A),逾時只在 URB 失敗時才會用到。

## 6. Extension INF 與 `install/` 專案

### 6.1 專案結構調整

- `install.inx` 由 sample 的 root-enumerated 裝置安裝,改為 Extension INF `UsbBffClient.inx`。
- 不再包含 `mp.sys` 與 `devgen`/`root\mp` 的安裝步驟。
- `install.vcxproj` 維持 `Utility` / `DriverType=Package`,ProjectReference 只指向 `UsbBffClient`。
- INF 檔案編碼維持 UTF-16LE with BOM(見 `.gitattributes`)。

### 6.2 INF 骨架

```ini
[Version]
Signature   = "$WINDOWS NT$"
Class       = Extension
ClassGuid   = {e2f84ce7-8efa-411c-aa69-97454ca4cb57}
ExtensionId = {00000000-0000-0000-0000-000000000000} ; TODO: generate a unique GUID
Provider    = %ManufacturerName%
CatalogFile = UsbBffClient.cat
DriverVer   = ; set by stampinf
PnpLockdown = 1

[Manufacturer]
%ManufacturerName% = Standard,NT$ARCH$.10.0...18362

[Standard.NT$ARCH$.10.0...18362]
; Restricted to Windows 10 1903+ ([DDInstall.Filters]; DIRID 13 needs 1709).
; Root hubs by hardware id; all other hubs through the id injected by the driver (section 11).
%RootHub.Desc%       = UsbBff_Install, USB\ROOT_HUB
%RootHub20.Desc%     = UsbBff_Install, USB\ROOT_HUB20
%RootHub30.Desc%     = UsbBff_Install, USB\ROOT_HUB30
%GenericUsbHub.Desc% = UsbBff_Install, BFF\GENERIC_USB_HUB

[UsbBff_Install.NT]

[UsbBff_Install.NT.Filters]
; Declarative filter model (Windows 10 1903+); no UpperFilters registry value is written.
AddFilter = UsbBffClient,, UsbBff_Filter_Inst

[UsbBff_Filter_Inst]
FilterPosition = Upper

[UsbBff_Install.NT.Services]
; No SPSVCINST_ASSOCSERVICE: the base hub driver owns the function service.
AddService = UsbBffClient,, UsbBff_Service_Inst

[UsbBff_Service_Inst]
DisplayName   = %UsbBff.SvcDesc%
ServiceType   = 1  ; SERVICE_KERNEL_DRIVER
StartType     = 3  ; SERVICE_DEMAND_START
ErrorControl  = 1  ; SERVICE_ERROR_NORMAL
ServiceBinary = %13%\UsbBffClient.sys
```

還需要 `[SourceDisksNames]`、`[SourceDisksFiles]`、`[DestinationDirs]`、`[UsbBff_Install.NT.Wdf]`(KMDF section)與 `[Strings]`,寫法參考 `BusFilter.inx`。

### 6.3 與 class filter 的差異

- 只載入到比對到的 hub,不會載入到 host controller。
- 使用宣告式 filter(`[DDInstall.Filters]` / `AddFilter`),不寫入 `UpperFilters` 登錄值(InfVerif 警告 1384)。因此 INF 的 `TargetOSVersion` 為 Windows 10 1903(build 18362)以上。
- 移除 driver package 即可還原,不需要手動編輯 class key。
- `USB\ROOT_HUB` 跳過邏輯保留為防禦性檢查。

## 7. 未經驗證的假設(首次建置/實測檢查清單)

1. 標頭引入順序(`usbspec.h`、`usbdi.h` 先於 `usbioctl.h`、`usbbusif.h`)能在 WDK 26100 編譯。
2. `HUB_DEVICE_CONFIG_INFO` 的 `Version` 值與欄位名稱,`USB_ID_STRING` 的欄位名稱與 buffer 釋放方式(S3)。隔離在 `UsbIdentity.c` 的 `UsbBffp*IdString` 與 `UsbBffpSendHubConfigInfo`。
3. root hub 的實際 hardware ID(`USB\ROOT_HUB20` / `USB\ROOT_HUB30`),以及 Inf2Cat 是否接受它們(B2.6.4.9 只明列 `Class_` 格式,root hub ID 是否會被擋尚未確認)。
4. Extension INF 追加的 `UpperFilters` 確實載入到 hub FDO(用 `!devstack` 確認)。
5. S1 的假設。S2 已由實測修正(見第 10 節),但「成功且不提供 function descriptor」對 interface 分組的影響尚未比對。
6. `UsbBffIfaceReference` 以 `NULL` 作為 `BffDeviceWdmAcquireRemoveLock` 的 tag 是否被接受。
7. `bff.h` 中 S6 的實際簽章。
8. InfVerif 與 Inf2Cat 對 Extension INF 的接受程度。

## 8. 驗收測試矩陣

隨身碟(non-composite)、鍵盤、USB 麥克風、含 HID + Mass Storage 的 composite 裝置、無 serial 的裝置(**在 xHCI 環境測試**;EHCI 與外接 hub 底下的裝置目前不會出現,見 §9)、反覆插拔與 surprise removal,全程開啟 Driver Verifier。

## 9. 已知限制:外接 hub 與 Generic USB Hub

- Inf2Cat 規則 B2.6.4.9 禁止第三方 INF 以 compatible ID(`USB\Class_09` 等)比對 USB 裝置,所以 INF 不能直接比對一般 hub。
- 實測觀察:`USB\ROOT_HUB30`(xHCI)直接列出下屬裝置;`USB\ROOT_HUB20`(EHCI)底下先有一個 Generic USB Hub,裝置在它之下。
- 解法見第 11 節(hub compatible ID 注入)。**該解法尚未實測**,在驗證之前,外接 hub 與 EHCI 底下的裝置仍應視為不在涵蓋範圍內。
- 即使注入成功,有自己 driver 的 hub 是否載入本 filter 仍需實測;每個裝置需記錄 parent,日後才能偵測被遮蔽的區域(未實作)。

## 10. Path B:`USBC_START_DEVICE_CALLBACK`

### 實測結果

| callback 的回傳 | 結果 |
|---|---|
| `STATUS_NOT_SUPPORTED` | **失敗。** usbccgp 不會沿用預設分組,PnP manager 移除整個 composite 裝置,裝置管理員顯示 code 10。原假設 S2 不成立 |
| `STATUS_SUCCESS`(不提供 function descriptor) | **composite 裝置可正常啟動** |

M1 callback **一律回傳 `STATUS_SUCCESS`**,包含 descriptor 為 NULL、descriptor 格式異常、inventory 找不到該 PDO 等所有路徑。M2 起僅在「已強制的 Block 且 `CompositeBlockAction = FailCallback`」時回傳 `STATUS_NOT_SUPPORTED`(見 `M2-Design.md` §6.3);其他路徑仍回傳 `STATUS_SUCCESS`。觀察失敗只記錄,不影響回傳值。

### 實作

- `QUERY_INTERFACE` handler 回應 `USB_BUS_INTERFACE_USBC_CONFIGURATION_GUID`;介面結構由要求端(usbccgp)配置,driver 只填入欄位,其餘清為零。
- callback 沒有 context 參數,只收到 `PdoDeviceObject`,以 PDO 在 inventory 中查找(`UsbBffInventoryApplyDescriptorsByPdo`)。
- callback 輸出 `*FunctionDescriptorBuffer = NULL`、`*FunctionDescriptorBufferLength = 0`。
- Interface reference 只維護診斷用計數,**不使用 BFF 的 RemoveLock**:若要求端沒有對稱呼叫 Dereference,`IRP_MN_REMOVE_DEVICE` 會永遠等待。Context 的生命週期由 stack 順序保證(上方的 usbccgp 先於本 filter 被移除)。因此 Spec §25 示範矩陣中的 `AcquireRemoveLock` / `ReleaseRemoveLock` 在這裡沒有使用。
- 安全閥:`Parameters\EnableCompositeCallback`(DWORD,預設 1),設為 0 時不提供該介面,usbccgp 的行為與沒有本 driver 時相同。

### 這項行為不是文件保證的

文件描述的成功路徑是「提供 `USBC_FUNCTION_DESCRIPTOR` 陣列」,沒有說明回傳成功但不提供任何 function 時 usbccgp 如何處理,也沒有說明失敗時的行為。目前的結論完全來自實測。須知:

1. **尚未比對 interface 分組是否與沒有本 driver 時相同。** 請在同一個 composite 裝置上,分別在有/無本 driver(或 `EnableCompositeCallback` 設為 1/0)的情況下,比對:裝置管理員樹狀結構、各 function 的子裝置(`USB\VID_xxxx&PID_xxxx&MI_00`、`&MI_01` 等)及其 hardware/compatible ID、載入的 driver。
2. 實測涵蓋的裝置種類有限。請至少涵蓋:有 IAD 的 composite、沒有 IAD 的 composite、含 Mass Storage + HID 的裝置、單一 function 但多 interface 的裝置。
3. 不同 Windows 版本的 usbccgp 行為可能不同。

### 對 Spec 的影響

Spec 以此 callback 取得 composite 的 Device Identity,方向可保留,但須補充:(a) 除 M2 的「已強制 Block + `FailCallback`」情況外,callback 必須回傳 `STATUS_SUCCESS`,不得以失敗狀態表示「不處理」;(b) 提供空的 function descriptor 屬於未文件化的行為,須列為已知風險並說明驗證結果;(c) 不應宣稱可用 `STATUS_NOT_SUPPORTED` 退回預設行為。

### 備選方案(未實作)

以 URB 讀取 descriptor(`URB_FUNCTION_GET_DESCRIPTOR_FROM_DEVICE`)仍可作為補充,特別是取得 manufacturer、product、serial 字串(目前只有 string index),且不依賴 usbccgp 的未文件化行為。未驗證:hub 的 PDO 是否接受來自上方 filter 的 URB,以及應在何時送出;新版 USB stack 是否要求 `USBD_CreateHandle` 與 `USBD_UrbAllocate`。

### 教訓

對會影響裝置列舉的 callback,文件沒有說明的行為不能憑假設決定預設值:先在可還原的環境驗證最壞情況。這次假設「失敗 = 沿用預設」就是被實測推翻的例子;而目前採用的「成功且不提供 function」同樣屬於實測結論,不是文件保證。

## 11. Hub compatible ID 注入

目的:讓一般 hub(含外接 hub、EHCI 底下的 Generic USB Hub)也載入本 filter,而不需要事先知道任何 hub 的 hardware ID,也不違反 B2.6.4.9。

流程:

```text
root hub stack (filter loaded by hardware id: USB\ROOT_HUB / ROOT_HUB20 / ROOT_HUB30)
  BusRelations -> BFF finds a child PDO -> UsbBffDeviceAdd -> Path A -> NodeKind = Hub
  PnP manager: IRP_MN_QUERY_ID (BusQueryCompatibleIDs) -> UsbBffPnpQueryId
     -> lower drivers answer, then BFF\GENERIC_USB_HUB is appended to the list
  PnP manager matches the Extension INF (BFF\GENERIC_USB_HUB) -> this driver is added to the hub's own stack
  that hub's children are now handled the same way (recursive)
```

設計規則:

- 只處理 `NodeKind == Hub` 的 child 的 `BusQueryCompatibleIDs`;其他裝置與其他 ID 類型一律原樣轉送。
- **不修改 Device ID 與 Instance ID**(它們決定 devnode 的身分)。
- ID 為 `BFF\GENERIC_USB_HUB`,刻意不用 `USB\` 格式。附加在清單最後,使原有 ID 的位置不變;已存在時不重複加入(冪等)。
- 失敗(格式異常、記憶體不足)時保持原清單不變。
- Extension INF 不與 base driver 競爭排名,hub 的 base driver 仍是 inbox 的 hub driver。
- 安全閥:`Parameters\EnableHubIdInjection`(DWORD,預設 1),設為 0 時完全不修改 compatible ID。

未驗證:

1. 已安裝的 hub 不會因 ID 改變自動重新比對,可能需要重新啟動該 hub 或重新開機;可靠的觸發方式尚未確認。
2. 有自己 driver 的 hub:Extension INF 是否仍套用(我認為只要 model 比對到任一 hardware/compatible ID 即套用)。
3. 認證與簽章:技術上避開了 B2.6.4.9 的字面格式,但審查者可能認為這是繞過規則。DLP 業者出貨前須向 Microsoft 確認。
4. 其他工具會看到 hub 多出一個 compatible ID。
5. `QUERY_ID` 回傳的 multi-sz 大小未知,掃描以 4096 個字元為上限;格式正確的清單一定在自己的配置範圍內結束。

## 12. 登錄設定

由 `UsbBffClient.inx` 的 `[UsbBff_Service_AddReg]` 在安裝時寫入(`FLG_ADDREG_NOCLOBBER`,重新安裝不覆蓋管理員已修改的值),driver 於 `DriverEntry` 讀取,修改後需重新載入 driver(或重新開機)才會生效。

| 值(`HKLM\SYSTEM\CurrentControlSet\Services\UsbBffClient\Parameters`) | 預設 | 作用 |
|---|---|---|
| `EnableCompositeCallback` (DWORD) | 1 | 0 = 不提供 composite 設定介面(關閉 Path B) |
| `EnableHubIdInjection` (DWORD) | 1 | 0 = 不修改 hub 子裝置的 compatible ID |
| `EnableEnforcement` (DWORD) | 1 | M2 起使用;0 = 僅記錄,不封鎖或撤銷(見 `M2-Design.md` §11) |
| `NoPolicyDecision` (DWORD) | 1 | M2 起使用;1 = Allow(fail-open),2 = Audit(見 `M2-Design.md` §11) |
