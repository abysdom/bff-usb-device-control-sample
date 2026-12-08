# M2 (Enforcement) 設計文件

本文件依 `SPECIFICATION.new.md` 第 13~19、32 節(M2:Policy cache、Allow/Block/Audit、PnP enforcement、Post-start revoke)展開。程式碼註解一律使用英文。

## 0. 版本說明與前提

D1(啟動前封鎖的機制)經過三個階段:

| 階段 | 機制 | 結果 |
|---|---|---|
| 1 | `IRP_MN_START_DEVICE` 回傳失敗 | 設計階段即放棄 |
| 2 | `BFF_DEVICE_ADD` 回傳失敗(遮蔽 PDO) | **S7 驗證後放棄**:PnP 看不到該 PDO,hub 在裝置拔除後不會刪除它(`DOE_DELETE_PENDING` 沒有設定,ACPI 的 filter 也沒被拆掉),且 BFF 每次失敗都寫一筆內部錯誤事件 |
| 3 | **`IRP_MN_QUERY_CAPABILITIES` 回應 `HardwareDisabled = 1` 加 `NoDisplayInUI = 1`** | **S8 驗證後採用**(R3) |

- 以 M1 現況為基礎:inventory、Path A、以 PnP 查詢取得的連線資訊、Path B(callback 一律回傳 `STATUS_SUCCESS`)、hub compatible ID 注入、唯讀 control device。
- **B-6 已驗證(S20):** BFF 現在只在「最近一次 BusRelations 沒有回報該 child」時才在 `REMOVE_DEVICE` 拆掉 child filter。因此被封鎖(代碼 29)的裝置**仍然有 child filter、仍然在 inventory 中**,本文件先前為「filter 消失」所設計的「封鎖紀錄」與「撤銷後重新附加」已全部移除。
- M2 **不包含**:Windows Service、完整事件佇列、Last-Known-Good 持久化、policy 同步(皆為 M3)。為了能測試,M3 的 `SET_POLICY` / `REMOVE_POLICY` 提前到 M2,以最小形式實作。

### 實作進度

| 階段 | 內容 | 狀態 |
|---|---|---|
| 1 | 協定 v2(`shared/UsbBffProtocol.h`);`Policy.c`(核心端 policy 儲存、輸入驗證、原子替換與評估);`Driver.c` 初始化、vcxproj、INF 預設值 | **完成**(評估目前由 `Policy.c` 在 WDF lock 下執行) |
| 2 | context 欄位(`Decision`/`Enforcement`/…);`BFF_DEVICE_ADD` 評估;`QUERY_CAPABILITIES` 啟動前封鎖;`START_DEVICE` 後備(D7);composite 的 callback 與 identity 快取 | **完成** |
| 3 | `Control.c`:`SET_POLICY`、`REMOVE_POLICY`、`GET_POLICY`、`GET_CAPABILITIES`、`ENUM_DEVICES` V2;主控台 policy 子命令 | **完成** |
| 4 | `SET_POLICY` 之後重新評估;以 `IOCTL_INTERNAL_USB_CYCLE_PORT` 撤銷執行中的裝置(`RestartRequired`) | **完成** |
| 5 | S16(composite)、S18(重新開機)驗證;移除 S7、S8、S19 的暫時程式碼 | S7/S8/S19 暫時程式碼經檢視無殘留;S16、S18 待實測 |

## 1. 決策

| 編號 | 決策 | 狀態 |
|---|---|---|
| D1 | 啟動前封鎖:**在 `IRP_MN_QUERY_CAPABILITIES` 回應 `HardwareDisabled = 1` 與 `NoDisplayInUI = 1`**,`BFF_DEVICE_ADD` 一律回傳成功 | 已決定(S8) |
| D2 | 啟動後撤銷:**預設用 `IOCTL_INTERNAL_USB_CYCLE_PORT`(`RevokeMode = CyclePort`,D8、S19 已驗證)**;`QUERY_PNP_DEVICE_STATE` 的 `PNP_DEVICE_DISABLED`(`Disable`)與 `PNP_DEVICE_FAILED`(`Failed`)為可選模式(S9、S12 已驗證) | 已決定(依 S19) |
| D3 | M2 提前實作最小的 `SET_POLICY` / `REMOVE_POLICY` | 已決定 |
| D4 | 內建安全底線(第 3 節):hub、純 HID 裝置、**identity 不完整的 composite** 預設不可被封鎖 | 已決定 |
| D5 | 對 BFF 的變更:**採用 B-6**(規則:只有最近一次 BusRelations 沒有回報該 child 時,`REMOVE_DEVICE` 才准許拆掉 child filter)。patch 見 `bff-patches/`,說明見 `BFF-RemoveRule.md` | **已決定(S20 驗證成立)** |
| D6 | composite 裝置的封鎖動作預設為 `FailCallback`(第 6.3 節) | 已決定 |
| D7 | 後備:Block 已強制、但 `START_DEVICE` 仍然到達 child filter 時,讓它失敗(第 6.2 節) | **已決定:加入** |
| D8 | **撤銷(執行中的裝置)改用 `IOCTL_INTERNAL_USB_CYCLE_PORT`**(模擬拔插)。**解除封鎖不能用它**:S19 的 R2 顯示,代碼 29 的裝置上 hub 以 `STATUS_NO_SUCH_DEVICE` 拒絕這個 IOCTL,所以**解除封鎖維持 `RestartRequired`(重新插入)** | **已決定(S19 驗證:撤銷成立,解除封鎖不成立)** |

> **D7 已採用。** 後備只在「決定為已強制的 Block、但 PnP 仍然送來 `START_DEVICE`」時才觸發,正常路徑上不會執行。S8 只證明了「第一次查詢」有效,沒有證明所有路徑都會重新查詢 capabilities;沒有這個後備,任何一條沒被驗證的路徑出錯,裝置就會在 Block 之下被啟動。

## 2. S8 的結果與它能證明的範圍

| 觀察 | R1(只有 `HardwareDisabled`) | R3(加上 `NoDisplayInUI`) |
|---|---|---|
| Device Manager | 看得到,驚嘆號,**代碼 29**(裝置的韌體並未提供它所需的資源) | **預設檢視看不到**;勾選「顯示隱藏的裝置」後看得到,同樣是代碼 29 |
| 是否啟動 | 否 | 否 |
| stack 內有 USBSTOR | 否 | 否 |
| 磁碟/磁碟機代號 | 不出現 | 不出現 |
| 拔除後 PDO | 正常刪除(`DOE_DELETE_PENDING`) | 同左 |
| 反覆插拔累積 | 無 | 無 |
| 事件記錄 | 無新增 | 無新增 |

**證明了:** 在裝置**第一次出現**(stack 建立時)回應這兩個旗標,PnP 不會啟動它,function driver 不會載入,PnP 完整管理生命週期。

**沒有證明:**
1. 裝置**已經在運作**時,如何封鎖(capabilities 只在 stack 建立時查詢)。
2. 已被封鎖的裝置,**不拔插**時如何解除。
3. 重新啟動、重新開機之後的行為。

這三項決定了第 6.4~6.6 節的設計,也是第 13 節 spike 的主題。

## 3. 設計原則與安全底線

1. **預設 fail-open。** 沒有 policy 時決定為 Allow(原因 `NoPolicy`)。不提供「沒有 policy 就全擋」的預設。
2. **受保護(protected)的裝置不可被封鎖,除非規則明確覆寫(`USB_BFF_RULE_OVERRIDE_PROTECTED`):**
   - `NodeKind == Hub`。
   - 所有 interface 的類別都只有 `Hid` 的裝置(鍵盤、滑鼠)。
   - **composite 裝置且 interface 資料尚未取得**:`QUERY_CAPABILITIES` 發生在 usbccgp 載入之前,拿不到 descriptor,無法判斷它是否含鍵盤,因此視為受保護。要在這個階段封鎖 composite,規則必須明確帶 `OVERRIDE_PROTECTED`。
   - `DefaultDecision` 與 `IdentityUnavailableDecision` 的 Block **永遠不能**覆寫保護。
3. **封鎖後的裝置在預設檢視中不可見**(`NoDisplayInUI`)。誤封鎖鍵盤時,使用者看不到任何線索。所以第 2 條、全域安全閥、audit-only 模式是必要的。診斷的唯一來源是 `ENUM_DEVICES`,以及「顯示隱藏的裝置」。
4. **全域安全閥** `Parameters\EnableEnforcement`(DWORD,預設 1):設為 0 時,不論 policy 內容,一律不封鎖、不撤銷,僅記錄。**注意:** 它只對**之後的查詢**生效;已經是代碼 29 的裝置需要重新啟動或重新插入才會恢復(S15)。
5. **Audit-only 模式永不執行任何封鎖或撤銷**,只記錄「若為 Enforce 會怎麼做」。
6. **Policy 更新必須原子**(第 7 節)。
7. **BFF 不認識 policy。** 所有 policy 程式碼都在 USB client 內(Spec §2.1、§4.2)。
8. **PnP 擁有裝置的生命週期。** client 不自行刪除、遮蔽或移除 PDO,只透過 PnP 定義的回應(capabilities、裝置狀態)表達意圖。這是 S7 的教訓。

## 4. Policy 模型

### 4.1 結構與核心儲存

核心不定義另一套 `USBBFF_RULE` / `USBBFF_POLICY`。驗證通過後，核心保存的是
`USB_BFF_POLICY_RULE_V2` / `USB_BFF_POLICY_HEADER_V2` wire 結構的複本；
對外 IOCTL、驗證、儲存與評估共用同一份結構，定義位於
[`shared/UsbBffProtocol.h`](../shared/UsbBffProtocol.h)。以下列舉仍由核心使用的內部決策／原因型別：

```c
typedef enum _USBBFF_DECISION {
    UsbBffDecisionNone = 0,         // not evaluated yet
    UsbBffDecisionAllow,
    UsbBffDecisionAudit,            // Allow, but the decision is reported (audit trail)
    UsbBffDecisionBlock
} USBBFF_DECISION;

typedef enum _USBBFF_MODE {
    UsbBffModeAuditOnly = 0,        // decisions are recorded, never enforced
    UsbBffModeEnforce
} USBBFF_MODE;

typedef enum _USBBFF_REASON {       // why this decision was made
    UsbBffReasonNone = 0,
    UsbBffReasonRule,               // a rule matched (see RuleIndex / ReasonCode)
    UsbBffReasonDefault,            // no rule matched, DefaultDecision applied
    UsbBffReasonNoPolicy,           // no policy is installed
    UsbBffReasonProtected,          // Block was downgraded: hub, HID-only or identity-incomplete composite
    UsbBffReasonIdentityUnavailable,// interface data missing, IdentityUnavailableDecision applied
    UsbBffReasonAuditOnly,          // Block recorded but not enforced (mode)
    UsbBffReasonEnforcementOff      // EnableEnforcement = 0
} USBBFF_REASON;
```

`USB_BFF_POLICY_HEADER_V2::Rules` 直接保存
`USB_BFF_POLICY_RULE_V2` 陣列。`MatchFlags` 位元、決策／模式／原因常數及其限制
以 `USB_BFF_*` wire 常數與結構定義為準；沒有任何位元的規則視為無效(拒絕)。

### 4.2 評估順序

```text
Evaluate(current policy, device context) -> { Decision, Reason, RuleIndex, enforced? }
  1. policy == NULL                          -> Allow / NoPolicy
  2. walk rules in priority order; first rule whose every active criterion matches wins
       - a rule that needs InterfaceCategoryMask while the composite device has no interface data:
         skipped, and the result carries "interface data missing"
  3. no rule matched                         -> DefaultDecision / Default
  4. interface data was missing and no rule matched
                                             -> IdentityUnavailableDecision / IdentityUnavailable
  5. protected device (section 3) and Decision == Block and the matching rule lacks OVERRIDE_PROTECTED
                                             -> Allow / Protected
  6. Mode == AuditOnly or EnableEnforcement == 0
                                             -> keep the recorded Decision, mark "not enforced"
                                                (Reason becomes AuditOnly / EnforcementOff)
```

評估實作位於 `Policy.c`。目前由 `UsbBffPolicyEvaluate` 在持有 policy WDF lock 時讀取目前 policy 並完成評估。

### 4.3 限制

- 規則數上限 256;整個 SET_POLICY buffer 上限 64 KB。
- `Serial` 最長 63 字元,必須以 NUL 結尾;M2 不接受萬用字元。
- 未知的 `MatchFlags`/`RuleFlags` 位元、未知的 `Decision`/`Mode` 值一律拒絕。

### 4.4 版本規則

`PolicyVersion` 低於目前安裝的版本時拒絕(`STATUS_REVISION_MISMATCH`),除非輸入旗標 `USB_BFF_SET_POLICY_FORCE`。

## 5. 狀態模型

保留 M1 的 `USBBFF_STATE`(`Discovered`、`IdentityPending`、`IdentityReady`、`Started`、`Removed`)不變,另加兩個正交欄位與一個旗標:

| 欄位 | 值 | 說明 |
|---|---|---|
| `Decision` | `None`、`Allow`、`Block`、`Audit` | 最近一次評估的結果 |
| `Enforcement` | `NotEvaluated`、`NotEnforced`、`HwDisabled`、`RevokeRequested`、`Revoked`、`CallbackFailed`、`CyclePending`、`CycleFailed` | 對這個裝置實際做了什麼。`CyclePending` = 已向 hub 送出模擬拔插來撤銷(D8);`CycleFailed` = 該 IRP 以失敗狀態完成 |
| `RestartRequired` | 布林 | 決定現在是 Allow,但 PnP 對這個裝置仍然是封鎖狀態,需要重新啟動或重新插入才會恢復(6.6) |

與 Spec §16 的對應:

| Spec 狀態 | M2 表示 |
|---|---|
| PolicyPending | composite 等待 interface 資料時:`State = IdentityPending` |
| Allowed / Audit | `Decision = Allow / Audit`、`Enforcement = NotEnforced` |
| Blocked(啟動前) | `Decision = Block`、`Enforcement = HwDisabled`。裝置在 Device Manager 顯示代碼 29(預設檢視隱藏),`State` 停在 `IdentityReady`,**沒有 `Started`** |
| PolicyRevoked | `Decision = Block`、`Enforcement = RevokeRequested → Revoked` |

**被封鎖的裝置仍然在 inventory 中**(`BFF_DEVICE_ADD` 回傳成功,child filter 存在)。依 S20 驗證的 B-6:`QUERY_CAPABILITIES` 之後 PnP 雖然拆除 stack 並送出 `REMOVE_DEVICE`,但 PDO 仍然被 hub 回報,所以 BFF 保留 child filter,`UsbBffDeviceRemove` 不會被呼叫,`ENUM_DEVICES` 能完整回報。不需要另外的封鎖紀錄。

另記錄 `PolicyId`、`PolicyVersion`、`RuleIndex`、`ReasonCode` 與決定時間(值複本,不指向 policy 記憶體)。

## 6. 執行時序

### 6.1 `BFF_DEVICE_ADD`:評估,一律回傳成功

在 Path A 與連線資訊完成之後、`UsbBffInventoryInsert` 之前呼叫 `Evaluate`,把結果寫入 context(暫定值)。**`UsbBffDeviceAdd` 一律回傳 `STATUS_SUCCESS`**(除了 context 配置失敗,與 M1 相同)。封鎖由 6.2 負責。

### 6.2 `IRP_MN_QUERY_CAPABILITIES`:啟動前封鎖

`UsbBffPnpQueryCapabilities`(取代 S8 的暫時版本,不再讀取登錄值):

```text
forward synchronously (IoForwardIrpSynchronously), so the lower drivers fill the structure first
if NT_SUCCESS(status) and caps->Size >= sizeof(DEVICE_CAPABILITIES):
    decision = Evaluate(current policy, this device)       // fresh: the policy may have changed since ADD
    record Decision / Reason / RuleIndex / DecisionTime in the context
    if decision is Block and enforced:
        caps->HardwareDisabled = 1
        if policy->HideBlockedDevices:  caps->NoDisplayInUI = 1
        ctx->Enforcement = HwDisabled
    else:
        ctx->Enforcement = NotEnforced
complete the IRP
```

- **重新評估而不是沿用 ADD 的結果。** `ADD` 與 `QUERY_CAPABILITIES` 之間 policy 可能已經更新。
- **觀察(S15、S20):** 設定旗標之後,PnP 會立刻移除 stack 並送出 `REMOVE_DEVICE`。B-6 讓 child filter 與 inventory 項目**在這之後仍然保留**,所以決定與 `Enforcement = HwDisabled` 寫在 context 中即可,不需要額外的紀錄。
- 我們自己對下層送出的 `QUERY_CAPABILITIES`(`UsbBffpQueryAddress`)是直接送給 `BffDeviceWdmGetAttachedDevice`,不會經過這個 handler,所以不會被修改。
- 只有位於我們**上方**的 filter 才能再改寫結果,位於下方的在我們之前就處理完。這是已知的順序依賴。
- **後備(D7):** `UsbBffPnpStart` 在向下轉送之前檢查:`Decision == Block` 且已強制 → `STATUS_ACCESS_DENIED`,不轉送。正常情況下它不會被執行,因為 6.2 已讓 PnP 不啟動裝置。

### 6.3 composite 裝置

`QUERY_CAPABILITIES` 發生在 usbccgp 載入之前,所以**拿不到 descriptor**:

1. **identity 快取。** 新增 `USBBFF_IDENTITY_CACHE`,以「instance id + VID/PID/REV」為鍵,保存 callback 取得的 interface classification(最多 64 筆,LRU)。callback 取得 descriptor 時寫入;`BFF_DEVICE_ADD` 發現是 composite 時先查快取。第二次以後的插入就有完整的 interface 資料,可以在 6.2 正確封鎖。
2. **第一次插入(快取未命中):** interface 資料未知,依第 3 節視為受保護。除非規則帶 `OVERRIDE_PROTECTED` 並且只用 VID/PID/serial/container 比對,否則放行,進入 callback 階段。
3. **callback 階段:** 取得 descriptor 後寫入快取並重新評估。若結果為已強制的 Block,依 `CompositeBlockAction`:
   - **`FailCallback`(預設,D6):** callback 回傳失敗。M1 的實測是回傳 `STATUS_NOT_SUPPORTED` 會讓 PnP 移除整個 composite 裝置(code 10),發生在 usbccgp 建立 function PDO 之前。`Enforcement = CallbackFailed`。**這個裝置在 Device Manager 會顯示代碼 10 且可見**,因為它已經走過 capabilities 查詢,6.2 無法再介入。裝置再次插入時,快取命中,走 6.2(代碼 29,隱藏)。這是未文件化的行為(S16)。
   - **`Revoke`:** 走 6.4。缺點:`IoInvalidateDeviceState` 是非同步的,function PDO 可能在撤銷生效前就已啟動。
4. M1 的規則「callback 一律回傳 `STATUS_SUCCESS`」現在改為:**只在 `FailCallback` 且決定為已強制的 Block 時才回傳失敗**。

### 6.4 啟動後撤銷(revoke)

**預設流程(`RevokeMode = CyclePort`,D8,S19 已驗證):**

```text
Reevaluate under the inventory lock, per device that is running (State == Started):
    new decision == Block, enforced, and Enforcement is not already CyclePending/HwDisabled
        -> allocate an IRP and BffDeviceWdmAcquireRemoveLock(BffDevice, irp)   // the IRP is the lock tag
        -> Enforcement = CyclePending; remember {BffDevice, irp, target} in a local array
after the lock is released, for each remembered item:
        IRP_MJ_INTERNAL_DEVICE_CONTROL / IOCTL_INTERNAL_USB_CYCLE_PORT (no buffers), PASSIVE_LEVEL
        completion routine: record the status, BffDeviceWdmReleaseRemoveLock, IoFreeIrp
        IoCallDriver(target, irp)
```

- hub 讓裝置以**新的 PDO** 重新列舉(實測約一秒鐘),新的 devnode 在 `QUERY_CAPABILITIES`(6.2)依當時的 policy 被封鎖,最終狀態就是 S8 已驗證的狀態。
- 完成狀態不是成功時,`Enforcement = CycleFailed`,如實回報;可以退回下面的 `Disable` 流程(尚未驗證)。
- **這是強制的,相當於直接拔除。** S19 的 R5:複製大檔案時撤銷,檔案總管報告 `0x800701B1`,重試後完成,`chkdsk` 沒有錯誤——但只是一次測試。使用中的磁碟可能遺失資料,必須由產品決定是否接受,並寫進文件。
- RemoveLock 保護足夠(R3 重複執行沒有卡住、沒有累積)。
- 這個流程只適用於**執行中**的裝置。代碼 29 的裝置上 hub 會以 `STATUS_NO_SUCH_DEVICE` 拒絕(6.6)。

**可選流程(`RevokeMode = Disable` 或 `Failed`,S9、S12 已驗證):** 以下的 `QUERY_PNP_DEVICE_STATE` 做法。


觸發:(a) `SET_POLICY`/`REMOVE_POLICY` 之後,對 inventory 中**已啟動**(`State == Started`)的裝置重新評估;(b) 6.3 的 `Revoke`。

```text
Reevaluate under the inventory lock, per device:
    new decision == Block, enforced, and Enforcement is not already RevokeRequested/Revoked/HwDisabled
        -> Enforcement = RevokeRequested
        -> ObReferenceObject(PDO) and remember it in a local array   (entry is live => PDO is live)
after the lock is released, for each remembered PDO:
        IoInvalidateDeviceState(pdo);   ObDereferenceObject(pdo);
```

`UsbBffPnpQueryPnpDeviceState`(新 handler):

```text
forward synchronously
flags = NT_SUCCESS(Irp->IoStatus.Status) ? (PNP_DEVICE_STATE)Irp->IoStatus.Information : 0   // NOT_SUPPORTED means "no flags"
if (enforced Block for this device):
        flags |= (RevokeMode == Failed) ? PNP_DEVICE_FAILED : PNP_DEVICE_DISABLED;
        if (HideBlockedDevices) flags |= PNP_DEVICE_DONT_DISPLAY_IN_UI;
Irp->IoStatus.Information = flags;  Irp->IoStatus.Status = STATUS_SUCCESS;
complete
```

- 這個 handler 的條件是「已強制的 Block」,**而不只是 `RevokeRequested`**,讓每一次查詢都得到一致的結果。
- **撤銷可能被否決。** `PNP_DEVICE_DISABLED` 需要 `QUERY_REMOVE_DEVICE` 成功;檔案系統有開啟中的 handle 時會被否決。`Enforcement` 因此維持 `RevokeRequested`,直到真的收到 `REMOVE_DEVICE`(或 `SURPRISE_REMOVAL`)才轉為 `Revoked`,如實呈現「已要求但尚未生效」。`REMOVE_DEVICE` 由 BFF 內部處理,client 不可見;`Disable` 模式以 `QUERY_REMOVE_DEVICE` 成功作為轉為 `Revoked` 的時機,`CANCEL_REMOVE_DEVICE` 則還原為 `RevokeRequested`。
- **`CyclePort` 已經是預設(見本節開頭)。** 上面以 `IoInvalidateDeviceState` 觸發的流程只在 `RevokeMode = Disable/Failed` 時使用。
- **S9、S12 已驗證:** `QUERY_PNP_DEVICE_STATE` 會到達 handler,`Information` 作為 `PNP_DEVICE_STATE` flags 處理,`STATUS_NOT_SUPPORTED` 以沒有既有 flags 的方式處理;已啟動裝置的 `Disable` / `Failed` 撤銷路徑也已實測。Device Manager 呈現代碼 29。
- 撤銷是**非同步**的:`SET_POLICY` 的完成狀態只代表 policy 已安裝。

### 6.5 (已由 B-6 取代)撤銷之後:重新附加 child filter

本節先前的設計(在 `UsbBffDeviceRemove` 中對 parent 呼叫 `IoInvalidateDeviceRelations`,讓 BFF 重新附加 filter)是為了補救「BFF 在每個 `REMOVE_DEVICE` 都銷毀 filter」的缺陷。B-6 直接修正了這個缺陷(S20 驗證成立):只要 PDO 仍被回報,filter 就保留,裝置停用再啟用之後也不會失去 filter。因此**不再需要**這個機制,也不需要 `SurpriseRemoved` 旗標。

### 6.6 解除封鎖(Block → Allow)

**結論:解除封鎖需要重新插入裝置。** 設計維持 `RestartRequired`。

依據(S15、S19):

- 使用者模式的 `pnputil /restart-device`、`/enable-device` **無法**讓代碼 29 的裝置恢復:PnP 不會重新查詢 capabilities。
- 從 child filter 向下送出 `IOCTL_INTERNAL_USB_CYCLE_PORT` **也無法**(S19 R2):child filter 在代碼 29 時仍然存在(B-6),但 hub 對這個已被 PnP 移除的 PDO 以 `STATUS_NO_SUCH_DEVICE` 拒絕該 IOCTL,沒有發生重新列舉。(原因是推論:PnP 已對該 PDO 送過 `REMOVE_DEVICE`。)
- 要恢復,必須讓 hub 為裝置建立**新的 PDO**,目前只知道實際拔插可以。

行為:

- 對 `Enforcement = HwDisabled / Revoked / CallbackFailed / CycleFailed`、但新決定為 Allow/Audit 的裝置,設定 `RestartRequired = TRUE`,並如實回報,**不**宣稱已解除。文件與主控台說明:「解除封鎖需要重新插入裝置」。
- 對 `RevokeRequested`(`Disable/Failed` 模式)但尚未生效的裝置,把 `Enforcement` 設回 `NotEnforced`,再呼叫一次 `IoInvalidateDeviceState`,handler 不再回傳旗標。
- 對 `CyclePending` 的裝置(IRP 已送出、重新列舉進行中),不需要處理:新的 PDO 會依當時的 policy 決定。

**不在 M2 範圍、完全未驗證的候選:** 使用者模式的 `IOCTL_USB_HUB_CYCLE_PORT`,對上層 hub 送出、以埠號為參數(我們在 `Connection.PortNumber` 已經記錄),不依賴該裝置 PDO 的狀態。M3 的 Service 可以評估。

### 6.7 沒有 policy 的時間窗(重要限制)

M2 的 policy 只存在記憶體。**重新開機之後,在 policy 被重新送入之前,所有裝置依 `NoPolicyDecision`(預設 Allow)放行**,期間插入或已存在的裝置會被啟動,之後才進入 6.4 的撤銷流程。這個窗口由 M3 的 Last-Known-Good 持久化消除,不是 M2 的範圍,但必須在文件中明確標示。

## 7. 鎖與生命週期

- **鎖的順序固定為:** BFF parent lock → inventory lock → policy lock。任何地方不得反向取得。
- **inventory lock** 保護:live list、identity 快取,以及每個 context 的可變欄位(沿用 M1,新增的 `Decision`、`Enforcement`、`RestartRequired` 等欄位也在其保護之下)。`UsbBffDeviceRemove` 在 BFF parent lock 之下被呼叫,只能再取 inventory lock。
- **policy lock**(`WDFWAITLOCK`)只保護「目前 policy 的指標與內容」與 `PolicyGeneration`。`UsbBffPolicyEvaluate` 在持有 policy lock 時執行評估。持有 policy lock 時不呼叫任何其他函式。
- `QUERY_CAPABILITIES` handler 取 inventory lock 讀取 identity,在其中嵌套取 policy lock 評估(順序合規),寫回結果後放鎖。
- **替換 policy:** 在 lock 之外配置並驗證新 policy → 取 policy lock → 交換指標、`PolicyGeneration++` → 放鎖 → 釋放舊 policy。
- **不在持有任何 lock 時呼叫** `IoInvalidateDeviceState` 或 `IoInvalidateDeviceRelations`。先收集目標(含 reference),放鎖後再呼叫。`UsbBffDeviceRemove` 內的 `IoInvalidateDeviceRelations` 是在 BFF parent lock 之下,但它只是排入請求,不會同步進入我們的 handler。
- `START` 與 `QUERY_PNP_DEVICE_STATE` handler 只讀取 context 內的欄位,不取得 policy lock。`Decision`/`Enforcement` 用 `InterlockedExchange` 更新,handler 用一次讀取。

## 8. 檔案設計

| 檔案 | 狀態 | 內容 |
|---|---|---|
| `Policy.c` | 新增 | policy 儲存與交換、從 IOCTL buffer 驗證並建立 policy、在 policy lock 下執行 `UsbBffPolicyEvaluate`、登錄設定(`EnableEnforcement`、`NoPolicyDecision`) |
| `Enforcement.c` | 新增 | `UsbBffPnpQueryCapabilities`(取代 S8 暫時版本)、`UsbBffPnpQueryPnpDeviceState`、重新評估與撤銷協調(收集 PDO 並呼叫 `IoInvalidateDeviceState`)、對 `IOCTL_INTERNAL_USB_CYCLE_PORT` 的非同步送出(6.4、6.6) |
| `UsbBffClient.h` | 修改 | 新增內部列舉與 policy 評估結果型別、identity 快取型別、context 的 `Decision`/`Enforcement`/`RestartRequired`/`PolicyId`/`PolicyVersion`/`RuleIndex`/`ReasonCode`/`DecisionTime`、新原型；wire policy 結構不另行定義 |
| `Device.c` | 修改 | `UsbBffDeviceAdd` 加入評估與快取查詢(一律成功) |
| `Pnp.c` | 修改 | 移除 S8 暫時 handler 與 `S8:` 記錄;START 加入後備(D7);`SURPRISE_REMOVAL` 設定旗標;callback 取得 descriptor 後寫入快取、重新評估,依 `CompositeBlockAction` 決定回傳 |
| `Inventory.c` | 修改 | snapshot 帶出 policy 欄位;遍歷並重新評估;identity 快取 |
| `Control.c` | 修改 | 新增 `SET_POLICY`、`REMOVE_POLICY`、`GET_POLICY`、`GET_CAPABILITIES`;`ENUM_DEVICES` 支援 V2 |
| `Driver.c` | 修改 | 初始化 policy、讀取新登錄值、註冊 `QUERY_CAPABILITIES`、`QUERY_PNP_DEVICE_STATE`、`QUERY_REMOVE_DEVICE` 與 `CANCEL_REMOVE_DEVICE`;`EvtDriverUnload`釋放 policy |
| `shared/UsbBffProtocol.h` | 修改 | protocol 版本 2(第 9 節) |
| `app/UsbDeviceControlConsole/main.c` | 修改 | policy 子命令(第 10 節) |
| `install/UsbBffClient.inx`、`UsbBffClient.vcxproj` | 修改 | 新登錄預設值、新增兩個原始檔 |

**不再需要**:先前遮蔽方案的 `Mask.c`、遮蔽清單、parent 清單與 pass 計數、對 BusRelations 的包裝函式;B-6 之後的「封鎖紀錄」、`Presence` 欄位與「撤銷後重新附加」。**要移除**:S7、S8 的暫時程式碼與登錄值。

## 9. 通訊協定版本 2

M1 的規則:V1 結構只能附加,新增欄位須新版本。因此新增 V2,不修改 V1。

| IOCTL | 函式碼 | 存取 | 說明 |
|---|---|---|---|
| `GET_CAPABILITIES` | 0x801 | READ | 支援的協定版本、規則數與 buffer 上限、支援的 `MatchFlags`、是否啟用 enforcement |
| `ENUM_DEVICES` | 0x802 | READ | 輸入 `Version = 2` 時回傳 `USB_BFF_DEVICE_INFO_V2`:V1 的欄位,加上 `Decision`、`Enforcement`、`Reason`、`ReasonCode`、`PolicyId`、`PolicyVersion`、`RuleIndex`、`DecisionTime`、`RestartRequired` |
| `SET_POLICY` | 0x804 | **WRITE** | 整份取代。輸入:header + 規則陣列 |
| `REMOVE_POLICY` | 0x805 | **WRITE** | 清除 policy,回到「無 policy」行為 |
| `GET_POLICY` | 0x807 | READ | 目前 policy 的摘要(Id、版本、模式、規則數、EffectiveTime)。不回傳規則內容；0x803 保留給 `GET_DEVICE_INFO` |

`SET_POLICY` 輸入驗證:

- `Size`、`Version`、`RuleCount`、每個規則的 `Size`,以及「header + RuleCount × 規則大小」不得溢位(`RtlULongMult`/`RtlULongAdd`),且不超過實際 buffer 長度。
- 字串必須在界內以 NUL 結尾;未知旗標或列舉值拒絕;`PolicyVersion` 依 4.4。
- 全部通過才交換。失敗時舊 policy 完全不變。

`SET_POLICY` 的完成狀態只代表 policy 已安裝。重新評估與撤銷都是非同步的,呼叫端要用 `ENUM_DEVICES` 觀察結果。

## 10. 主控台

新增最小的 policy 子命令,policy 以簡單文字檔描述:

```text
policy.txt
    mode=enforce
    default=allow
    id={GUID}
    version=1
    revoke=disable
    composite=failcallback
    hide=yes
    rule priority=10 category=massstorage decision=block reason=1
    rule priority=20 vid=0781 pid=5567 decision=allow reason=2
```

```text
UsbDeviceControlConsole policy set policy.txt [force]
UsbDeviceControlConsole policy clear
UsbDeviceControlConsole policy show
UsbDeviceControlConsole -v -w                     (顯示 Decision / Enforcement / Reason / RestartRequired)
```

`policy set` / `policy clear` 需以 `GENERIC_READ | GENERIC_WRITE` 開啟 device;只讀取的子命令仍只要求讀取權限。

## 11. 登錄與 INF

`HKLM\SYSTEM\CurrentControlSet\Services\UsbBffClient\Parameters`(以 `NOCLOBBER` 寫入預設值):

| 值 | 預設 | 作用 |
|---|---|---|
| `EnableEnforcement` (DWORD) | 1 | 0 = 永不封鎖、永不撤銷,僅記錄(全域安全閥,僅對之後的查詢生效) |
| `NoPolicyDecision` (DWORD) | 1 | 沒有 policy 時的決定:1 = Allow(fail-open);2 = Audit |

不提供「無 policy 時 Block」的設定。

## 12. 風險與 BFF 缺口

### 12.1 風險

1. **可選的執行中撤銷路徑已驗證(S9、S12)。** `HardwareDisabled` 只在 stack 建立時有效;`Disable` / `Failed` 透過 `QUERY_PNP_DEVICE_STATE` 撤銷,Device Manager 呈現代碼 29。
2. **解除封鎖只能重新插入。** 使用者模式的 restart/enable 無效(S15),從 child filter 送 `IOCTL_INTERNAL_USB_CYCLE_PORT` 也無效(S19 R2:`STATUS_NO_SUCH_DEVICE`)。**撤銷是強制的**(相當於直接拔除,S19 R5),使用中的磁碟可能遺失資料。
3. **殭屍 PDO(S15 第四輪):** 代碼 29 之後,hub 可能仍然回報一個 delete-pending 的 PDO,BFF 會再次對它呼叫 `BFF_DEVICE_ADD`,此時 Path A 與 PnP 查詢都失敗、identity 全空。`BFF_DEVICE_ADD` 必須把這種情況視為受保護、不評估為 Block,並在 inventory 中標示 identity 不完整。
4. **重新啟動、重新開機後的行為未驗證**(S18);沒有 policy 的時間窗見 6.7。
5. **誤封鎖不易察覺。** 封鎖的裝置預設隱藏,系統管理員還會看到「裝置的韌體並未提供它所需的資源」這種誤導的說明。診斷靠 `ENUM_DEVICES` 與「顯示隱藏的裝置」。
6. **composite 第一次插入沒有 interface 資料。** 6.3 以快取與 `FailCallback` 補足,但第一次插入會顯示代碼 10 且可見;`FailCallback` 本身是未文件化行為。
7. **旗標的語意只在 Windows 10 build 19044 驗證過。** `HardwareDisabled` 與 `NoDisplayInUI` 是文件化的 capabilities,但「PnP 因此顯示代碼 29」與「預設檢視隱藏」的細節不是保證。
8. **順序依賴:** 位於我們上方的 filter 可以改寫 capabilities 結果。
9. **fail-closed 的語意仍留給 DLP 產品。**(Spec §15)

### 12.2 BFF 的變更

**沒有必要的變更。** 先前列出的 B-1~B-5 都針對 `BFF_DEVICE_ADD` 失敗(遮蔽)這個機制,該機制已放棄:

| 先前編號 | 現況 |
|---|---|
| B-1 ADD 失敗語意的文件 | 仍建議補,但不再與 M2 相關 |
| B-2 重新查詢 BusRelations 的輔助函式 | 6.5 由 client 自行完成,不需要 |
| B-3 BusRelations 完成後的 callback | 不需要 |
| B-4 ADD 失敗時不寫內部錯誤事件 | 不在 M2 的路徑上 |
| B-5 ADD 失敗時的 reference | 不在 M2 的路徑上 |

**可選的 BFF 改善(非 M2 前提):**

- **B-6(採用)** BFF 原本對每一個 `IRP_MN_REMOVE_DEVICE` 都銷毀 child filter,但 `REMOVE_DEVICE` 只是 PnP 拆除 stack,PDO 仍然存在。規則:**只有當最近一次 BusRelations 沒有回報某個 child 時,該 child 在接下來的 `REMOVE_DEVICE` 才准許拆掉 child filter**。patch、情境、配套修改(`BffCleanupContext` 對 `RemoveSeen` 的 child 不釋放 PDO reference)與風險,見 `BFF-RemoveRule.md`。
  **S20 已驗證成立。** 因此:被封鎖的裝置留在 inventory(不需要封鎖紀錄);6.5 的重新附加機制不再需要。(filter 在代碼 29 時仍然存在,但 S19 顯示對它送 `IOCTL_INTERNAL_USB_CYCLE_PORT` 會被 hub 拒絕,所以解除封鎖仍然需要重新插入。)
- **B-7** 文件:說明 `BFF_DEVICE_ADD` 失敗會使 PDO 無法被 hub 刪除(S7 的發現),並說明 B-5 的深度判斷在有其他 bus filter(例如 ACPI)時的行為。這是 BFF 既有的行為,值得在 `bff.h` 與 README 註明,避免其他使用者重蹈覆轍。

## 13. Spike 清單

**剩餘的 spike:** S16(composite)、S18(重新開機)可以在實作之後驗證。S9、S12 已驗證;`Disable/Failed` 可選撤銷流程的結果與測試範圍見 6.4。

| 編號 | 要驗證的事 |
|---|---|
| S7 | **已執行**:遮蔽(`BFF_DEVICE_ADD` 失敗)。結論:放棄。見 `S7-Spike.md` |
| S8 | **已執行**:`HardwareDisabled` + `NoDisplayInUI`。結論:採用。見 `S8-Spike.md` |
| S9 | **已驗證**:在已啟動裝置上測試 `PNP_DEVICE_DISABLED \| PNP_DEVICE_DONT_DISPLAY_IN_UI` 與 `PNP_DEVICE_FAILED`,並確認 PnP 後續流程、Device Manager 呈現及開啟 handle 時的行為;結果適用範圍見 6.4 |
| S10 | **已由 B-6 取代**(不再需要「撤銷之後重新附加」) |
| S11 | `IoInvalidateDeviceState` 搭配 PDO reference:裝置在撤銷期間被拔除時是否安全 |
| S12 | **已驗證**:`QUERY_PNP_DEVICE_STATE` 會到達 handler,`Information` 的 flags 語意與 `STATUS_NOT_SUPPORTED` 的處理符合預期 |
| S15 | **已完成。** `pnputil /restart-device`、`/enable-device` 無法讓代碼 29 的裝置恢復;設定 `HardwareDisabled` 後 PnP 拆除 stack,BFF(修改前)隨之銷毀 child filter,而 `ACPI` filter 保留,PDO 沒有 `DOE_DELETE_PENDING`。根因與修正見 `S15-Spike.md` 第 11 節與 `BFF-RemoveRule.md` |
| S19 | **已完成。** 執行中的裝置:`CYCLE_PORT` 成功,新 PDO、約一秒鐘恢復、重複 10 次穩定、RemoveLock 保護足夠。代碼 29 的裝置:IRP 以 `STATUS_NO_SUCH_DEVICE` 失敗,沒有重新列舉。撤銷開著大檔案複製時,重試後完成,`chkdsk` 無錯誤。見 `S19-Spike.md` 第 8 節 |
| S20 | **已驗證成立。** B-6 的 BFF 變更:代碼 29 時 filter 保留、真正拔除後銷毀、反覆插拔不累積、停用再啟用正常 |
| S16 | composite:`FailCallback` 之後的最終狀態(代碼 10、是否可見);同一裝置再次插入時,identity 快取命中並在 `QUERY_CAPABILITIES` 被封鎖 |
| S17 | **已由 B-6 取代**;hub 本身被移除時 `BffCleanupContext` 對保留的 child 的處理,已包含在 S20 的驗證項目中 |
| S18 | 封鎖中的裝置,重新啟動 Windows 之後的狀態;沒有 policy 的時間窗中它是否被啟動 |

## 14. 測試矩陣

- **Demo 2(Enforce):** 無 policy → 全部 Allow;Audit-only + Block 儲存 → 隨身碟啟動、inventory 顯示 `Block / NotEnforced / AuditOnly`;Enforce + Block 儲存 → 隨身碟在預設檢視隱藏、顯示代碼 29、沒有磁碟;鍵盤、滑鼠、hub 在同一份 policy 下不受影響(受保護)。
- **Demo 3(Revoke):** 隨身碟已啟動 → `SET_POLICY` 改為 Block 儲存 → 裝置以新的 PDO 重新列舉並被封鎖(`RevokeMode = CyclePort`,約一秒);另測開啟 handle(複製大檔案)的情況,確認檔案系統沒有損壞;`Disable/Failed` 可選模式依 S9、S12 已驗證的行為展示。
- **解除封鎖:** Block 儲存的 policy 改為 Allow 之後,`RestartRequired` 為真;重新插入裝置,裝置恢復。**不拔插無法恢復**(S15、S19)。
- **composite:** HID + 儲存的裝置,規則 `interface category = massstorage`。第一次插入(`FailCallback`)→ 裝置被移除(代碼 10);第二次插入(快取命中)→ 在 `QUERY_CAPABILITIES` 被封鎖。另測帶 `OVERRIDE_PROTECTED` 的 VID/PID 規則,以及不帶時 composite 鍵盤不受影響。
- **policy 更新競態:** 裝置插入的同時反覆 `SET_POLICY`;`SET_POLICY` 與裝置拔除交錯。
- **輸入驗證:** 超長 buffer、規則數為 0 與上限、`RuleCount` 與 buffer 長度不符、未知旗標、字串缺 NUL、版本倒退。
- **安全閥:** `EnableEnforcement = 0` 下 Enforce 不生效;已封鎖的裝置依 S15 恢復;受保護的裝置不可被一般規則封鎖,加 `OVERRIDE_PROTECTED` 才可。
- **後備(D7):** 人為讓 `START_DEVICE` 在 Block 之下到達(例如暫時停用 6.2),確認被拒絕。
- **生命週期:** 反覆插拔被封鎖的裝置 20 次,`USBPDO-N` 數量不增加;拔除後 PDO 為 `DOE_DELETE_PENDING`(S8 的 O6、O7 在 M2 實作後必須維持)。
- 全程開啟 Driver Verifier,在 xHCI 環境測試(見 M1 第 9 節的限制)。

## 15. 對 Spec 需要的修改

1. §16:狀態圖改為「生命週期 + `Decision` + `Enforcement` + `RestartRequired`」。「Blocked」的實作是 `HardwareDisabled`,裝置在 Device Manager 顯示代碼 29。
2. §16/§17:啟動前封鎖的機制是 `IRP_MN_QUERY_CAPABILITIES`(`HardwareDisabled`、`NoDisplayInUI`),不是 `BFF_DEVICE_ADD` 失敗,也不是 `START_DEVICE` 失敗。
3. §16/§18:補入 S9、S12 已驗證的 `Disable/Failed` 可選撤銷路徑,並明確標示驗證環境範圍;預設 `CyclePort` 流程仍為非同步且具強制拔除效果。
4. §15:註明 M2 的預設為 fail-open、受保護裝置的規則,以及重新開機後沒有 policy 的時間窗(6.7)。
5. §12:說明 composite 的第一次插入限制與 identity 快取。
6. §20/§21:`SET_POLICY` 等 IOCTL 的函式碼與輸入驗證要求,補入第 9 節。
7. §25:API 示範矩陣中的 `BffDeviceWdmAcquireRemoveLock` / `ReleaseRemoveLock`,M1 沒有使用。M2 以 RemoveLock 保護非同步的 `IOCTL_INTERNAL_USB_CYCLE_PORT`(撤銷,D8、S19 已驗證)就是這組 API 的真實示範情境(§26)。
