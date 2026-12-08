# BFF USB Device Control Integration Sample

## 1. Purpose

`BFF USB Device Control Integration Sample` 是一個以 **Bus Filter Framework (BFF)** 為核心的 USB Bus Filter Client Driver 參考實作。

此 sample 的目的不是建立一個完整的 DLP 產品，而是示範：

> **DLP Vendor 如何利用 BFF 建立自己的 USB Device Control / Enforcement Driver，而不需要自行實作 Bus Filter 所需的通用 PnP、BusRelations、Child Device Lifecycle、Filter Device Object 與 RemoveLock infrastructure。**

Sample 應模擬一個現有 Enterprise DLP Product 的整合方式，讓第三方廠商可以直接將 sample 中的 USB-specific 部分替換成自己的產品邏輯。

---

# 2. Product Positioning and Architecture

## 2.1 Product Positioning

BFF 與 Sample 的責任必須明確分離：

> **BFF provides the bus-filter infrastructure. The DLP product owns device policy and enforcement semantics.**

BFF 是位於 vendor-specific USB device-control logic 與 Windows USB/PnP 之間的 **bus-filter infrastructure layer**。

完整整合架構如下：

```mermaid
flowchart TD
    A["Enterprise DLP / Device Control Product"]
    B["Policy Engine"]
    C["DLP Agent / Management Service"]
    D["USB BFF Client Driver"]
    E["BFF"]
    F["Windows USB / PnP"]

    A --> B
    B --> C
    C --> D
    D --> E
    E --> F

    D --> G["USB Identity"]
    D --> H["USB Classification"]
    D --> I["Policy Cache"]
    D --> J["Enforcement"]
    D --> K["Event Reporting"]

    E --> L["BusRelations"]
    E --> M["Child Lifecycle"]
    E --> N["Filter Device Objects"]
    E --> O["PnP Infrastructure"]
    E --> P["RemoveLock / Lifetime"]
```

BFF 負責：

- BusRelations interception
- Child PDO discovery
- Child lifecycle
- Filter Device Object creation and attachment
- PnP forwarding
- RemoveLock / lifetime infrastructure
- Generic bus-filter cleanup

USB BFF Client 負責：

- USB identity
- USB descriptor interpretation
- USB classification
- Policy cache
- Policy decision
- USB-specific enforcement
- Event reporting
- User-mode communication

DLP Product 負責：

- Enterprise policy
- Policy management
- User / Group policy
- Management UI
- Cloud / management server integration
- Product-specific enforcement semantics

---

## 2.2 BFF Scope

BFF 不應定義：

- DLP Policy Model
- Enterprise Policy
- User / Group Policy
- Cloud Policy
- File Inspection
- SCSI Content Inspection
- Data Classification
- DLP UI
- USB-specific policy semantics

例如 BFF 不應新增：

```text
BffBlockUsbDevice()
BffGetUsbDescriptor()
BffSetUsbPolicy()
BffIsMassStorage()
```

這些能力均屬於 USB Client。

---

## 2.3 Generic IRP Dispatch Boundary

BFF 也不應成為 generic IRP dispatch framework。

例如不需要新增：

```text
IRP_MJ_DEVICE_CONTROL callback
IRP_MJ_INTERNAL_DEVICE_CONTROL callback
IRP_MJ_READ callback
IRP_MJ_WRITE callback
```

這些 I/O path 原則上應由適當的 function/class filter 處理。

BFF 的核心仍然是：

- BusRelations
- Child Device
- PnP
- Bus-level lifecycle
- Bus-specific client enforcement

---

## 2.4 Commercial Message

Sample 的核心商業訊息應保持簡單：

> **Build your USB device-control driver without rebuilding the bus-filter infrastructure.**

以及：

> **BFF does not define your DLP policy. BFF provides the infrastructure required to implement your bus-filter enforcement point.**

Sample 的目的不是證明 BFF 可以取代 DLP product，而是讓 DLP Vendor 看到：

```text
Without BFF:

USB Device Control Vendor
    │
    ├── BusRelations
    ├── Child tracking
    ├── Filter DO creation
    ├── Attach / Detach
    ├── PnP forwarding
    ├── RemoveLock
    ├── Cleanup
    ├── Device lifecycle
    │
    ├── USB Identity
    ├── Classification
    └── Policy / Enforcement
```

使用 BFF 後：

```text
USB BFF Client
    │
    ├── USB Identity
    ├── Classification
    ├── Policy
    └── Enforcement
             │
             ▼
            BFF
             │
    ├── BusRelations
    ├── Child lifecycle
    ├── Filter DO
    ├── PnP infrastructure
    ├── RemoveLock
    └── Cleanup
```

因此 BFF 的價值在於：

> **BFF provides reusable bus-filter infrastructure so the vendor can concentrate on product-specific enforcement.**

---

# 3. Licensing Model and Boundary

## 3.1 BFF License

BFF 採：

- GPLv3
- Commercial License

即採 **dual licensing** 模式：

```text
BFF
├── GPLv3
└── Commercial License
```

Commercial DLP Vendor 可以取得 commercial license，將 BFF static library 整合至 proprietary driver。

---

## 3.2 Sample License

Sample 本身採：

**MIT License**

Sample license 不授予 BFF 的任何額外授權。

README 應明確說明：

```text
This sample is provided under the MIT License.

The Bus Filter Framework (BFF) is licensed separately
under the GPLv3 or a commercial license.

The sample license does not grant any additional rights
to the BFF library.
```

---

## 3.3 Licensing Boundary

完整 licensing boundary：

```text
┌─────────────────────────────────────────────┐
│             DLP Vendor Product              │
│                                             │
│       Proprietary Policy / Management       │
│       Proprietary Enforcement Logic         │
│                    │                        │
│                    ▼                        │
│          USB BFF Client Driver              │
│               MIT Sample Code               │
│                    │                        │
│                    ▼                        │
│                BFF static lib               │
│          GPLv3 / Commercial License         │
│                    │                        │
│                    ▼                        │
│              Windows USB/PnP                │
└─────────────────────────────────────────────┘
```

這個 boundary 同時提供：

1. BFF 的開源 GPLv3 路線
2. BFF 的 commercial licensing path
3. Sample 的低進入門檻
4. DLP Vendor 對 proprietary product 的整合空間

Sample 的 MIT License 不應被理解為 BFF 的 commercial license。

---

# 4. Design Principles

Sample 必須遵循以下原則。

## 4.1 BFF 保持 Bus-Neutral

BFF 不加入 USB-specific policy API。

USB-specific functionality 全部留在 client。

---

## 4.2 DLP Policy 不進入 BFF

Policy engine 可以決定：

```text
Allow
Block
Audit
```

但 BFF 不知道這些 policy 的意義。

BFF 只提供 enforcement 所需的 generic infrastructure。

---

## 4.3 BFF 不成為 Generic IRP Framework

BFF 不提供 generic major-function callback framework。

Function-level I/O filtering 應由適當的 function/class filter 處理。

---

# 5. Repository Layout

建議 repository：

```text
bff-usb-device-control-sample/
│
├── driver/
│   └── UsbBffClient/
│       ├── Driver.c
│       ├── Device.c
│       ├── Pnp.c
│       ├── UsbIdentity.c
│       ├── UsbClassification.c
│       ├── Policy.c
│       ├── Enforcement.c
│       ├── Event.c
│       ├── Control.c
│       └── UsbBffClient.h
│
├── service/
│   └── UsbDeviceControlService/
│
├── app/
│   └── UsbDeviceControlConsole/
│
├── shared/
│   └── UsbBffProtocol.h
│
├── docs/
│   ├── Architecture.md
│   ├── Integration.md
│   ├── Enforcement.md
│   └── Licensing.md
│
├── scripts/
│
└── README.md
```

BFF 建議以 Git submodule 的方式加入。

---

# 6. Driver Architecture

USB Client Driver 應使用 BFF：

```text
WdfDriverCreate()
       │
       ▼
BffSetInitializationData()
       │
       ▼
BffInitialize()
       │
       ▼
BffAllocateContext()
       │
       ▼
BffPreprocessQueryBusRelations()
       │
       ▼
Windows PnP
```

BFF 負責建立及管理 child filter device。

USB Client 負責 USB-specific processing。

---

# 7. Responsibility Boundary

| Function | BFF | USB Client |
|---|:---:|:---:|
| BusRelations interception | ✓ | |
| Detect child PDO | ✓ | |
| Duplicate child tracking | ✓ | |
| Child filter DO creation | ✓ | |
| Child DO attachment | ✓ | |
| Child lifecycle | ✓ | |
| PnP forwarding | ✓ | |
| RemoveLock infrastructure | ✓ | |
| Parent/child relationship | ✓ | |
| USB identity | | ✓ |
| USB descriptor interpretation | | ✓ |
| USB class/subclass/protocol classification | | ✓ |
| Device policy | | ✓ |
| Policy cache | | ✓ |
| Allow/Block/Audit decision | | ✓ |
| Enforcement | | ✓ |
| Event reporting | | ✓ |
| User-mode communication | | ✓ |
| DLP management | | ✓ |

---

# 8. BFF Integration

Client 使用：

```c
BffSetInitializationData();
BffInitialize();
BffAllocateContext();
BffPreprocessQueryBusRelations();
```

並註冊：

```c
BFF_DEVICE_ADD
BFF_DEVICE_REMOVE
BFF_DISPATCH_PNP
```

---

# 9. Child Device Management

當 BFF 發現新的 child PDO：

```text
BusRelations
     │
     ▼
BFF discovers PDO
     │
     ▼
BFF creates child filter DO
     │
     ▼
BFF_DEVICE_ADD
     │
     ▼
USB Client
     │
     ├── Create device context
     ├── Identify USB device
     ├── Classify device
     └── Evaluate cached policy
```

`BFF_DEVICE_ADD` 是 client 建立自己的 device inventory 的主要入口。

Client 可以：

```c
WdfObjectAllocateContext(
    BffDevice,
    ...
);
```

建立自己的 context。

例如：

```c
typedef struct _USB_DEVICE_CONTEXT {
    BFFDEVICE               BffDevice;

    PDEVICE_OBJECT          PhysicalDeviceObject;

    USB_DEVICE_IDENTITY     Identity;
    USB_DEVICE_CLASS        Classification;

    USB_DEVICE_POLICY       Policy;

    USB_DEVICE_STATE        State;

    LIST_ENTRY              ListEntry;

} USB_DEVICE_CONTEXT, *PUSB_DEVICE_CONTEXT;
```

BFF 不需要另外提供：

```text
BffEnumerateChildren()
BffGetChildContext()
BffCreateChildContext()
```

因為 client 可以透過 `BFF_DEVICE_ADD` / `BFF_DEVICE_REMOVE` 維護自己的 child list。

---

# 10. USB Device Identity

Sample 不應只使用 VID/PID。

Identity 至少應考慮：

```text
VID
PID
bcdDevice
Manufacturer String
Product String
Serial Number
USB Device Class
USB Interface Class
USB Interface Subclass
USB Interface Protocol
Device Instance ID
Container ID
Parent / Port Topology
```

Identity 建議分成三個概念。

## 10.1 Device Identity

識別「這是什麼裝置」。

例如：

```text
VID/PID
Serial Number
Device Instance ID
Container ID
```

## 10.2 Connection Identity

識別「它從哪裡連接」。

例如：

```text
USB Root Hub
Hub Path
Port
Topology
```

## 10.3 Classification Identity

識別「它屬於什麼類型」。

例如：

```text
Mass Storage
HID
Audio
Network
Vendor Specific
Composite
```

這三者不應混為單一 identity。

---

# 11. USB Classification

Sample 應提供基本 USB classification。

至少示範：

```text
Mass Storage
HID
Audio
Network
Composite
Other
Unknown
```

對 Composite Device，應能辨識其 interface-level class information。

但第一階段的 enforcement 建議以：

> **Whole-device policy**

為主。

---

# 12. Composite Device Scope

第一階段：

```text
Composite USB Device
        │
        └── Policy
             ├── Allow
             ├── Block
             └── Audit
```

即整個 Composite Device 做 enforcement。

例如：

```text
USB Composite Device
├── HID Interface
└── Mass Storage Interface
```

第一階段可以：

```text
Allow entire device
```

或：

```text
Block entire device
```

## 12.1 Advanced Scenario

後續可以展示：

```text
Composite Device
├── HID      → Allow
└── Storage  → Block
```

但這不是第一版 sample 的必要功能。

因為 selective interface/function enforcement 涉及：

- USBCCGP
- Function PDO
- Interface-level device stack
- 適當的 filter attachment point

不能將其簡化成：

> 「只要在 USBHUB 上面的 Bus Filter 改 BusRelations 就可以阻擋 Mass Storage interface。」

這應列為 Advanced Integration Scenario。

## 12.2 Identity Availability and First-Insert Limitation

啟動前封鎖發生在 `IRP_MN_QUERY_CAPABILITIES`，此時 usbccgp 尚未載入，client 拿不到 composite 裝置的 descriptor，也就沒有 interface-level 資料。Sample 以下列方式處理：

- **Identity cache：** 以「instance id + VID/PID/bcdDevice」為鍵，保存 `USBC_START_DEVICE_CALLBACK` 取得的 interface classification（最多 64 筆，LRU）。
- **第一次插入（cache miss）：** interface 資料未知，該 composite 裝置視為 protected（見 §15），除非規則明確帶 `OVERRIDE_PROTECTED` 且只以 VID/PID/serial/container 比對，否則放行。
- **callback 階段：** 取得 descriptor 後寫入 cache 並重新評估。若結果為已強制的 Block，依 `CompositeBlockAction` 處理：`FailCallback`（預設）使 callback 回傳失敗，或 `Revoke` 走 §18 的撤銷流程。
- **`FailCallback` 的限制：** 這是未文件化行為。實測 PnP 會移除整個 composite 裝置，Device Manager 顯示代碼 10 且**可見**。同一裝置再次插入時 cache 命中，改在 `QUERY_CAPABILITIES` 被封鎖（代碼 29，預設隱藏）。
- **Callback 的回傳值：** 只有「已強制的 Block 且 `CompositeBlockAction = FailCallback`」時才回傳失敗；其他所有路徑一律回傳 `STATUS_SUCCESS`，不得以失敗狀態表示「不處理」。

因此 composite 的 interface-level 規則在第一次插入時無法保證生效，這是已知限制，不是 BFF 的限制。

---

# 13. Policy Model

Sample 初期提供：

```c
typedef enum _USB_DEVICE_CONTROL_MODE {
    UsbDeviceControlAuditOnly,
    UsbDeviceControlEnforce
} USB_DEVICE_CONTROL_MODE;
```

Policy decision：

```text
Allow
Audit
Block
```

Policy 必須包含：

```text
Policy ID
Policy Version
Decision
Reason
Effective Time
Fallback Behavior
```

例如：

```text
PolicyId  = GUID
Decision  = Block
Reason    = UnknownMassStorage
Version   = 42
```

---

# 14. Policy Architecture

Policy engine 不應在 device insertion 時由 kernel 同步詢問 user mode。

錯誤架構：

```text
USB insertion
      │
      ▼
Kernel Driver
      │
      ▼
Send IOCTL to Service
      │
      ▼
Wait for Policy
      │
      ▼
Allow / Block
```

這會使 enforcement path 依賴 user mode。

正確架構：

```mermaid
flowchart LR
    A["Policy Engine"] --> B["DLP Service"]
    B --> C["Kernel Policy Cache"]
    C --> D["USB BFF Client"]
    D --> E["Local Policy Match"]
    E --> F["Allow / Block / Audit"]
```

User mode 是：

> **Policy Authority**

Kernel 是：

> **Enforcement Point**

---

# 15. Cached Policy

Kernel 必須保存有效 policy。

因此即使：

```text
DLP Service stopped
Network unavailable
Management server unavailable
```

driver 仍然可以依照：

```text
Last Known Good Policy
```

進行 enforcement。

這個 fail-safe / fail-open / fail-closed 行為屬於 **sample/DLP architecture**，不是 BFF feature。

## 15.1 Sample Defaults (M2)

- **預設 fail-open。** 沒有 policy 時，決定為 Allow（Reason = `NoPolicy`）。Registry 值 `NoPolicyDecision` 可設為 Allow（1，預設）或 Audit（2）。Sample 不提供「沒有 policy 就全擋」的設定。
- **Protected devices 不可被封鎖**，除非規則明確帶 `OVERRIDE_PROTECTED`：
  - hub；
  - 所有 interface 都只屬於 HID 的裝置（鍵盤、滑鼠）；
  - identity 不完整的 composite（見 §12.2）；
  - 沒有分類資訊來源（hub config info 或 descriptors）的裝置；
  - 沒有任何 identity 來源的 PDO（例如 delete-pending 的殘留 PDO）。

  `DefaultDecision` 與 `IdentityUnavailableDecision` 產生的 Block **永遠不能**覆寫保護。
- **Audit-only 模式**永不執行任何封鎖或撤銷，只記錄「若為 Enforce 會怎麼做」。
- **全域安全閥** `EnableEnforcement`（registry，預設 1）：設為 0 時，不論 policy 內容一律不封鎖、不撤銷。它只對**之後的查詢**生效；已被封鎖的裝置需要重新插入才會恢復。
- 封鎖後的裝置預設在 Device Manager 隱藏（`NoDisplayInUI`），誤封鎖不易察覺，診斷以 `ENUM_DEVICES` 與「顯示隱藏的裝置」為準。上述保護機制因此是必要的。

## 15.2 No-Policy Window (M2 Limitation)

M2 的 policy cache 只存在記憶體，**不持久化**。重新開機（或 driver 重新載入）之後，在 user mode 重新送入 policy 之前，所有裝置依 `NoPolicyDecision`（預設 Allow）放行：此期間插入或已存在的裝置會被啟動，policy 送入後才進入 §18 的撤銷流程。

此時間窗由 M3 的 Last-Known-Good 持久化消除。在那之前，文件與 README 必須明確標示這項限制。

---

# 16. Device Lifecycle

Sample 不應只有 ADD / REMOVE 概念。

建議使用：

```mermaid
stateDiagram-v2
    [*] --> Discovered
    Discovered --> IdentityPending
    IdentityPending --> IdentityReady
    IdentityReady --> PolicyPending
    PolicyPending --> Allowed
    PolicyPending --> Blocked
    PolicyPending --> Audit
    Allowed --> Started
    Audit --> Started
    Started --> PolicyRevoked
    PolicyRevoked --> Removed
    Blocked --> Removed
    Started --> Removed
    Removed --> [*]
```

這可以清楚區分：

## Start-time blocking

```text
Device discovered
    ↓
Policy = Block
    ↓
IRP_MN_QUERY_CAPABILITIES
    ↓
HardwareDisabled + NoDisplayInUI
    ↓
Device never starts
```

Start-time blocking 由 client 在 `IRP_MN_QUERY_CAPABILITIES` 的回應中設定 `HardwareDisabled`（及可選的 `NoDisplayInUI`）達成。PnP 不會啟動該裝置，function driver 不會載入，裝置在 Device Manager 顯示為代碼 29。`BFF_DEVICE_ADD` 一律回傳成功，不以失敗狀態遮蔽 PDO，因為 PnP 擁有裝置的生命週期。

## Post-start revocation

預設流程（`RevokeMode = CyclePort`）：

```text
Device already running
    ↓
Policy changed (SET_POLICY / REMOVE_POLICY)
    ↓
Client re-evaluates and acquires a RemoveLock reference
    ↓
IOCTL_INTERNAL_USB_CYCLE_PORT (asynchronous)
    ↓
Hub re-enumerates the device with a new PDO
    ↓
IRP_MN_QUERY_CAPABILITIES
    ↓
HardwareDisabled + NoDisplayInUI
    ↓
Device never starts again
```

此流程的特性：

- 撤銷是**強制**的，等同於實體拔除；使用中的磁碟可能遺失資料，是否接受由產品決定。
- 撤銷是**非同步**的；`SET_POLICY` 的完成狀態只代表 policy 已安裝，結果須由 inventory 觀察。
- **解除封鎖需要重新插入裝置**（`RestartRequired`）。已被 PnP 移除的 PDO 無法再被 hub 重新列舉。

可選模式（`RevokeMode = Disable` 或 `Failed`，S9、S12 已驗證）：

```text
Policy changed
    ↓
IoInvalidateDeviceState()
    ↓
IRP_MN_QUERY_PNP_DEVICE_STATE
    ↓
PNP_DEVICE_DISABLED (or PNP_DEVICE_FAILED)
    ↓
PnP Manager (may be vetoed by open handles)
```

S9、S12 已在測試環境驗證：PnP 查詢會到達 handler，`Information` 依 `PNP_DEVICE_STATE` flags 解讀，`STATUS_NOT_SUPPORTED` 以沒有既有 flags 處理；`Disable` / `Failed` 的撤銷路徑亦已實測。Device Manager 呈現代碼 29；開啟中的 handle 可能否決 `Disable`。

Sample 應示範這兩種 enforcement path。

---

# 17. PnP Enforcement

Client 可以透過 BFF 提供的 PnP callback infrastructure 進行 USB-specific policy enforcement。

例如：

```text
BFF_DISPATCH_PNP
        │
        ▼
USB Client
        │
        ├── Evaluate PnP operation
        ├── Check device policy
        └── Perform USB-specific action
```

BFF 負責 generic PnP forwarding。

Client 負責：

> **USB-specific enforcement semantics**

---

# 18. Post-Start Revocation

Sample 必須示範：

```text
Running Device
      │
      ▼
Policy changed
      │
      ▼
Client re-evaluates, acquires RemoveLock
      │
      ▼
IOCTL_INTERNAL_USB_CYCLE_PORT (asynchronous)
      │
      ▼
Hub re-enumerates the device with a new PDO
      │
      ▼
IRP_MN_QUERY_CAPABILITIES
      │
      ▼
HardwareDisabled + NoDisplayInUI
      │
      ▼
PnP Manager never starts the device
```

說明：

- 撤銷是強制且非同步的，相當於拔除後重新插入。
- 解除封鎖需要實體重新插入裝置（`RestartRequired`）。
- 非同步的 `IOCTL_INTERNAL_USB_CYCLE_PORT` 以 BFF RemoveLock 保護，是 §26 RemoveLock 的實際示範情境。
- 可選模式 `Disable` / `Failed` 使用 `IoInvalidateDeviceState()` 與 `PNP_DEVICE_DISABLED` / `PNP_DEVICE_FAILED`（S9、S12 已在測試環境驗證）；開啟中的 handle 可能否決 `Disable`，Device Manager 呈現代碼 29。

這是展示 enterprise device-control 所需能力的重要 demo。

---

# 19. Event Reporting

Kernel → User Mode 應是獨立的 interface。

例如：

```text
USB Device Added
USB Device Removed
USB Device Started
USB Device Blocked
USB Device Allowed
USB Policy Changed
USB Policy Revoked
USB Policy Error
```

Event 應包含：

```text
Timestamp
Event Type
Device Identity
Classification
Policy ID
Decision
Reason
```

例如：

```text
Event:
    Device = USB Mass Storage
    Decision = Block
    Reason = UnknownMassStorage
    PolicyId = {GUID}
```

---

# 20. Control Interface

User mode → Driver 使用 client-specific IOCTL。

例如：

```c
IOCTL_USB_BFF_GET_VERSION
IOCTL_USB_BFF_GET_CAPABILITIES
IOCTL_USB_BFF_ENUM_DEVICES
IOCTL_USB_BFF_GET_DEVICE_INFO
IOCTL_USB_BFF_SET_POLICY
IOCTL_USB_BFF_REMOVE_POLICY
IOCTL_USB_BFF_GET_EVENTS
```

這些 IOCTL 屬於 **USB BFF Client**，不是 BFF API。

M2 實際使用的函式碼（`FILE_DEVICE_UNKNOWN`、`METHOD_BUFFERED`）：

| IOCTL | 函式碼 | 存取 | 狀態 |
|---|---|---|---|
| `GET_VERSION` | 0x800 | READ | M1 |
| `GET_CAPABILITIES` | 0x801 | READ | M2 |
| `ENUM_DEVICES`（V1 / V2） | 0x802 | READ | M1 / M2 |
| `GET_DEVICE_INFO` | 0x803 | READ | 保留 |
| `SET_POLICY` | 0x804 | WRITE | M2 |
| `REMOVE_POLICY` | 0x805 | WRITE | M2 |
| `GET_EVENTS` | 0x806 | READ | 保留（M3） |
| `GET_POLICY`（摘要） | 0x807 | READ | M2 |

`SET_POLICY` / `REMOVE_POLICY` 為最小形式，提前於 M2 實作以便測試；Service、事件佇列與 policy 同步仍屬 M3。

---

# 21. IOCTL Design Requirements

所有 IOCTL protocol 應：

- 使用 versioned structures
- 驗證 input/output buffer size
- 驗證 structure version
- 防止 integer overflow
- 驗證 user-mode buffers
- 使用適當 ACL
- 不在 dispatch path 執行長時間 blocking operation
- Policy update 必須 atomic
- Event queue 必須具備明確 lifetime / overflow semantics

例如（M2 的 `SET_POLICY` 輸入，摘要；完整定義見 `shared/UsbBffProtocol.h`）：

```c
typedef struct _USB_BFF_POLICY_HEADER_V2 {
    ULONG Size;
    ULONG Version;
    ULONG Flags;                        // USB_BFF_SET_POLICY_FORCE
    GUID  PolicyId;
    ULONG PolicyVersion;
    ULONG Mode;                         // AuditOnly / Enforce
    ULONG DefaultDecision;
    ULONG DefaultReasonCode;
    ULONG IdentityUnavailableDecision;
    ULONG RevokeMode;                   // Disable / Failed / CyclePort
    ULONG CompositeBlockAction;         // FailCallback / Revoke
    ULONG HideBlockedDevices;
    ULONGLONG EffectiveTime100ns;       // 0 = stamped by the driver on acceptance
    ULONG RuleCount;
    USB_BFF_POLICY_RULE_V2 Rules[1];
} USB_BFF_POLICY_HEADER_V2;
```

`SET_POLICY` 的驗證要求：

- `Size`、`Version`、`RuleCount` 與每個規則的 `Size` 必須一致；「header + RuleCount × 規則大小」以 safe-math 計算、不得溢位，且必須等於實際 buffer 長度。
- 規則數上限 256，整個 buffer 上限 64 KB。
- 字串必須在界內以 NUL 結尾；M2 不接受萬用字元。
- 未知的旗標位元、未知的 Decision / Mode / RevokeMode 值一律拒絕。
- `PolicyVersion` 低於目前安裝的版本時拒絕（`STATUS_REVISION_MISMATCH`），除非帶 `USB_BFF_SET_POLICY_FORCE`。
- 全部通過才以原子方式交換；失敗時舊 policy 完全不變。
- Control device 的 ACL 僅授予 SYSTEM 與 Administrators。
- `SET_POLICY` 的完成狀態只代表 policy 已安裝；重新評估與撤銷是非同步的，呼叫端須以 `ENUM_DEVICES` 觀察結果。

---

# 22. User-Mode Architecture

Sample 不建議由 GUI 直接控制 driver。

建議：

```mermaid
flowchart TD
    A["USB Device Control Console"] --> B["USB Device Control Service"]
    B --> C["USB BFF Client Driver"]
    C --> D["BFF"]
    D --> E["Windows USB / PnP"]
```

這比較接近實際 Enterprise DLP 架構：

```text
Management UI
      │
      ▼
DLP Agent / Service
      │
      ▼
Kernel Enforcement Driver
```

未來 DLP Vendor 可以將：

```text
UsbDeviceControlService
```

替換成自己的：

```text
DLP Agent
```

而保留 USB BFF Client Driver 的核心架構。

---

# 23. Sample Console

Console 不需要做成完整 enterprise DLP UI。

只需要展示：

## Device Inventory

```text
Device
VID/PID
Serial
Class
Container ID
Port
State
Policy
```

## Policy

```text
Allow
Block
Audit
```

## Events

```text
Device Added
Device Started
Device Blocked
Device Removed
Policy Revoked
```

GUI 的目的不是展示產品功能，而是展示：

> **BFF integration workflow**

---

# 24. Three Primary Demonstrations

Sample README 應以三個 demo 為核心。

## Demo 1 — Discover

```text
USB Insert
    ↓
BFF BusRelations
    ↓
BFF_DEVICE_ADD
    ↓
USB Identity
    ↓
USB Classification
    ↓
Inventory
```

展示：

- BFF integration
- child discovery
- USB identity
- client-owned child list

---

## Demo 2 — Enforce

```text
USB Insert
    ↓
BFF_DEVICE_ADD
    ↓
Identity
    ↓
Classification
    ↓
Cached Policy
    ↓
IRP_MN_QUERY_CAPABILITIES
    ↓
Allow / Block / Audit
```

展示：

- policy cache
- enforcement point
- USB-specific policy
- BFF generic infrastructure

---

## Demo 3 — Revoke

```text
Running USB Device
       ↓
Policy Changed (SET_POLICY)
       ↓
Client re-evaluates, acquires RemoveLock
       ↓
IOCTL_INTERNAL_USB_CYCLE_PORT
       ↓
Hub re-enumerates with a new PDO
       ↓
IRP_MN_QUERY_CAPABILITIES
       ↓
HardwareDisabled + NoDisplayInUI
```

展示：

> **BFF client 可以對已經運作中的 device 實施 policy revocation，並以 BFF RemoveLock 保護非同步的撤銷操作。**

注意：撤銷是強制的（等同拔除），解除封鎖需要重新插入裝置。

---

# 25. BFF API Demonstration Matrix

Sample 必須盡量讓 BFF 的核心 public API 在實際情境中出現。

| BFF API / Callback | Sample Usage |
|---|---|
| `BffSetInitializationData()` | Driver initialization |
| `BffInitialize()` | Framework initialization |
| `BffAllocateContext()` | Parent context |
| `BffPreprocessQueryBusRelations()` | USB child discovery |
| `BFF_DEVICE_ADD` | New USB child |
| `BFF_DEVICE_REMOVE` | USB child removal |
| `BFF_DISPATCH_PNP` | USB-specific PnP processing |
| `BffDeviceWdmGetDeviceObject()` | WDM access |
| `BffDeviceWdmGetAttachedDevice()` | Stack access |
| `BffDeviceWdmGetPhysicalDevice()` | PDO access |
| `BffDeviceWdmAcquireRemoveLock()` | Async client operation (port cycle revoke) |
| `BffDeviceWdmReleaseRemoveLock()` | Async completion |

這會比單純提供一個 toy example 更能展示 BFF 的 API completeness。

---

# 26. RemoveLock / Async Operation

Client 如果需要 asynchronous operation：

```c
BffDeviceWdmAcquireRemoveLock(BffDevice, Irp);

//
// asynchronous operation
//

// completion
BffDeviceWdmReleaseRemoveLock(BffDevice, Irp);
```

Sample 必須說明：

> BFF dispatch-time RemoveLock reference 只保護 callback 的同步執行生命週期；client 若需要跨 callback 持有 object/device lifetime，必須自行取得額外 RemoveLock reference，並於 asynchronous operation 完成後 release。

這應列入 integration documentation。

---

# 27. Functionality Explicitly Out of Scope

Sample 第一版不應實作：

## File-system DLP

```text
File inspection
File content filtering
File copy control
```

## Storage I/O filtering

```text
SCSI command inspection
Read/Write filtering
Disk encryption
Storage class filtering
```

這些應使用適當的：

- Storage filter
- Class filter
- File-system minifilter

而不是把功能塞入 BFF。

---

# 28. Generic Device Control Filtering Out of Scope

BFF 不新增 generic：

```text
IRP_MJ_DEVICE_CONTROL
IRP_MJ_INTERNAL_DEVICE_CONTROL
IRP_MJ_READ
IRP_MJ_WRITE
```

callback framework。

如果 DLP solution 需要 function-level I/O filtering，應在適當 function/class stack 建立 filter。

BFF 僅提供 bus-level infrastructure。

---

# 29. Advanced Integration Scenarios

第一版完成後，可以增加：

## Composite USB selective enforcement

```text
Composite Device
├── HID       → Allow
└── MassStorage → Block
```

## Connection-aware policy

```text
Device + USB Port + Location
```

## Serial-aware policy

```text
Same VID/PID
    │
    ├── Serial A → Allow
    └── Serial B → Block
```

## Enterprise fail-safe policy

```text
Policy Server unavailable
        │
        ▼
Last Known Good Policy
        │
        ▼
Kernel continues enforcement
```

但這些都屬於 Sample / DLP architecture，而不是 BFF core feature。

---

# 30. Non-BFF Comparison

為了凸顯 BFF 的商業價值，README 應提供一個小型比較：

```text
Traditional USB Bus Filter
        │
        ├── BusRelations handling
        ├── Child tracking
        ├── Filter DO creation
        ├── Attach / Detach
        ├── RemoveLock
        ├── PnP forwarding
        ├── Child cleanup
        └── Device lifecycle
```

與：

```text
BFF-based USB Client
        │
        ├── USB Identity
        ├── USB Classification
        ├── Policy
        └── Enforcement
```

目的不是宣稱 BFF 可以消除所有 USB driver development，而是展示：

> **BFF provides reusable bus-filter infrastructure so the vendor can concentrate on product-specific enforcement.**

---

# 31. Target Audience

Sample 的主要 target：

- DLP vendors
- Endpoint Security vendors
- Device Control vendors
- USB security product developers
- Enterprise hardware policy vendors
- Windows kernel driver developers

Sample 不應定位為：

> 「一個完整 USB DLP solution」

而應定位為：

> **USB Device Control Driver Integration Reference**

---

# 32. Development Milestones

## M1 — Discovery

完成：

- BFF integration
- BusRelations
- Child lifecycle
- USB identity
- USB classification
- Inventory

這是最重要的 milestone。

---

## M2 — Enforcement

加入：

- Policy cache
- Allow
- Block
- Audit
- PnP enforcement
- Post-start revoke

---

## M3 — Management

加入：

- Windows Service
- Console
- IOCTL protocol
- Event reporting
- Policy synchronization
- Last-known-good policy

---

## M4 — Advanced USB

可選：

- Composite device
- Interface-level enforcement
- Connection-aware policy
- Advanced identity

---

# 33. Success Criteria

Sample 完成後，第三方 DLP Vendor 應能從 repository 清楚回答：

## What does BFF do for me?

```text
BusRelations
Child discovery
Child lifecycle
Filter DO
PnP forwarding
RemoveLock
Cleanup
```

## What do I still have to implement?

```text
USB identity
USB classification
Policy
Enforcement
Management
Event reporting
Product integration
```

## Can I replace the sample policy engine?

Yes.

## Can I replace the sample user-mode service?

Yes.

## Can I integrate BFF into a proprietary DLP driver?

Yes, under the applicable BFF commercial license.

## Does BFF define my DLP product architecture?

No.

## Can the sample be used as the starting point for a commercial product?

The sample code is MIT-licensed; use of BFF itself remains subject to the applicable BFF GPLv3 or commercial license.

---

# 34. Final Specification Summary

本 sample 的核心架構可以濃縮為：

```text
Enterprise DLP Product
        │
        │ Policy / Management
        ▼
DLP Agent / Service
        │
        │ Policy + Events
        ▼
USB BFF Client Driver
        │
        ├── USB Identity
        ├── USB Classification
        ├── Policy Cache
        ├── Enforcement
        └── Event Reporting
        │
        ▼
       BFF
        │
        ├── BusRelations
        ├── Child Discovery
        ├── Child Lifecycle
        ├── Filter DO
        ├── PnP Infrastructure
        ├── RemoveLock
        └── Cleanup
        │
        ▼
Windows USB / PnP
```

因此，Sample 的核心定位是：

> **A reference integration showing how a vendor can build a USB device-control enforcement point on top of BFF.**

而 BFF 與 DLP Product 的邊界是：

```text
BFF
    = reusable bus-filter infrastructure

USB BFF Client
    = USB-specific identity, classification and enforcement

DLP Product
    = policy, management and product semantics
```

Sample 的成功標準不是「做出一個功能完整的 USB DLP」，而是讓 DLP Vendor 看完 sample 後，能清楚理解：

> **「我只需要實作我的 USB device-control 邏輯；BFF 已經替我處理 Bus Filter 所需的通用 infrastructure。」**
