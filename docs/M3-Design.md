# M3 (Management) 設計文件

本文件依 `SPECIFICATION.new.md` §32 的 M3 範圍展開：Windows Service、Console、IOCTL protocol、Event reporting、Policy synchronization、Last-known-good policy。格式比照 `M2-Design.md`。程式碼註解一律使用英文。

## 1. 決策

| 編號 | 決策 |
|---|---|
| D1 | Kernel 仍是 enforcement point，service 是 policy authority。Kernel 不同步等待 user mode（Spec §14）。 |
| D2 | **LKG 存放於 driver 自己的登錄值**（`Parameters\LastKnownGoodPolicy`，REG_BINARY）。理由是 `DriverEntry` 即可讀取，不依賴檔案系統或 service。 |
| D3 | `SET_POLICY` 成功後才持久化。持久化失敗不使 `SET_POLICY` 失敗，但要回報（`LkgPersisted = 0`，並產生 `PolicyError` 事件）。 |
| D4 | `REMOVE_POLICY` 代表管理者的明確意圖，會**刪除** LKG。Service 停止或 driver 卸載不會。 |
| D5 | 事件採**固定大小的 kernel ring buffer**（256 筆，非分頁），溢位時丟最舊的一筆，以 sequence 缺口回報遺失。 |
| D6 | `GET_EVENTS`（0x806）採 inverted call：沒有新事件時 request 進入 manual queue 等待。 |
| D7 | Console 預設經 Service（Spec §22）。直連 driver 保留為 `--direct`，供除錯與 bring-up。 |
| D8 | Protocol 升為 **V3**，V1/V2 結構不變（append-only 規則）。 |
| D9 | Service 的 policy 來源與 event sink 以函式表抽象，DLP 廠商可替換（Spec §22）。 |
| D10 | **控制裝置的生命週期綁定 hub filter 裝置**：第一個 filter 裝置建立時才建立控制裝置，最後一個 filter 裝置清理時刪除。依據：WDF 文件指出，在 driver 刪除控制裝置之前，作業系統不會卸載該 driver；若在 `DriverEntry` 建立且從不刪除，driver 永遠無法卸載，`EvtDriverUnload` 也不會執行。刪除控制裝置時必須讓仍在使用它的 client 關閉 handle（見 §4.4）。注意：只要仍有 hub filter 裝置存在，PnP driver 本來就不能以 `sc stop` 卸載（回傳 1052），這是預期行為，不是缺陷。 |

M3 **不包含**：WPP（沿用 `USBBFF_LOG`）、policy 簽章與防竄改（廠商責任，見 §9 風險）、selective interface enforcement（M4）。

## 2. 檔案總覽

| 檔案 | 狀態 | 職責 |
|---|---|---|
| `shared/UsbBffProtocol.h` | 修改 | V3：事件、`GET_EVENTS`、policy summary V3、capabilities V3 |
| `shared/UsbBffServiceProtocol.h` | **新增** | Console ↔ Service 的 named pipe 協定 |
| `shared/PolicyText.c/.h` | **新增** | user-mode 的 policy 文字檔解析（自 Console 抽出，Console 與 Service 共用；Console 內不得留有重複的解析程式） |
| `driver/.../Event.c` | **新增** | ring buffer、事件發佈、等待中的 request 處理、事件子系統的收尾（`UsbBffEventShutdown`） |
| `driver/.../PolicyStore.c` | **新增** | LKG 的讀、寫、刪除與完整性檢查 |
| `driver/.../Policy.c` | 修改 | 拆出 validate／install，提供目前 policy 的複本 |
| `driver/.../Control.c` | 修改 | `GET_EVENTS`、V3 summary／capabilities、持久化呼叫點、**控制裝置的建立與刪除（D10）** |
| `driver/.../Inventory.c`、`Enforcement.c`、`Pnp.c` | 修改 | 狀態轉換集中化並發佈事件 |
| `driver/.../Device.c` | 修改 | 發佈事件；filter 裝置的 context 與 cleanup callback（取得與釋放控制裝置的參考，D10） |
| `driver/.../Driver.c` | 修改 | 載入 LKG、初始化 event 子系統與控制裝置管理、新登錄值 |
| `driver/.../UsbBffClient.h` | 修改 | 事件型別、context 欄位、新原型 |
| `service/UsbDeviceControlService/*` | **新增** | 見 §6 |
| `app/UsbDeviceControlConsole/main.c` | 修改 | `events`、經 service 的模式、`--direct` |
| `install/UsbBffClient.inx`、`*.vcxproj(.filters)`、`scripts/` | 修改 | 新登錄預設值、新原始檔、service 安裝腳本 |

## 3. Protocol V3（`shared/UsbBffProtocol.h`）

```c
#define USB_BFF_PROTOCOL_VERSION        3
#define USB_BFF_STRUCTURE_VERSION_V3    3

// 0x806 was reserved for GET_EVENTS since M1.
#define IOCTL_USB_BFF_GET_EVENTS \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x806, METHOD_BUFFERED, FILE_READ_ACCESS)

#define USB_BFF_EVENT_RING_SIZE         256
#define USB_BFF_MAX_EVENTS_PER_CALL     64

// Event types (Spec section 19).
#define USB_BFF_EVENT_DEVICE_ADDED      1
#define USB_BFF_EVENT_DEVICE_STARTED    2
#define USB_BFF_EVENT_DEVICE_REMOVED    3
#define USB_BFF_EVENT_DEVICE_ALLOWED    4   // Decision may be Allow or Audit
#define USB_BFF_EVENT_DEVICE_AUDIT      5   // Block recorded but not enforced (audit-only etc.)
#define USB_BFF_EVENT_DEVICE_BLOCKED    6   // HwDisabled / CallbackFailed
#define USB_BFF_EVENT_POLICY_REVOKED    7   // RevokeRequested / CyclePending / Revoked / CycleFailed
#define USB_BFF_EVENT_POLICY_CHANGED    8   // installed, removed or loaded from LKG
#define USB_BFF_EVENT_POLICY_ERROR      9   // rejected SET_POLICY, LKG load/persist failure

#define USB_BFF_POLICY_SOURCE_NONE      0
#define USB_BFF_POLICY_SOURCE_IOCTL     1
#define USB_BFF_POLICY_SOURCE_LKG       2

#pragma pack(push, 4)

typedef struct _USB_BFF_EVENT_V3
{
    ULONG     Size;                 // sizeof(USB_BFF_EVENT_V3)
    ULONG     Type;                 // USB_BFF_EVENT_*
    ULONGLONG Sequence;             // monotonic within one driver load, starts at 1
    ULONGLONG Time100ns;            // system time (FILETIME epoch)
    LONG      Status;               // NTSTATUS, policy events only
    ULONG     Decision;             // USB_BFF_DECISION_* (0 = none)
    ULONG     Enforcement;          // USB_BFF_ENFORCEMENT_*
    ULONG     Reason;
    ULONG     ReasonCode;
    ULONG     RestartRequired;
    GUID      PolicyId;
    ULONG     PolicyVersion;
    ULONG     RuleIndex;
    // Device part (zero for policy events). The serial number is the part of InstanceId
    // after the last '\' when HasSerial is 1.
    USHORT    VID;
    USHORT    PID;
    USHORT    BcdDevice;
    USHORT    Reserved0;
    ULONG     NodeKind;
    ULONG     Category;
    ULONG     IsComposite;
    ULONG     InterfaceCategoryMask;
    ULONG     HasSerial;
    ULONG     PortNumber;
    GUID      ContainerId;
    WCHAR     InstanceId[USB_BFF_MAX_STRING];
} USB_BFF_EVENT_V3, *PUSB_BFF_EVENT_V3;

typedef struct _USB_BFF_GET_EVENTS_INPUT_V3
{
    ULONG     Size;
    ULONG     Version;              // USB_BFF_STRUCTURE_VERSION_V3
    ULONG     Flags;                // USB_BFF_GET_EVENTS_WAIT
    ULONG     MaxEvents;            // 0 = probe: header only, nothing consumed
    ULONGLONG AfterSequence;        // return events with Sequence > AfterSequence
} USB_BFF_GET_EVENTS_INPUT_V3, *PUSB_BFF_GET_EVENTS_INPUT_V3;

#define USB_BFF_GET_EVENTS_WAIT         0x00000001

typedef struct _USB_BFF_GET_EVENTS_OUTPUT_V3
{
    ULONG     HeaderSize;
    ULONG     Version;
    ULONG     EntrySize;
    ULONG     ReturnedCount;
    GUID      LoadId;               // changes on every driver load; sequence restarts with it
    ULONGLONG FirstSequence;        // oldest event still in the ring (0 when empty)
    ULONGLONG NextSequence;         // sequence the next event will get
    ULONGLONG LostCount;            // events dropped between AfterSequence and the first returned
    USB_BFF_EVENT_V3 Entries[1];
} USB_BFF_GET_EVENTS_OUTPUT_V3, *PUSB_BFF_GET_EVENTS_OUTPUT_V3;

typedef struct _USB_BFF_POLICY_SUMMARY_V3
{
    USB_BFF_POLICY_SUMMARY_V2 V2;   // V2 first: a V3 caller can reuse V2 handling
    ULONG Source;                   // USB_BFF_POLICY_SOURCE_*
    ULONG LkgPresent;               // a valid LKG value exists in the registry
    ULONG LkgPersisted;             // the current policy has been written to the LKG
    LONG  LkgLastStatus;            // NTSTATUS of the last load or persist attempt
    ULONG Generation;
} USB_BFF_POLICY_SUMMARY_V3, *PUSB_BFF_POLICY_SUMMARY_V3;

typedef struct _USB_BFF_CAPABILITIES_V3
{
    USB_BFF_CAPABILITIES_V2 V2;
    ULONG EventRingSize;
    ULONG EventEntrySize;
    ULONG Features;                 // bit 0: events, bit 1: LKG
    ULONG LkgEnabled;               // registry EnableLkg
} USB_BFF_CAPABILITIES_V3, *PUSB_BFF_CAPABILITIES_V3;

#pragma pack(pop)
```

**版本選擇規則**（延續 `ENUM_DEVICES` 的做法）：`GET_POLICY` 與 `GET_CAPABILITIES` 新增**選用**輸入 `{Size, Version}`。沒有輸入時回傳 V2，舊的 Console 因此不會壞。要取得 V3 的呼叫端（含 Console 的 `policy show`）必須送出 `{8, USB_BFF_STRUCTURE_VERSION_V3}`，並以 `USB_BFF_POLICY_SUMMARY_V3` 大小的緩衝接收。

### `GET_EVENTS` 語意

- 回傳 `Sequence > AfterSequence` 的事件，最多 `min(MaxEvents, 64, buffer 可容納數)` 筆。
- `LostCount` 是 `AfterSequence` 與第一筆回傳事件之間的缺口。出現時，呼叫端必須以 `ENUM_DEVICES` 重新取得完整狀態。
- 沒有事件且未帶 `WAIT`：回傳 `STATUS_SUCCESS`、`ReturnedCount = 0`。
- 沒有事件且帶 `WAIT`：request 進入 manual queue，直到有事件、被取消或控制裝置被刪除。
- `MaxEvents = 0` 是 probe，只回傳 `LoadId`、`FirstSequence`、`NextSequence`，不消耗任何東西。
- **輸入與輸出共用同一個 buffer（METHOD_BUFFERED），且輸出 header 會覆蓋整個輸入結構。** 因此：
  - handler 必須先把 `AfterSequence`、`MaxEvents`、`Flags` 讀到區域變數，才能寫 output（沿用 `UsbBffpEnumDevices` 的規則）。
  - **等待中的 request 日後會被重新讀取輸入**，所以在確定要回覆之前，不得寫入 output 的前 `HeaderSize` 位元組。實作順序：先把事件複製到 header 之後的 `Entries[]`，再判斷「沒有事件且要等待」並以內部狀態 `STATUS_NO_MORE_ENTRIES` 返回（輸入保持完整），確定要回覆才寫 header。
- 多個讀取者互不影響：ring 是共用的，每個讀取者自己記 `AfterSequence`。

## 4. Driver 設計

### 4.1 `Event.c`（新增）

```c
typedef struct _USBBFF_EVENT_STORE
{
    WDFSPINLOCK       Lock;                        // leaf lock, usable at DISPATCH_LEVEL
    GUID              LoadId;
    ULONGLONG         NextSequence;                // starts at 1
    ULONG             Head;                        // index of the oldest entry
    ULONG             Count;
    USB_BFF_EVENT_V3  Ring[USB_BFF_EVENT_RING_SIZE];   // non-paged, ~100 KB
    WDFQUEUE          WaitQueue;                   // manual queue of pended GET_EVENTS
    WDFWORKITEM       DrainItem;                   // child of the control device
    volatile LONG     DrainQueued;
} USBBFF_EVENT_STORE;
```

公開介面（宣告於 `UsbBffClient.h`）：

```c
// DriverEntry: lock, ring and load id only. The work item cannot be created here (see below).
NTSTATUS UsbBffEventInitialize(_In_ WDFDRIVER Driver);

// Called when the control device is created: creates the drain work item under it.
NTSTATUS UsbBffEventSetWaitQueue(_In_ WDFQUEUE WaitQueue);

// Called by UsbBffControlDeviceRelease before the control device is deleted, and again from
// the device's cleanup callback. Idempotent.
VOID UsbBffEventShutdown(VOID);

// Callable at <= DISPATCH_LEVEL. Never blocks, never allocates.
VOID UsbBffEventPostDevice(_In_ ULONG Type, _In_ const USBBFF_DEVICE_CONTEXT *Ctx);
VOID UsbBffEventPostPolicy(_In_ ULONG Type, _In_ NTSTATUS Status);

// PASSIVE_LEVEL, called from the control queue handler.
NTSTATUS UsbBffEventGet(_In_ WDFREQUEST Request, _Out_ PULONG_PTR Information);
```

**為什麼初始化分成兩段：** KMDF 的 work item 必須以 device（或 device 的子物件）為 parent，所以不能在 `DriverEntry` 以 driver 物件為 parent 建立。`UsbBffEventInitialize` 只建立鎖、ring 與 `LoadId`（`ExUuidCreate` 失敗時以系統時間與效能計數器組出替代值，不致使 `DriverEntry` 失敗）；work item 在 `UsbBffEventSetWaitQueue` 中以控制裝置為 parent 建立。事件在控制裝置存在之前只寫入 ring。

**鎖與生命週期**

- Event lock 是 **leaf lock**，持有期間不呼叫任何其他函式。它可被 inventory wait lock 持有時取得，所以鎖順序變為：BFF parent lock → inventory lock → policy lock → event lock（persist lock 見 §4.2）。
- `UsbBffEventPostDevice` 會從 `UsbBffpCyclePortCompletion`（可能在 DISPATCH_LEVEL）呼叫，所以只做記憶體複製，不取 wait lock。
- 這依賴一條新規則：**Identity 與 Connection 的字串在 `UsbBffInventoryInsert` 之後不再改變。** 目前成立，因為 `ApplyDescriptorsLocked` 只動數值欄位與 Classification，VID/PID 僅在兩者皆為 0 時補入。`Category` 與 `InterfaceCategoryMask` 以單一 ULONG 讀取，若與更新交錯，最壞是讀到前後版本之一，可接受。此規則寫入 `Inventory.c` 的檔頭註解。
- 發佈後以 `DrainQueued` 的 compare-exchange 保證只排入一個 work item。排入動作在 event spin lock 保護下進行（讀取 `DrainItem` 並呼叫 `WdfWorkItemEnqueue`，後者不會阻塞），使 `UsbBffEventShutdown` 能與發佈者互斥。Work item 在 PASSIVE_LEVEL 逐一取出等待中的 request，用 `WdfRequestRetrieveInputBuffer` 重新讀取各自的 `AfterSequence`，填入輸出並完成。沒有事件可回的 request 以 `WdfRequestForwardToIoQueue` 放回同一個 queue。
- **收尾（`UsbBffEventShutdown`）：** 在 event lock 內同時把 `DrainItem` 與 `WaitQueue` 設為 NULL，鎖外再 `WdfWorkItemFlush` 等待已排入或執行中的 drain，最後對原本的 wait queue 呼叫 `WdfIoQueuePurgeSynchronously`，使所有等待中的 `GET_EVENTS` 以 `STATUS_CANCELLED` 完成。此後的發佈只寫 ring，不再接觸 work item，新的等待請求會得到 `STATUS_DEVICE_NOT_READY`。函式可重複呼叫（第二次時指標皆為 NULL）。
  - **必須主動 purge，不能依賴框架：** 實測顯示，控制裝置被刪除時，等待中的 `GET_EVENTS` 不會自動被取消；client 因此一直阻塞、不關閉 handle，控制裝置的實際銷毀被延後到 client 結束之後，driver 也就沒有被卸載。
  - 它由 `UsbBffControlDeviceRelease`（刪除之前）呼叫，也由控制裝置的 `EvtCleanupCallback` 呼叫作為保險，不依賴 KMDF 對父、子物件的清理順序。控制裝置若被重建，`UsbBffEventSetWaitQueue` 會重新設定 `DrainItem`、`WaitQueue` 並重設 `DrainQueued`。
- Request 在 manual queue 中可被取消，取消由 framework 處理。**待驗證 S21：** file handle 關閉時，framework 是否自動取消該 handle 的等待中 request。若不會，需要 `WDF_FILEOBJECT_CONFIG.EvtFileCleanup`，在其中以 `WdfIoQueueFindRequest` 找出並取消屬於該 file object 的 request。**控制裝置被刪除時，等待中的 request 不會自動被取消**（S26 已實測確認），由 `UsbBffEventShutdown` 主動 purge。
- 單一時間點上等待中的 request 上限設為 8，超過回 `STATUS_INSUFFICIENT_RESOURCES`。因為 control device 只有 SYSTEM 與 Administrators 可開啟，這只是防止誤用。

**事件欄位填入**

```c
// Copies the identity part of an event from the context. Only fields that are immutable
// after inventory insertion are read without the inventory lock.
static VOID
UsbBffpFillDeviceEvent(
    _Out_ PUSB_BFF_EVENT_V3 Event,
    _In_ ULONG Type,
    _In_ const USBBFF_DEVICE_CONTEXT *Ctx
    );
```

`Decision`、`Enforcement`、`Reason` 等以 `InterlockedCompareExchange` 讀取（與 `UsbBffpIsEnforcedBlock` 相同）。`Time100ns` 以 `KeQuerySystemTime`（可在 DISPATCH_LEVEL 呼叫）。

### 4.2 `PolicyStore.c`（新增）與 `Policy.c` 重構

**儲存格式**

```c
#define USBBFF_LKG_MAGIC            'GKLU'
#define USBBFF_LKG_FORMAT_VERSION   1

typedef struct _USBBFF_LKG_HEADER
{
    ULONG Magic;
    ULONG FormatVersion;
    ULONG PolicySize;       // bytes of the USB_BFF_POLICY_HEADER_V2 blob that follows
    ULONG Crc32;            // RtlComputeCrc32 over the blob; detects corruption, NOT tampering
} USBBFF_LKG_HEADER;
```

值名稱 `LastKnownGoodPolicy`（REG_BINARY），位於 `Parameters` 之下。

**Policy.c 的拆分**

```c
// Pure validation (the checks that exist in UsbBffPolicySet today). No allocation, no lock.
NTSTATUS UsbBffPolicyValidate(_In_reads_bytes_(Len) const VOID *Input, _In_ ULONG Len);

// Validate + copy + swap. Source is recorded for GET_POLICY and events.
NTSTATUS UsbBffPolicySetEx(_In_reads_bytes_(Len) const VOID *Input, _In_ ULONG Len, _In_ ULONG Source);

// Returns a pool copy of the installed policy (caller frees with USBBFF_TAG) or NULL.
// Used by the persist path so the write happens outside the policy lock. The allocation is
// made outside the policy lock and the copy is retried when the generation changed.
NTSTATUS UsbBffPolicyCopyCurrent(_Outptr_result_maybenull_ PVOID *Copy, _Out_ PULONG Len, _Out_ PULONG Generation);
```

`UsbBffPolicySet` 保留為 `UsbBffPolicySetEx(..., SOURCE_IOCTL)` 的包裝。Policy store 新增 `Source`、`LkgPersisted`、`LkgPresent`、`LkgLastStatus`，皆在 policy lock 下讀寫。

**PolicyStore 介面**

```c
// Creates the persist lock and opens the Parameters key. A key that cannot be opened is NOT
// fatal: Load and Persist report it through their own failure paths.
NTSTATUS UsbBffPolicyStoreInitialize(_In_ WDFDRIVER Driver);

// DriverEntry: read, verify (magic, size bounds, CRC), validate, install with Source = LKG.
// A bad value is reported, never fatal, and leaves the driver in the no-policy state.
// EnableLkg = 0 is reported as POLICY_ERROR with STATUS_NOT_SUPPORTED.
NTSTATUS UsbBffPolicyStoreLoad(VOID);

// After a successful SET_POLICY. Serialised by the persist lock. Writes the value and flushes
// the key (ZwFlushKey). Every failure is recorded and reported (POLICY_ERROR) here, once.
NTSTATUS UsbBffPolicyStorePersistCurrent(VOID);

// REMOVE_POLICY. Removes the in-memory policy, then the stored value, and flushes the key.
// The caller reports a failure.
NTSTATUS UsbBffPolicyStoreDelete(VOID);
```

載入時查詢值大小的第一次呼叫，依框架路徑不同會回傳 `STATUS_BUFFER_TOO_SMALL` 或 `STATUS_BUFFER_OVERFLOW`，兩者都要接受（S22）。

**持久化的時序與競態**

```text
SET_POLICY (PASSIVE_LEVEL)
  1. UsbBffPolicySetEx(...)              installs in memory; the IOCTL result is decided here
  2. UsbBffEventPostPolicy(CHANGED)
  3. UsbBffInventoryReevaluateAll()      (unchanged from M2)
  4. UsbBffPolicyStorePersistCurrent()
       acquire persist lock
         UsbBffPolicyCopyCurrent()       takes the policy lock briefly, copies, releases
         write header + blob (WdfRegistryAssignValue), then ZwFlushKey
         on success: LkgPersisted = 1 only if the copied generation == the current generation
       release persist lock
       on failure: LkgLastStatus = status, post POLICY_ERROR (inside PersistCurrent);
                   SET_POLICY still succeeds
```

- 以 persist lock 串行化，加上「寫入的永遠是目前最新的 policy」，使兩個並行的 `SET_POLICY` 不會讓舊版本蓋掉新版本。
- 鎖順序補上：persist lock → policy lock。
- 順序決定：先讓 policy 生效，再持久化。若持久化失敗，系統仍在新 policy 下運作，只是重新開機後會用舊的 LKG。這個差距由 `LkgPersisted = 0` 暴露。
- **失敗只回報一次：** `PersistCurrent` 自己負責所有失敗路徑的 `POLICY_ERROR`，`Control.c` 不得重複發佈。`REMOVE_POLICY` 的刪除失敗則由 `Control.c` 回報（`Delete` 本身不發佈事件）。
- **必須 flush：** 登錄檔是延遲寫入，沒有 `ZwFlushKey` 時，`SET_POLICY` 後不久強制重開機可能遺失 LKG，等於重新開啟 no-policy window（S23）。
- `REMOVE_POLICY`：記憶體清除 → 刪除登錄值並 flush → `PolicyChanged` 事件 → 重新評估。刪除失敗同樣只回報。

**DriverEntry 的載入時機（消除 Spec §15.2 的 no-policy window）**

```text
WdfDriverCreate -> ReadSettings -> InventoryInitialize -> PolicyInitialize
  -> PolicyStoreInitialize -> EventInitialize
  -> PolicyStoreLoad            // policy is in place before any child can be added
  -> BffInitialize -> ControlInitialize
```

`ControlInitialize` 只建立管理控制裝置生命週期的鎖，**不建立控制裝置**（見 §4.4，D10）。載入的 policy 仍受 M2 的所有保護：hub、純 HID 裝置、identity 不完整的 composite 都不會被封鎖。LKG 載入失敗或 `EnableLkg = 0` 時，回到 `NoPolicyDecision` 行為，並發佈 `POLICY_ERROR` 事件（ring 會保留到 service 連上）。

**LKG 引發的新風險與緩解**

- 壞的 LKG 可能在開機時封鎖裝置。緩解依序為：受保護裝置規則、`EnableEnforcement = 0`、新的 `EnableLkg = 0`（登錄值，預設 1，不載入 LKG）。
- 任何有 Services key 寫入權限的人都能改寫 LKG，信任等級與現有的 kill switch 登錄值相同。Policy 簽章與防竄改屬廠商責任。
- `EnableLkg = 0` 時，`SET_POLICY` 既不寫入也不刪除 LKG；之後重新啟用並重新開機，舊的 LKG 會被載入。這是刻意的行為，需在 README 註明。

### 4.3 狀態轉換集中化與事件發佈點

事件不應散落在各 handler。M2 的 `Decision` / `Enforcement` / `RestartRequired` 以 `InterlockedExchange` 直接寫入，分布在 `Inventory.c`、`Enforcement.c`、`Pnp.c`。M3 引入三個 helper，取代需要即時發佈事件的寫入；其他寫入則在狀態更新完成後呼叫 `UsbBffContextNoteDecision`：

```c
// Replaces InterlockedExchange(&Ctx->Enforcement, ...). Posts an event when the externally
// visible tuple (Decision, Enforcement, RestartRequired) differs from the last reported one.
LONG UsbBffContextSetEnforcement(_Inout_ PUSBBFF_DEVICE_CONTEXT Ctx, _In_ LONG New);

// Replaces InterlockedCompareExchange(&Ctx->Enforcement, New, Expected).
LONG UsbBffContextCasEnforcement(_Inout_ PUSBBFF_DEVICE_CONTEXT Ctx, _In_ LONG New, _In_ LONG Expected);

// Called after Decision / Reason are written (end of UsbBffInventoryEvaluateContext etc.).
VOID UsbBffContextNoteDecision(_Inout_ PUSBBFF_DEVICE_CONTEXT Ctx);
```

`UsbBffInventoryEvaluateContext` 保留直接寫入 `Enforcement`（`NotEvaluated → NotEnforced`）：`UsbBffDeviceAdd` 會在 inventory 插入前呼叫它，若此處使用 `UsbBffContextSetEnforcement`，`Allowed` 可能早於 `Added`。因此由 `UsbBffDeviceAdd` 先發佈 `Added`，再呼叫 `UsbBffContextNoteDecision`。`UsbBffInventoryEvaluateByPdo` 與 `UsbBffInventoryReevaluateAll` 的直接寫入，之後都會緊接著呼叫 `UsbBffContextNoteDecision`，行為等價。

Context 新增欄位：`volatile LONG LastEventKey`（`Decision << 16 | Enforcement << 8 | RestartRequired`）、`volatile LONG RemovedEventSent`。去重以 `InterlockedExchange(&LastEventKey, key) != key` 判斷，避免 `ReevaluateAll` 對每個裝置在每次 `SET_POLICY` 都產生事件。

**事件類型的推導（依序判斷，第一個符合者為準）：**

| 條件 | 事件 |
|---|---|
| `Decision == Block`、已強制，且 `Enforcement ∈ {NotEvaluated, NotEnforced}` | **不發佈**，也不記錄 key。決定尚未生效，待 enforcement 變化後再發佈；否則會把 Block 報成「allowed」 |
| `RestartRequired` 為真 | `Decision == Allow` → `DEVICE_ALLOWED`；否則 `DEVICE_AUDIT`（政策已放行，但 PnP 仍待重新插入；報告決定而不是過時的 enforcement 狀態） |
| `Enforcement ∈ {HwDisabled, CallbackFailed}` | `DEVICE_BLOCKED` |
| `Enforcement ∈ {RevokeRequested, CyclePending, Revoked, CycleFailed}` | `POLICY_REVOKED` |
| `Decision == Audit`，或 `Decision == Block` 且未強制 | `DEVICE_AUDIT` |
| 其他（Allow、`NotEnforced`） | `DEVICE_ALLOWED` |

**其餘發佈點：**

| 事件 | 位置 |
|---|---|
| `DEVICE_ADDED` | `UsbBffDeviceAdd`，`UsbBffInventoryInsert` 之後 |
| `DEVICE_STARTED` | `UsbBffInventoryMarkStarted`，鎖內設定狀態之後 |
| `DEVICE_REMOVED` | `UsbBffPnpSurpriseRemoval` 與 `UsbBffDeviceRemove`，以 `RemovedEventSent` 去重 |
| `POLICY_CHANGED` | `UsbBffpSetPolicy`、`UsbBffpRemovePolicy`、`UsbBffPolicyStoreLoad` |
| `POLICY_ERROR` | `SET_POLICY` 被拒（`Status` 帶 NTSTATUS，例如 `STATUS_REVISION_MISMATCH`）、LKG 載入或持久化失敗（各只發佈一次） |

被封鎖（代碼 29）的裝置在 PnP 移除 stack 後，BFF 依 B-6 保留 child filter，因此**不會**有 `DEVICE_REMOVED`，直到 PDO 真的消失。這與 M2 的 inventory 行為一致，文件要寫明。

### 4.4 `Control.c`

- **控制裝置的生命週期（D10）。** 控制裝置不在 `DriverEntry` 建立，原因是：在 driver 刪除控制裝置之前，作業系統不會卸載 driver，若永遠不刪除，`EvtDriverUnload` 不會執行，driver 也無法重新載入。改為：
  - `UsbBffControlInitialize(Driver)`：`DriverEntry` 呼叫，建立保護參考計數的 wait lock，並初始化 `UsbBffControlGoneEvent`（通知事件，初始為已觸發，表示目前沒有控制裝置）。
  - `UsbBffControlDeviceAcquire()`：每個 hub filter 裝置建立時呼叫（`UsbBffCreateDevice` 在 `WdfDeviceCreate` 成功之後）。參考計數 0→1 時建立控制裝置；建立成功則清除 `UsbBffControlGoneEvent` 與 `UsbBffControlStopping`。建立失敗只記錄，不使 filter 失敗，之後的 filter 裝置會重試。
  - `UsbBffControlDeviceRelease()`：filter 裝置的 `EvtCleanupCallback` 呼叫。計數歸零時，**在鎖之外**依序：(1) 設定 `UsbBffControlStopping`；(2) `UsbBffEventShutdown()`（purge 等待中的 `GET_EVENTS`）；(3) `WdfObjectDelete` 刪除控制裝置；(4) 以最長 3 秒的有限等待，等待 `UsbBffControlGoneEvent`（由控制裝置的 `EvtDestroyCallback` 觸發）。逾時只記錄 "driver unload is deferred"。
  - **`UsbBffControlStopping` 旗標：** 設定後，`UsbBffEvtControlIoDeviceControl` 對所有 IOCTL 回傳 `STATUS_DEVICE_REMOVED`（Win32 1617）。這是為了讓以輪詢方式使用控制裝置的 client（例如 Console 的 `-w` 模式，每秒 `ENUM_DEVICES`）在下一次呼叫失敗並關閉 handle；purge 只處理等待中的請求，不會影響這類短暫呼叫。
  - **為何需要有限等待：** 作業系統是在移除最後一個裝置時判斷是否卸載 driver。若此時 client 的 handle 尚未關閉，控制裝置仍在，driver 就不會被卸載，之後也沒有事件再觸發一次判斷（殘留的、沒有裝置的 driver）。purge 與旗標讓 client 在數秒內關閉 handle，等待則讓判斷發生在 handle 關閉之後。
  - **殘留 driver 的剩餘情況：** 一直持有 handle 卻不再發出任何 IOCTL 的程式，仍會讓 driver 殘留，直到該程式關閉 handle。此時 driver 在下一個裝置出現時被重用，`DriverEntry` 不會重新執行，`LoadId` 也不會改變，service 重連時看不到 `Driver load id changed`，這是預期行為。要強制換成新的 `.sys`，需先確保沒有 handle 再卸載。
  - Filter 裝置的 context 記錄 `HoldsControlRef`，確保失敗的建立流程不會釋放從未取得的參考，也不會重複釋放。
  - 控制裝置本身的 `EvtCleanupCallback` 呼叫 `UsbBffEventShutdown()`（保險），`EvtDestroyCallback` 觸發 `UsbBffControlGoneEvent`。
- 在 `UsbBffpControlDeviceCreate` 建立第二個 queue（manual、`PowerManaged = WdfFalse`）交給 `UsbBffEventSetWaitQueue`（它同時建立 drain work item）。預設 queue 維持 sequential；`GET_EVENTS` 只做「取得資料或轉送到 manual queue」，不會阻塞其他 IOCTL。
- `UsbBffEvtControlIoDeviceControl` 新增 `IOCTL_USB_BFF_GET_EVENTS`。處理函式回傳「已完成」或「已轉送」兩種結果，轉送時不得再呼叫 `WdfRequestCompleteWithInformation`。
- `GET_POLICY`／`GET_CAPABILITIES`：若 `InputBufferLength == 0` 回傳 V2；否則驗證 `{Size, Version}`，版本為 V2 或 V3，其他回 `STATUS_REVISION_MISMATCH`。
- `SET_POLICY` 成功後呼叫 `UsbBffPolicyStorePersistCurrent()`，**不再另行發佈持久化失敗的事件**（由 PolicyStore 負責）。
- 新增 `C_ASSERT`：事件型別數值、`sizeof(USB_BFF_EVENT_V3) % 4 == 0`、`USB_BFF_EVENT_RING_SIZE == 256`。

### 4.5 其他 driver 檔案

- **`Driver.c`**：`UsbBffEnableLkg`（預設 TRUE）以 `UsbBffReadFlag` 讀取。`DriverEntry` 結尾以 `UsbBffControlInitialize` 取代原本的 `UsbBffControlDeviceCreate`。`EvtDriverUnload` 只釋放記憶體中的 policy（`UsbBffPolicyRemove`）並記錄一行日誌；**不刪除 LKG**（D4）。此函式現在才真正會被呼叫：控制裝置已隨最後一個 filter 裝置刪除，driver 才可能被卸載，所以卸載時不會再有 IOCTL 或事件發佈者與它競爭。**驗證卸載的方式：** 只要仍有 hub filter 裝置存在，`sc stop UsbBffClient` 會回傳 1052（PnP driver 的一般行為）。請以 `pnputil /delete-driver <oemNN.inf> /uninstall /force` 觸發卸載，並在 DbgView 觀察 `UsbBffEvtDriverUnload`。不要以 `pnputil /disable-device` 停用主控制器來測試：停用狀態在重新開機後仍保留，若只有 USB 鍵盤與滑鼠，將無法重新啟用。
- **`Device.c`**：`UsbBffCreateDevice` 為 filter 裝置配置 context（`USBBFF_FILTER_CONTEXT`）並設定 `EvtCleanupCallback`，用來取得與釋放控制裝置的參考。
- **`UsbBffClient.h`**：新增事件相關原型（含 `UsbBffEventShutdown`）、控制裝置管理原型、context 欄位、`UsbBffEnableLkg` 外部宣告。
- **`UsbBffClient.inx`**：`[UsbBff_Service_AddReg]` 新增 `HKR,Parameters,EnableLkg,0x00010003,1`（NOCLOBBER）。
- **`.vcxproj` / `.filters`**：加入 `Event.c`、`PolicyStore.c`。

## 5. 共用 user-mode 程式碼

**`shared/PolicyText.h/.c`**：把 `main.c` 的 `ParsePolicyRule`、`LoadPolicyFile` 及輔助函式（`ParseNumber`、`ParseGuid`、`ParseDecision`、`ParseCategory`、`Trim`）移入，並改為可回報行號與錯誤字串。Console 內**不得**保留這些函式的複本：

```c
typedef struct _POLICY_TEXT_ERROR
{
    DWORD  Line;                // 1-based, 0 when not line related
    WCHAR  Message[128];
} POLICY_TEXT_ERROR;

// Parses policy text (UTF-8 or UTF-16 file contents already decoded to WCHAR) into the wire
// structure. The caller frees *Buffer with free().
DWORD PolicyTextParse(_In_z_ const WCHAR *Text, _Outptr_ PVOID *Buffer, _Out_ PDWORD Size,
                      _Out_ POLICY_TEXT_ERROR *Error);

DWORD PolicyTextLoadFile(_In_z_ const WCHAR *Path, _Outptr_ PVOID *Buffer, _Out_ PDWORD Size,
                         _Out_ POLICY_TEXT_ERROR *Error);
```

這同時處理既有 `docs/policy.txt` 的 BOM 問題：讀檔時偵測 UTF-8 BOM 與 UTF-16 BOM，不再依賴 `_wfopen_s(..., L"rt")` 的行為。檔案大小上限 1 MB。標頭 `PolicyText.h` 與 `EventSink.h` 在包含 `UsbBffProtocol.h` 之前，必須先包含 `<winioctl.h>`（`CTL_CODE`）。

**`shared/UsbBffServiceProtocol.h`**：Console 與 Service 之間的 named pipe（message mode）。

```c
#define USB_BFF_SERVICE_PIPE_NAME   L"\\\\.\\pipe\\UsbDeviceControlService"
#define USB_BFF_SERVICE_PROTOCOL    1
#define USB_BFF_SERVICE_MAX_MESSAGE (128 * 1024)

#define USB_BFF_SVC_GET_STATUS      1   // service + driver connection, policy summary V3
#define USB_BFF_SVC_ENUM_DEVICES    2   // proxy of the driver's ENUM_DEVICES (V2)
#define USB_BFF_SVC_POLICY_APPLY    3   // payload: policy text; service validates, stores, pushes
#define USB_BFF_SVC_POLICY_CLEAR    4
#define USB_BFF_SVC_EVENTS_AFTER    5   // long poll against the service's own event buffer

typedef struct _USB_BFF_SVC_REQUEST
{
    ULONG Size;             // header + payload
    ULONG Version;          // USB_BFF_SERVICE_PROTOCOL
    ULONG Command;
    ULONG Flags;
    ULONGLONG Argument;     // EVENTS_AFTER: sequence; others: 0
    ULONG TimeoutMs;        // EVENTS_AFTER: max wait, capped by the service at 30 s
    ULONG PayloadSize;
    // payload follows
} USB_BFF_SVC_REQUEST;

typedef struct _USB_BFF_SVC_RESPONSE
{
    ULONG Size;
    ULONG Version;
    ULONG Command;
    ULONG Win32Error;       // ERROR_SUCCESS or the failure
    ULONG PayloadSize;
    // payload follows; for failures, a UTF-16 message (policy parse errors include the line)
} USB_BFF_SVC_RESPONSE;
```

## 6. Service 設計（`service/UsbDeviceControlService/`）

### 6.1 檔案與職責

| 檔案 | 職責 |
|---|---|
| `Service.c` | `wmain`（`install` / `uninstall` / `console` / 無參數 = SCM）、`ServiceMain`、`HandlerEx`、停止事件、各執行緒的啟動與收尾 |
| `Config.c/.h` | 讀取 `HKLM\SOFTWARE\UsbDeviceControl\Service`：`PolicyPath`（預設 `%ProgramData%\UsbDeviceControl\policy.txt`）、`EventLogPath`、`EventLogMaxBytes`（預設 8 MB）、`EventLogKeep`（預設 3）、`ReconnectMaxMs` |
| `DriverClient.c/.h` | 對 driver IOCTL 的型別安全包裝，含 overlapped I/O |
| `PolicySync.c/.h` | policy 來源、版本比較、推送、檔案監看、重連後重新同步 |
| `EventPump.c/.h` | 事件讀取執行緒與 sink 分派 |
| `EventSink.c/.h` | sink 函式表、JSON Lines sink、記憶體 ring（供 IPC） |
| `Ipc.c/.h` | named pipe 伺服器 |
| `Common.h` | `SvcLog()`、同步原語、`SERVICE_STATE` |

### 6.2 `DriverClient`

```c
typedef struct _DRIVER_CLIENT DRIVER_CLIENT;    // opaque: the device handle

DWORD DriverClientOpen(_Out_ DRIVER_CLIENT **Client);      // FILE_FLAG_OVERLAPPED, GENERIC_READ|WRITE
VOID  DriverClientClose(_In_ DRIVER_CLIENT *Client);

DWORD DriverClientGetVersion(_In_ DRIVER_CLIENT *C, _Out_ USB_BFF_VERSION_V1 *V);
DWORD DriverClientGetCapabilities(_In_ DRIVER_CLIENT *C, _Out_ USB_BFF_CAPABILITIES_V3 *Caps);
DWORD DriverClientGetPolicy(_In_ DRIVER_CLIENT *C, _Out_ USB_BFF_POLICY_SUMMARY_V3 *S);
DWORD DriverClientSetPolicy(_In_ DRIVER_CLIENT *C, _In_ const VOID *Blob, _In_ DWORD Size);
// Same, with the header Flags set on a private copy (USB_BFF_SET_POLICY_FORCE). The size check
// uses FIELD_OFFSET(USB_BFF_POLICY_HEADER_V2, Rules): a policy without rules is valid.
DWORD DriverClientSetPolicyEx(_In_ DRIVER_CLIENT *C, _In_ const VOID *Blob, _In_ DWORD Size, _In_ ULONG Flags);
DWORD DriverClientRemovePolicy(_In_ DRIVER_CLIENT *C);
DWORD DriverClientEnumDevices(_In_ DRIVER_CLIENT *C, _Outptr_ PUSB_BFF_ENUM_DEVICES_OUTPUT_V2 *Out);

// Waits for events (or for StopEvent). Returns ERROR_OPERATION_ABORTED when stopped.
DWORD DriverClientGetEvents(_In_ DRIVER_CLIENT *C, _In_ ULONGLONG After, _In_ DWORD Max,
                            _In_ HANDLE StopEvent, _Outptr_ PUSB_BFF_GET_EVENTS_OUTPUT_V3 *Out);
```

- **handle 以 `FILE_FLAG_OVERLAPPED` 開啟，因此每一個 IOCTL（含 `GetVersion`、`EnumDevices`、`SetPolicy`）都必須傳入自己的 `OVERLAPPED`。** 對 overlapped handle 傳入 NULL 是未定義行為。實作上以單一的 `DriverIoctl` 輔助函式建立事件、發出請求、必要時 `GetOverlappedResult(..., TRUE)`，`ERROR_MORE_DATA` 仍視為有效回傳。如此 policy 推送、`ENUM_DEVICES` 與等待中的 `GET_EVENTS` 可以並行。
- `GetEvents` 以 `WaitForMultipleObjects({io, stopEvent})`，收到停止就 `CancelIoEx` 並**等待完成後才釋放緩衝區**。
- 所有回覆都要驗證長度：`Returned >= HeaderSize + ReturnedCount * EntrySize`，`Max` 上限為 `USB_BFF_MAX_EVENTS_PER_CALL`。
- 連線版本檢查：`ProtocolVersion` 小於 3 時，連線視為失敗（回報 `ERROR_REVISION_MISMATCH` 並依退避重試），不得以固定間隔空轉。
- 連線失敗（`ERROR_FILE_NOT_FOUND`、`ERROR_ACCESS_DENIED`）與中斷（driver 重新載入、**控制裝置隨最後一個 filter 裝置刪除**造成 handle 失效）由上層重連迴圈處理。開機時 service 可能早於第一個 hub filter 裝置啟動，這時的連線失敗是預期行為。

### 6.3 Policy 同步

**來源抽象**（D9）

```c
typedef struct _POLICY_SOURCE
{
    // Returns the current wire blob and its version. The caller frees *Blob.
    DWORD (*Fetch)(_In_ PVOID Ctx, _Outptr_ PVOID *Blob, _Out_ PDWORD Size,
                   _Out_ GUID *PolicyId, _Out_ PULONG Version);
    // Optional: a handle that becomes signaled when the source may have changed.
    HANDLE (*ChangeEvent)(_In_ PVOID Ctx);
    PVOID Ctx;
} POLICY_SOURCE;
```

Sample 提供 `FilePolicySource`：以 `PolicyTextLoadFile` 讀取。wire blob 的長度檢查使用 `FIELD_OFFSET(USB_BFF_POLICY_HEADER_V2, Rules)`，沒有任何規則的 policy 是有效的。

**同步演算法**（`PolicySyncReconcile`，於啟動、policy 檔變更、`EventPump` 每次連上 driver 之後執行）

```text
1. summary = GetPolicy()                      // PolicyId, PolicyVersion, Source, Present
2. src     = Fetch()                          // on failure (missing file, parse error): log, keep the
                                              // installed policy, return success; not retried until the
                                              // source changes
3. if !summary.Present                        -> push src
4. else if src.Id == summary.Id and src.Version == summary.Version
                                              -> same policy (idempotent; this is the LKG case);
                                                 push again (with FORCE) only if LkgPersisted == 0
                                                 AND the driver reports LkgEnabled
5. else if src.Version >  summary.Version     -> push src
6. else if src.Version <  summary.Version     -> log a warning, do NOT force
                                                 (policy rollback requires an explicit Console command)
7. else (same version, different id)          -> log a warning, do NOT push
```

- Service 重新啟動時，driver 通常已經從 LKG 取得同一份 policy，步驟 4 使它不會重複推送，也就不會觸發不必要的 `ReevaluateAll`。
- `EnableLkg = 0` 時 `LkgPersisted` 永遠為 0，這是預期狀態：以 `GET_CAPABILITIES` 的 `LkgEnabled` 判斷，不得因此每次都重推。
- 推送被拒（`ERROR_REVISION_MISMATCH`，輸給較新的 policy）視為步驟 6，不是失敗；其他錯誤由呼叫端以指數退避重試（1、2、4、…、60 秒）。
- 推送成功後比對 `GetPolicy` 的 `LkgPersisted`；為 0（且 LKG 已啟用）時只記錄警告，由下一次 reconcile 以步驟 4 重推，不當場重送。
- 步驟 6、7 的警告以 (PolicyId, Version, 種類) 去重，同一情況只記錄一次，不隨每次 reconcile 重複。
- `PolicySyncReconcile` 以一把 lock 序列化：`EventPump` 重連與檔案監看兩條執行緒都會呼叫它，沒有這把 lock 時，兩者可能同時看到「沒有 policy」而各推送一次。
- 本設計**沒有任何地方讓 kernel 等待 service**（Spec §14）。Service 停止時 driver 持續使用目前的 policy（來源是 `IOCTL` 或 `LKG`）。

**檔案監看（`PolicySyncStart`）是事件驅動，不是輪詢**

```text
open the directory change notification ONCE, before the first read (kept open between runs)
last = stamp(policy file)                     // exists, size, last write time
NeedSync = TRUE
loop:
  if the notification is not open: try to open it (the directory may not exist yet)
  if NeedSync:  SyncOnce()                    // open driver, verify protocol >= 3, reconcile, close
                success -> NeedSync = FALSE, backoff = 1 s
                failure -> log, wait `backoff` (doubling up to ReconnectMaxMs), retry
  wait on {stop event, notification}
        timeout: INFINITE once synced; 5 s polling if no notification could be opened
  on notification: debounce 500 ms (stop aware), FindNextChangeNotification
  now = stamp(policy file); if now != last: last = now, NeedSync = TRUE
```

- **只有 policy 檔自己的變更才會觸發同步：** 目錄監看是以目錄為單位，`events.jsonl` 預設與 `policy.txt` 在同一目錄，每寫一筆事件都會通知。收到通知後比對 policy 檔的存在、大小與最後寫入時間，沒有改變就忽略。
- **通知 handle 只開一次，且早於第一次讀檔：** 重複關閉再開啟會漏掉兩者之間發生的變更；先開啟再讀檔，讀檔期間的變更不會遺失。
- **`FindNextChangeNotification` 在 debounce 之後、讀取檔案戳記之前呼叫**，之後的變更會再次觸發通知。
- 檔案寫到一半時讀到的內容通常是解析錯誤（記錄、不致命）；寫完後的最後一次變更會再次觸發同步，所以最終內容會被套用。
- 同步只在「需要」時才連線 driver；driver 重新載入由 `EventPump` 偵測（`LoadId` 變化），它連上之後的 reconcile 負責把 policy 送進新載入的 driver。

**安全前提：** service 讀取 `policy.txt` 並推給 driver，能寫入該檔的人就能決定 policy（例如封鎖所有裝置）。`%ProgramData%\UsbDeviceControl\` 目錄的 ACL 必須僅授予 SYSTEM 與 Administrators 寫入；service 自己建立目錄時已如此設定，但目錄若先由其他程序建立就不是，由階段 6 的安裝腳本負責設定。

### 6.4 事件讀取

```text
EventPump thread (stream state lives outside the connection loop):
  state: LoadId, HaveLoadId, After            // survives reconnects
  connect loop (backoff to ReconnectMaxMs; reset only after events were read successfully):
    open driver; GetVersion; verify protocol >= 3 (else treat as a failed connection)
    probe  = GetEvents(After = 0, Max = 0)               // LoadId, FirstSequence, NextSequence
    if !HaveLoadId or probe.LoadId != LoadId:            // first connection or driver reloaded
        log the change; LoadId = probe.LoadId; After = FirstSequence > 1 ? FirstSequence - 1 : 0
    else:                                                // same driver load: continue where it stopped
        keep After
    PolicySyncReconcile()                                // so a freshly loaded driver gets its policy
    snapshot = EnumDevices()                             // emitted to the sinks
    loop:
      out = GetEvents(After, 32, WAIT, stopEvent)
      if out.LoadId != LoadId: driver reloaded -> discard out, reset After, new snapshot, continue
      if out.LostCount != 0:   sink->Note("events_lost"), re-run the snapshot
      for each event: sink->Write(event); After = event.Sequence
    on I/O failure: close, back to the connect loop
```

- 第一次連線從 ring 最舊的事件讀起，讓 service 能補上它啟動前發生的事件（含開機時 LKG 載入、`POLICY_ERROR`）。同一個 driver load 內的重新連線從上次的 `After` 繼續，不會重複寫出同一筆事件；仍可能在 service 重新啟動後重複，JSON 內含 `LoadId` 與 `Sequence`，由下游去重。
- 讀不到的缺口不嘗試補齊；以 `ENUM_DEVICES` 快照為準。
- 快照寫入 sink 的方式：一筆 `snapshot` 記錄（`value` 為裝置數），之後每個裝置一筆 `snapshotDevice` 記錄。

**Sink 與格式**

```c
typedef struct _EVENT_SINK
{
    DWORD (*Open)(_In_ PVOID Ctx);
    VOID  (*Write)(_In_ PVOID Ctx, _In_ const GUID *LoadId, _In_ const USB_BFF_EVENT_V3 *Event);
    // Service-generated records: "snapshot" (Value = device count) and "events_lost".
    VOID  (*Note)(_In_ PVOID Ctx, _In_ const GUID *LoadId, _In_ const WCHAR *Type, _In_ ULONGLONG Value);
    // One inventory entry of a snapshot.
    VOID  (*Device)(_In_ PVOID Ctx, _In_ const GUID *LoadId, _In_ const USB_BFF_DEVICE_INFO_V2 *Device);
    VOID  (*Close)(_In_ PVOID Ctx);
    PVOID Ctx;
} EVENT_SINK;
```

內建兩個 sink：JSON Lines 檔案與記憶體 ring（1000 筆，供 `EVENTS_AFTER` 使用，階段 5）。JSON Lines 的規則：

- 字串欄位（尤其 `instanceId` 含反斜線）必須跳脫；格式化一律使用 `_TRUNCATE`，緩衝區不足時截斷而不是終止程式。
- 每筆事件含 `time`（ISO 8601 UTC）、`policyId`、`policyVersion`，以及以名稱表示的 `decision`、`enforcement`、`reason`、`category`。
- 輪替以 `MoveFileEx` 進行，保留 `EventLogKeep` 份；開啟既有檔案時以其實際大小起算。
- 事件記錄目錄由 service 建立時，ACL 僅授予 SYSTEM 與 Administrators（`D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)`）。

JSON 範例：

```json
{"loadId":"...","seq":42,"time":"2026-12-12T08:30:01.123Z","type":"DeviceBlocked","decision":"Block",
 "enforcement":"HwDisabled","reason":"Rule","reasonCode":1,"policyId":"{...}","policyVersion":2,
 "vid":"0781","pid":"5567","instanceId":"USB\\VID_0781&PID_5567\\4C53...","category":"MassStorage"}
```

### 6.5 IPC（`Ipc.c`）

**連線與安全**

- Named pipe：`PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE`、`PIPE_REJECT_REMOTE_CLIENTS`，SDDL 為 `D:P(A;;GA;;;SY)(A;;GA;;;BA)`，與 driver control device 一致；訊息大小上限 128 KB。
- **名稱守衛：** `IpcStart` 以 `FILE_FLAG_FIRST_PIPE_INSTANCE` 建立第一個 overlapped pipe 實例，並交給 worker 接受連線；若名稱已被其他程序佔用則 IPC 不啟動並記錄，不會加入一個由別人控制的 pipe。不可保留無 worker 接受連線的守衛實例，否則 client 可能連上後永遠等不到回應。
- **所有讀寫都使用 overlapped I/O**：pipe 以 `FILE_FLAG_OVERLAPPED` 建立，每次讀寫都帶自己的 `OVERLAPPED`，同時等待完成、IPC 停止事件與 10 秒逾時，取消後等待完成才釋放緩衝區。不得對 overlapped handle 以 NULL 呼叫 `ReadFile`／`WriteFile`。不使用 `FlushFileBuffers`（client 不讀回應會卡住 worker）。
- 標頭與 payload 各是一則訊息（message mode）。驗證時**先檢查 `PayloadSize` 是否超過上限**，再核對 `Size == sizeof(header) + PayloadSize`，避免相加溢位；不信任長度。
- **IPC 使用自己的停止事件**：`IpcStop` 只停止 IPC，不得觸發整個 service 的停止事件，否則 `IpcStart` 中途失敗會使 service 自行結束。
- 工作執行緒池固定 4 條（連線數少，不需動態）。client 在 `CreateNamedPipe` 與 `ConnectNamedPipe` 之間連上時（`ERROR_PIPE_CONNECTED`）視為已連線，不再等待事件。

**命令**

- `GET_STATUS`：回傳 driver 的 policy summary V3。
- `ENUM_DEVICES`：代理 driver 的 `ENUM_DEVICES`（V2）。回覆超過 `USB_BFF_SERVICE_MAX_MESSAGE` 時，截斷為放得下的筆數。
- `EVENTS_AFTER`（long poll）：
  - service 內的事件 ring 保存 pump 收到的事件，**連同 `LoadId`**；`LoadId` 改變（driver 重新載入）時 ring 重設，因為序號只在同一次載入內可比較。回應含 `LoadId`，client 據此重設自己的 `After`。
  - `LostCount` 與 driver 相同語意：`AfterSequence` 與第一筆回傳事件之間的缺口，不是累計值。
  - `TimeoutMs = 0` 表示**不等待**；大於 0 時最長 30 秒。等待以條件變數實作，檢查與睡眠在同一個鎖區段內，所有等待者都會被喚醒；以截止時間而非單次逾時計算。
  - 同時等待中的長輪詢最多 2 個，超過回 `ERROR_BUSY`，避免占滿 worker。
- `POLICY_APPLY`：
  1. 解碼 payload：UTF-16 LE（須有 BOM），否則一律視為 UTF-8（含或不含 BOM），與 `PolicyTextLoadFile` 一致。
  2. 解析（`PolicyTextParse`），失敗則回傳含行號的錯誤。
  3. **版本預檢：** 若 driver 已有 policy，且新 policy 的 Id 與版本不是「完全相同」，而新版本不大於已安裝版本，則在寫檔**之前**拒絕（`ERROR_REVISION_MISMATCH`，訊息指出兩個版本），policy 檔不變。
  4. **原子寫入** `PolicyPath`（暫存檔 + `MoveFileExW(REPLACE_EXISTING | WRITE_THROUGH)`）。IPC 不負責建立目錄（由事件 sink 以受限 ACL 建立）。如此檔案永遠是 service 認定的權威來源，檔案監看者不會與 IPC 互相衝突。
  5. 推送（`PolicySyncReconcileFile`），之後**重新讀取 driver 的 policy summary 確認 `PolicyId` 與版本相符**。reconcile 在拒絕推送時也回報成功，因此不得只看它的回傳值，否則會回報假成功。
  6. driver 不可用時，檔案已存，回傳說明「連上 driver 時才會套用」的錯誤。
- `POLICY_CLEAR`：刪除 `PolicyPath` → `RemovePolicy`（同時刪除 driver 的 LKG）。
- `POLICY_APPLY` 與 `POLICY_CLEAR` 以同一把鎖序列化。

### 6.6 停止與安裝

- `SERVICE_CONTROL_STOP` / `SHUTDOWN`：設定 stop event，各執行緒各自取消等待中的 I/O 並結束。**有限時間的等待（10 秒）只適用於收到停止要求之後**；服務正常運作時，主執行緒以 `WaitForMultipleObjects({stop event, pump thread})` 無限等待，否則服務會在啟動 10 秒後自行停止。逾時則記錄並回報 `SERVICE_STOPPED`，此時不得關閉 pump 仍在使用的 stop event 與設定（設定為檔案範圍的靜態變數）。
- 只有 `SERVICE_RUNNING` 狀態接受 STOP 與 SHUTDOWN 控制碼。
- `console` 模式以 `SetConsoleCtrlHandler` 在 `CTRL_C_EVENT` 時設定 stop event，並同樣啟動 IPC（失敗只記錄），讓除錯時 Console 工具仍可經 service 運作。
- 安裝服務時，二進位路徑必須加引號（含空白的未加引號路徑是安全問題）。
- 啟動類型：自動、延遲啟動無關緊要（driver 已有 LKG）。以 `sc.exe failure` 設定失敗後重新啟動。
- `scripts/install-service.ps1`、`uninstall-service.ps1`：呼叫 `UsbDeviceControlService.exe install|uninstall`，並建立 `%ProgramData%\UsbDeviceControl\` 目錄，ACL 僅 SYSTEM 與 Administrators 可寫入。

## 7. Console 變更（`main.c`）

| 命令 | 行為 |
|---|---|
| `UsbDeviceControlConsole [-v] [-w]` | 經 service 的 `ENUM_DEVICES`；service 不可用時印出明確錯誤並提示 `--direct` |
| `... policy set <file> [force]` | 經 service 的 `POLICY_APPLY`（`force` 僅在直連模式有效，service 模式回報不支援，避免繞過同步規則） |
| `... policy clear` | `POLICY_CLEAR` |
| `... policy show` | 顯示 V3 summary（請求時需送出 `{8, V3}`）：來源（`ioctl`/`lkg`）、LKG 是否存在與是否已持久化、最後狀態。**沒有 policy 時也要印出 LKG 欄位**，因為這正是診斷損毀 LKG 時最需要的資訊 |
| `... events [-f] [--after N]` | 一次列出事件（`TimeoutMs = 0`，不等待）；`-f` 預設從「現在」開始，以 `EVENTS_AFTER` 長輪詢（每次最長 30 秒）持續追蹤；`--after N` 從指定序號之後開始 |
| `... --direct <上述任一>` | 維持 M2 的行為，直接開啟 driver（含新增的 `events` 與 V3 `policy show`），保留供 bring-up |

`Signature()` 與 `-w` 邏輯維持。`LoadPolicyFile` 等程式碼改為呼叫 `shared/PolicyText`；Console 內不得保留任何重複的解析函式。

經 service 時的額外規則：

- **驗證 service 的回應再使用：** `HeaderSize`、`Version`、`EntrySize` 必須相符，`ReturnedCount * EntrySize` 不得超過實際收到的長度；錯誤訊息文字在列印前要確保以 NUL 結尾。
- **`policy show` 檢查 V3 結構的大小：** driver 把 `V2.Size` 設為整個 V3 結構的大小，因此檢查的是 `sizeof(USB_BFF_POLICY_SUMMARY_V3)`，不是 `sizeof(V2)`。
- **`events` 追蹤 `LoadId`：** 回應中的 `LoadId` 改變表示 driver 已重新載入，Console 印出訊息並把 `After` 重設為 0。`LostCount` 非 0 時警告並建議重新列舉。
- 連線 pipe 時指定 `SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION`，避免連到假伺服器時被它模擬 client 的身分。

## 8. 實作順序

| 階段 | 內容 | 驗收 |
|---|---|---|
| 1 | Protocol V3；`Policy.c` 拆分；`Event.c`；狀態轉換 helper；`GET_EVENTS`；Console `--direct events` | 插拔隨身碟可看到 `Added/Started/Allowed/Removed`；被封鎖的裝置事件序列為 `Added → Blocked`；反覆 `SET_POLICY` 不產生重複事件；灌入 300 筆事件後 `LostCount` 正確（44）；`events -f` 在無事件時等待、收到事件後返回 |
| 2 | `PolicyStore.c`；`EnableLkg`；V3 summary；`REMOVE_POLICY` 刪 LKG | 重新開機後第一個插入的裝置即被 policy 管制（無 no-policy window）；壞 LKG 不影響開機並出現 `POLICY_ERROR`；`SET_POLICY` 後立即強制重開機，LKG 仍存在 |
| 2.5 | 控制裝置生命週期（D10）：`UsbBffControlInitialize`／`Acquire`／`Release`、filter 裝置的 cleanup、`UsbBffEventShutdown`（含 purge）、`UsbBffControlStopping`、`UsbBffControlGoneEvent` 與有限等待 | 無 client、service 單獨運作、Console `events -f` 單獨運作、Console `-w` 單獨運作，各種情況下 `pnputil /delete-driver ... /uninstall /force` 後都出現 `UsbBffEvtControlCleanup`、`UsbBffEvtControlDestroy` 與 `UsbBffEvtDriverUnload`，且沒有 `driver unload is deferred` 警告；client 分別收到 995（`ERROR_OPERATION_ABORTED`）或 1617（`ERROR_DEVICE_REMOVED`）後結束或重連；重新安裝後 `LoadId` 改變；Driver Verifier 下無洩漏 |
| 3 | `PolicyText` 抽出；Service 骨架；`DriverClient`；`EventPump`、JSONL sink | Service 運作超過 1 分鐘仍為 `RUNNING`；有等待中的 `GET_EVENTS` 時 `sc stop` 數秒內停止；driver 重新載入後自動重連、`LoadId` 變化被偵測並重新輸出快照；重連到同一個 driver load 不產生重複 `seq`；`events.jsonl` 可被標準 JSON 解析器讀取 |
| 4 | `PolicySync`；檔案監看；步驟 4～7 的版本規則 | 編輯 `policy.txt` 後數秒內生效；service 重啟不重複推送、不產生新的 `POLICY_CHANGED`；版本調低只記錄一次警告；只寫 `events.jsonl` 不觸發 policy 重新讀取；沒有任何規則的 policy 可成功推送；`EnableLkg = 0` 時不會每次 reconcile 都重推 |
| 5 | IPC；Console 改走 service | 無 admin 的使用者連不上 pipe；service 啟動後第一個 IPC client 立即連線可正常收發；`POLICY_APPLY` 錯誤訊息含行號；無 BOM 的 UTF-8 policy 可成功套用；版本不夠新時被拒絕且 `policy.txt` 不變；兩個 `events -f` 同時收到事件、第三個得到忙碌錯誤；driver 重新載入後 `events -f` 印出重載訊息並繼續；service 停止時閒置連線與等待中的長輪詢數秒內結束；預先佔用 pipe 名稱時 IPC 不啟動 |
| 6 | 文件（Spec §15.2、§19、§20 更新）、安裝腳本、測試矩陣 | 見 §9 |

## 9. 測試矩陣與風險

**測試**

- **LKG：** 設定 Block 儲存 → 重新開機 → 在 service 啟動前插入隨身碟，確認被封鎖。LKG 位元翻轉、截斷、`PolicySize` 過大、CRC 錯誤、magic 錯誤，各一次，開機皆正常。`EnableLkg = 0`、`EnableEnforcement = 0`。`REMOVE_POLICY` 後重新開機無 policy。
- **持久化競態：** 兩個執行緒同時 `SET_POLICY`（不同版本），結果與 LKG 必須一致；持久化期間 `REMOVE_POLICY`。
- **事件：** 256 筆溢位與 `LostCount`；多個讀取者；等待中的 request 被取消、handle 關閉；DISPATCH_LEVEL 路徑（cycle port 完成）在 Driver Verifier 下無警告；composite 的 `FailCallback` 路徑與快取命中路徑各自的事件序列。
- **控制裝置生命週期（D10）：** 以 `pnputil /delete-driver <oemNN.inf> /uninstall /force` 移除所有 hub filter 裝置（不要停用主控制器，見 §4.5），依序測：無 client；只有 service；只有 Console `--direct events -f`；只有 Console `-w`；service 與 Console 同時運作。每種情況確認控制裝置被刪除、driver 卸載（`UsbBffEvtDriverUnload`）、client 的錯誤碼正確；重新安裝後控制裝置重新建立、service 自動重連並偵測到 `LoadId` 變化；反覆安裝與卸載；卸載同時反覆 `policy set`；卸載前後 `policy show` 確認 LKG 仍在。`sc stop UsbBffClient` 在 filter 裝置存在時回傳 1052 屬預期，不列為失敗。
- **Service：** 停止時有等待中的 `GET_EVENTS`；driver 在 service 運作中被重新載入；policy 檔寫到一半被讀取；版本倒退、同版本不同 Id（警告只記錄一次）；沒有任何規則的 policy；policy 檔不存在或內容無效時不影響已安裝的 policy；`EnableLkg = 0` 下不重複推送；`EventPump` 重連與檔案變更同時發生時只推送一次；JSON 日誌輪替；非 Administrators 開啟 pipe 與開啟 driver 皆被拒絕。**IPC：** 超過上限的 `PayloadSize`（含會使 `Size` 溢位的值）、標頭與 payload 長度不符、client 連上後不送資料（逾時後釋放 worker）、client 不讀回應、同時多個長輪詢、`TimeoutMs = 0` 不等待、driver 重新載入時的 `LoadId` 與 ring 重設、`POLICY_APPLY` 與檔案監看同時觸發只推送一次、`POLICY_APPLY` 與 `POLICY_CLEAR` 並行。
- 全程 Driver Verifier，xHCI 環境（沿用 M1 §9 的限制）。

**待驗證（接續 S20）**

| 編號 | 要驗證的事 |
|---|---|
| S21 | manual queue 中等待的 `GET_EVENTS`，在 file handle 關閉時是否自動取消，是否需要 `EvtFileCleanup` |
| S22 | `DriverEntry` 時 `WdfDriverOpenParametersRegistryKey` 以寫入權限開啟、`WdfRegistryQueryValue` 查詢 64 KB 值（確認「緩衝區太小」實際回傳的狀態碼），以及開機早期 `ExUuidCreate` 皆可用 |
| S23 | `ZwFlushKey` 的延遲與強制重新開機後 LKG 是否存在（持久性） |
| S24 | 從 cycle-port 完成例程（可能 DISPATCH_LEVEL）發佈事件的安全性，Driver Verifier 與 IRQL 檢查下 |
| S25 | `BffDispatchAny` 對第二個 queue 與 file object 設定是否有影響（延續 `Control.c` 的 BFF coupling 風險） |
| S26 | 控制裝置的建立與刪除。**已實測：** (a) 最後一個 filter 裝置的 cleanup 後 driver 可卸載（無 client 時成立）；(b) 刪除時等待中的 `GET_EVENTS` **不會**被框架取消，client 因此持有 handle、driver 不卸載，需由 `UsbBffEventShutdown` 主動 purge；以輪詢使用控制裝置的 client 需要 `UsbBffControlStopping` 旗標才會關閉 handle；purge、旗標與 3 秒有限等待套用後，上述各種 client 情況下 driver 都會卸載；(c) `sc stop` 在 filter 裝置存在時回傳 1052（預期）。**待驗證：** (d) 以 filter 裝置為界的重建是否因同名裝置尚未釋放而失敗；(e) KMDF 對控制裝置與其子物件（work item、wait queue）的清理順序，`UsbBffEventShutdown` 在各種順序下是否都安全；(f) `EvtDestroyCallback` 是否發生在 device object 真正銷毀之後（影響有限等待的可靠度） |

**風險**

1. LKG 與 policy 的防竄改不在 sample 範圍，廠商需自行簽章或加密。
2. Ring 在高頻插拔時會溢位；以 `LostCount` 與快照重建來處理，而非加大 ring。
3. LKG 讓錯誤的 policy 跨重新開機持續存在；安全閥與受保護裝置規則是最後防線。
4. Service 的檔案監看與 IPC 寫入共用同一個檔案，已以原子替換與 debounce 處理，仍需實測。
5. 解除封鎖仍需重新插入（M2 的限制不變），Service 不應假裝能自動恢復。
6. 控制裝置只在 filter 裝置存在時才存在：開機初期 service 可能連不上（以退避重試處理，最長 60 秒），且 driver 重新載入期間管理介面短暫消失。這是 D10 的代價，換取 driver 可卸載。
7. 控制裝置重建時若舊物件仍被 handle 持有，新建立會因名稱衝突失敗；目前只記錄並於下一個 filter 裝置加入時重試。service 與 Console 在失敗（995 或 1617）後會關閉 handle，通常不會卡住。
8. 移除最後一個 filter 裝置時，`UsbBffControlDeviceRelease` 會在 PnP 流程中最多等待 3 秒。client 正常回應時等待很短；若有程式持有 handle 且不回應，等滿 3 秒後 driver 會暫時殘留（沒有裝置、不會重新執行 `DriverEntry`、`LoadId` 不變），直到該程式關閉 handle。
9. Policy 檔的寫入權限等同於 policy 的決定權：目錄 ACL 若被放寬，一般使用者就能注入 policy。service 不驗證檔案簽章（廠商責任，見風險 1）。
