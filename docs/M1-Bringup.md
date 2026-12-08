# M1 Bring-up(Path A 驗證)

目標:在測試機上載入 driver,用隨身碟(non-composite)確認 Path A 與 inventory 可用。composite 裝置的 interface 層級資訊由 Path B 取得,見 5.1 節。

## 0. 風險與前提

- 這個 filter 掛在**所有符合條件的 USB hub** 上。driver 出錯可能讓 USB 鍵盤滑鼠失效。請使用可還原的環境,並先建立快照。
- **Hyper-V 不支援 USB 直通。** 請使用 VMware、VirtualBox 或實體測試機。確認虛擬機上的 USB 裝置真的出現在虛擬 hub 之下。
- 測試機需要啟用 test signing,且作業系統必須是 **Windows 10 1903(build 18362)以上**。
- 所有檔案都**沒有編譯過**。第一次建置預期會有需要修正的地方,見 `M1-Design.md` 第 7 節。

## 0.1 涵蓋範圍

- **直接驗證(第一階段):** `USB\ROOT_HUB30`(xHCI)直接列出的裝置。請在 xHCI 環境測試:實體機的 USB 3.x 埠,或把虛擬機的 USB 控制器設為 USB 3.x。
- **Hub compatible ID 注入(第二階段,尚未實測):** 讓外接 hub 與 EHCI 底下的 Generic USB Hub 也載入本 filter,見 `M1-Design.md` 第 11 節與下方 5.2。

## 1. 建置

1. 確認 BFF 原始碼位於 `bus-filter-framework\bff`；`UsbBffClient.vcxproj` 直接引用此路徑下的 `bff.c`、`bff.h`、`private.h`。若放在其他位置，請更新專案檔中的相對路徑。
2. 在 repo 根目錄執行 `nuget restore UsbBffSample.sln`(套件會放在 `packages\`)。
3. 以 Visual Studio 2022 建置 `Debug|x64`。
4. 另外編譯主控台:`cl /nologo /W4 /DUNICODE /D_UNICODE app\UsbDeviceControlConsole\main.c`

建置成功後,package 位於 `install` 專案的輸出資料夾,包含 `UsbBffClient.inf`、`UsbBffClient.sys`、`.cat`。

## 2. 偵錯輸出

driver 目前使用 `KdPrint`。要在 DbgView 看到,需要開啟 DEFAULT 元件的訊息:

- 以核心偵錯器:`ed nt!Kd_DEFAULT_Mask 0xf`
- 或設定登錄(需重新開機):
  `HKLM\SYSTEM\CurrentControlSet\Control\Session Manager\Debug Print Filter`,新增 DWORD `DEFAULT` = `0xf`

DbgView 要勾選 Capture Kernel。只有 Debug 版會有輸出。

## 3. 安裝

在測試機(系統管理員):

```powershell
bcdedit /set testsigning on
# reboot, then:
pnputil /add-driver UsbBffClient.inf /install
```

`/install` 會把 package 安裝到符合的 hub 裝置。已運作中的 hub 可能需要重新啟動才會載入 filter:

```powershell
pnputil /enum-devices /class USB
pnputil /restart-device "<hub instance id>"
```

重新啟動 root hub 會讓它底下所有裝置暫時消失,若鍵盤滑鼠接在同一個 hub 下,請改用重新開機。

## 4. 確認 filter 已載入

宣告式 filter **不會寫入 `UpperFilters` 登錄值**,所以裝置管理員的「Upper Filters」內容可能是空的,這不代表沒載入。改用下列方式確認:

- DbgView 出現 `UsbBffDeviceAdd`(或 `DriverEntry` 相關)訊息。
- `sc query UsbBffClient` 顯示 `RUNNING`。
- 核心偵錯器:`!devstack <hub 的 PDO>`,堆疊中應有 `\Driver\UsbBffClient`。
- 主控台可以連線並列出裝置(見第 5 節)。

若都沒有:Extension INF 沒有比對到,或作業系統低於 1903。用 `winver` 確認版本,並用 `pnputil /enum-devices /class USB /ids` 查 root hub 實際的 hardware ID,再修改 `UsbBffClient.inx` 的 `[Standard.NT$ARCH$.10.0...18362]`。

## 5. 驗證

以系統管理員執行:

```text
UsbDeviceControlConsole.exe -v -w
```

插入隨身碟,預期看到:

| 欄位 | 預期 |
|---|---|
| Category | `MassStorage` |
| State | `Started` |
| Done | `yes` |
| Flags | 含 `H` 與 `P` |
| VID:PID | 與 `pnputil` 顯示的相同 |
| Serial | 有序號的裝置顯示序號,否則 `(none)` |

## 5.1 驗證 composite 裝置(Path B)

**請在第 5 節通過之後再做,並備妥還原方式**(虛擬機快照)。Path B 對 usbccgp 的行為是未文件化的:M1 階段 callback 一律回傳 `STATUS_SUCCESS` 且不提供 function descriptor;M2 起,若已強制 Block 且 `CompositeBlockAction = FailCallback`,會回傳 `STATUS_NOT_SUPPORTED`(見 `M1-Design.md` §10、`M2-Design.md` §6.3)。已知回傳 `STATUS_NOT_SUPPORTED` 會讓整個裝置被移除(code 10);回傳 `STATUS_SUCCESS` 則可正常啟動。

安全閥(INF 安裝時已建立,預設 1;設為 0 即不提供該介面,usbccgp 行為與沒有本 driver 時相同;修改後需重新載入 driver 或重新開機):

```powershell
reg add HKLM\SYSTEM\CurrentControlSet\Services\UsbBffClient\Parameters /v EnableCompositeCallback /t REG_DWORD /d 0 /f
```

插入 composite 裝置(例如含 HID 與 Mass Storage),預期:

| 項目 | 預期 |
|---|---|
| 裝置管理員 | 裝置正常啟動,**不應**出現黃色驚嘆號(code 10 代表回傳值有問題) |
| Category | `Composite` |
| Flags | 含 `D`(收到 descriptor),不含 `U` |
| `-v` 輸出 | 列出各 interface 的 class 與類別 |
| DbgView | `UsbBffStartDeviceCallback: ... N interfaces, category mask ...` |

**比對分組是否被改變(重要):** 在同一個裝置上,分別以 `EnableCompositeCallback` = 1 與 0 各測一次,比較裝置管理員中的樹狀結構與各 function 的子裝置(`MI_00`、`MI_01`…)、hardware/compatible ID、載入的 driver。兩者必須完全相同。若不同,代表「成功但不提供 function」會改變 usbccgp 的分組,Path B 不可用,請停用並回報。

請涵蓋:有 IAD 的 composite、沒有 IAD 的 composite、含 Mass Storage 的 composite、單一 function 但多 interface 的裝置。

若旗標出現 `U`:usbccgp 沒有向我們查詢該介面(可能被其他 filter 搶先回答,即 S5,或 `EnableCompositeCallback` 為 0)。

## 5.2 驗證 hub compatible ID 注入(第二階段)

**請在第 5 節通過之後再做。** 這個機制改變 hub 的 compatible ID 清單,影響的是 hub 的比對,風險高於 Path A。

登錄安全閥(INF 安裝時已建立,預設 1;設為 0 即不修改 compatible ID。需要手動建立或還原時):

```powershell
reg add HKLM\SYSTEM\CurrentControlSet\Services\UsbBffClient\Parameters /v EnableHubIdInjection /t REG_DWORD /d 1 /f
```

驗證步驟,依序進行:

1. 確認注入發生:DbgView 出現 `compatible id BFF\GENERIC_USB_HUB added`。
2. 確認該 hub 載入了 filter:`!devstack <hub 的 PDO>` 應含 `\Driver\UsbBffClient`,且主控台能列出該 hub 底下的裝置。
3. **插入一個全新的外接 hub**(此前從未在這台機器上出現過)。已安裝過的 hub 不一定會重新比對,所以先用新的 hub 驗證機制本身。
4. 在 EHCI 環境(或 VM 的 USB 2.0 控制器)確認 Generic USB Hub 底下的裝置出現。
5. 有自己 driver 的 hub(廠商 driver):確認是否同樣載入 filter。
6. 已安裝過的 hub:嘗試重新啟動該 hub 或重新開機,記錄哪一種方式可靠。**重新啟動 hub 會讓底下的裝置(包括 USB 鍵盤)暫時消失。**

## 6. 失敗時怎麼判斷

| 現象 | 可能原因 |
|---|---|
| 主控台 error 2 | driver 沒載入,或 control device 建立失敗(看 DbgView) |
| 主控台 error 5 | 沒有以系統管理員執行 |
| 沒有任何裝置 | Extension INF 沒比對到 hub,或 `BffInitialize` 失敗 |
| `VID:PID` 為 `0000:0000` | Path A 的 IOCTL 失敗,或 `HUB_DEVICE_CONFIG_INFO` 欄位不符(S3) |
| 旗標沒有 `P` | instance id 等連線資訊查詢失敗(以 `QUERY_ID` 等 PnP 查詢向下送出;hub 可能不回答尚未回報的 PDO,見 `M1-Design.md` 第 4 節) |
| hub 的裝置管理員 ID 清單出現 `BFF\\GENERIC_USB_HUB`,但 filter 沒載入 | Extension INF 沒有比對到,或已安裝的 hub 沒有重新比對(見 5.2 第 6 點) |
| 插入隨身碟時系統卡住 | S1 的假設不成立(同步送 IOCTL 卡住) |
| 開啟 control device 時當機 | `BffDispatchAny` 讀取 control device 的 device extension(見 Control.c 的風險說明) |

## 7. 還原

```powershell
pnputil /enum-drivers
pnputil /delete-driver oemNN.inf /uninstall /force
```

`oemNN.inf` 是 `UsbBffClient.inf` 安裝後獲得的名稱。無法開機或鍵盤無法使用時,還原虛擬機快照。

## 8. 請回報的資訊

- 建置時的編譯錯誤(特別是標頭引入順序、`HUB_DEVICE_CONFIG_INFO`、`USB_ID_STRING` 相關)。
- hub 的實際 hardware ID 與 compatible ID。
- DbgView 的 `UsbBffDeviceAdd` 輸出。
- 主控台的輸出,以及任何上表的失敗現象。
