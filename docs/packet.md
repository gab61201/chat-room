# 自訂應用層封包格式（Chat Room Binary Protocol）

本專案禁用 HTTP / WebSocket，所有 Client 與 Server 通訊皆透過原生 TCP Socket 傳輸自訂二進位封包。
每個封包由 **固定 14-byte Header** 與 **變動長度 Payload（0 ~ 64 KB）** 組成，所有多位元組整數皆採用 **Big-Endian（Network Byte Order）**。

---

## 1. 封包結構

```text
 0               2               4               6              10              14
┌───────────────┬───────────────┬───────────────┬───────────────┬───────────────┐
│ Magic (0x4352)│    OpCode     │      Seq      │  Payload Len  │    CRC32      │
└───────────────┴───────────────┴───────────────┴───────────────┴───────────────┘
│                                   Payload (0 ~ 65536 bytes)                                   │
└───────────────────────────────────────────────────────────────────────────────────────────────┘
```

### Header 欄位說明（共 14 bytes）

| Byte 位移 | 長度 | 欄位 | 型別 | 說明 |
|---|---|---|---|---|
| `0..1` | 2 B | `magic` | `uint16_t` | 固定為 `0x4352`（ASCII `"CR"`），用於過濾無效封包 |
| `2..3` | 2 B | `opcode` | `uint16_t` | 指令代碼（見 `common/include/protocol.h`） |
| `4..5` | 2 B | `seq` | `uint16_t` | 請求序號，用於配對回應與量測延遲 |
| `6..9` | 4 B | `length` | `uint32_t` | Payload 位元組長度（上限 `65536`） |
| `10..13` | 4 B | `crc32` | `uint32_t` | IEEE 802.3 CRC32（計算時先將此 4 bytes 填 `0`，對整個封包計算） |

---

## 2. 封包範例

以傳送訊息 `"hi"`（`OP_MSG_SEND = 0x0050`、`seq = 7`）為例，總長 **16 bytes**（14-byte Header + 2-byte Payload）：

### 欄位對照表

| Byte 位移 | 大小 | 欄位名稱 | 數值（Hex） | 說明 |
|---|---|---|---|---|
| `0..1` | 2 B | `magic` | `43 52` | 固定識別碼 `0x4352`（ASCII `"CR"`） |
| `2..3` | 2 B | `opcode` | `00 50` | `OP_MSG_SEND`（`0x0050`） |
| `4..5` | 2 B | `seq` | `00 07` | 請求序號 `7` |
| `6..9` | 4 B | `length` | `00 00 00 02` | Payload 長度 `2` bytes |
| `10..13` | 4 B | `crc32` | `E3 76 57 76` | 將 `10..13` 先填 `0` 後，對全部 16 bytes 算出的 IEEE CRC32（`0xE3765776`） |
| `14..15` | 2 B | `payload` | `68 69` | ASCII `"hi"` |

### 實際傳輸位元組流

```text
Offset  00 01 02 03 04 05 06 07  08 09 0A 0B 0C 0D 0E 0F   ASCII
0x0000  43 52 00 50 00 07 00 00  00 02 E3 76 57 76 68 69   CR.P.......vWvhi
```

若是不帶 Payload 的控制封包（例如 `OP_PING = 0x0001`），`length` 為 `00 00 00 00`，整個封包僅有固定 **14 bytes** 的 Header。

---

## 3. 主要 OpCode 一覽

方向欄標註封包的實際傳送方向：`C→S` 由 Client 發起、`S→C` 由伺服器發起。

| OpCode | 值 | 方向 | 用途 |
|---|---|---|---|
| `OP_PING` | `0x0001` | `S→C` | 伺服器心跳探測（見 §4.2） |
| `OP_PONG` | `0x0002` | `C→S` | Client 對 PING 的回應 |
| `OP_SERVER_INFO_REQ` / `RESP` | `0x0010` / `0x0011` | `C→S` / `S→C` | 查詢伺服器狀態（線上人數、聊天室數） |
| `OP_REGISTER_REQ` / `RESP` | `0x0020` / `0x0021` | `C→S` / `S→C` | 帳號註冊 |
| `OP_LOGIN_REQ` / `RESP` | `0x0030` / `0x0031` | `C→S` / `S→C` | 登入驗證 |
| `OP_LOGOUT` | `0x0032` | `C→S` | 登出 |
| `OP_ROOM_LIST_REQ` / `RESP` | `0x0040` / `0x0041` | `C→S` / `S→C` | 查詢公開聊天室列表 |
| `OP_ROOM_CREATE_REQ` / `RESP` | `0x0042` / `0x0043` | `C→S` / `S→C` | 建立公開/私人聊天室 |
| `OP_ROOM_JOIN_REQ` / `RESP` | `0x0044` / `0x0045` | `C→S` / `S→C` | 加入聊天室 |
| `OP_ROOM_LEAVE` | `0x0046` | `C→S` | 離開聊天室 |
| `OP_MSG_SEND` / `OP_MSG_ACK` | `0x0050` / `0x0051` | `C→S` / `S→C` | 發送聊天訊息與伺服器確認 |
| `OP_MSG_PUSH` | `0x0052` | `S→C` | 伺服器主動推播新訊息 |
| `OP_HISTORY_REQ` / `RESP` | `0x0054` / `0x0055` | `C→S` / `S→C` | 載入歷史聊天紀錄 |
| `OP_ERROR_RESP` | `0x00FF` | `S→C` | 通用錯誤回應 |

**方向設計原則**：只有伺服器主動發送的封包（`OP_PING`、`OP_MSG_PUSH`）是 `S→C`，其餘全部由 Client 發起、伺服器回應。心跳之所以採 **server 主動探測**，理由見 §4.2。

---

## 4. Payload 格式定義

以下定義每個 OpCode 的 Payload 內部序列化方式。**所有多項元組整數皆為 Big-Endian**（與 Header 一致）。

### 4.1 通用規則

| 項目 | 規則 |
|---|---|
| 整數 | `uint16` / `uint32` / `uint64`，全部 Big-Endian |
| 字串 | UTF-8、內文不得含 NUL；格式為 `len（uint16，位元組數）+ 內容`；各欄位長度上限見下方各表 |
| 布林 | `uint8`，`0` = false、`1` = true |
| ID | `user_id`、`room_id` 皆為 `uint32`，由伺服器分配 |
| 時間戳 | `uint64`，Unix epoch 起算的毫秒數（ms） |
| 重複結構 | 先 `count（uint32）`，再接 `count` 個依序排列的結構 |
| seq 配對 | 發起端為每個請求 seq 遞增 1；**回應端（無論 C 或 S）一律回顯請求封包的 seq**；無法對應到任何請求的封包（`OP_MSG_PUSH`、`OP_PING`）seq 固定為 `0` |
| 授權需求 | 除 `OP_PING` / `OP_PONG`、`OP_SERVER_INFO_REQ`、`OP_REGISTER_REQ`、`OP_LOGIN_REQ` 外，所有指令須先完成登入；未登入即呼叫會收到 `OP_ERROR_RESP`（`UNAUTHORIZED`） |
| 大小上限 | 單一封包 Payload ≤ 64 KB（`PROTO_MAX_PAYLOAD`）；回應若會超過（如歷史訊息過多），伺服器以不超過上限為限截斷，優先保留最新資料 |

### 4.2 心跳與伺服器資訊

#### 4.2.1 心跳：`OP_PING`（S→C）／`OP_PONG`（C→S）

兩者的 Payload 皆為空（`length = 0`），seq 皆固定為 `0`（見 §4.1 seq 配對規則）。
每個封包即 §2 所述的 14-byte 純 Header：

```text
Offset  00 01 02 03 04 05 06 07  08 09 0A 0B 0C 0D    ASCII
0x0000  43 52 00 01 00 00 00 00  xx xx xx xx         CR......  ← OP_PING (S→C)
0x0000  43 52 00 02 00 00 00 00  xx xx xx xx         CR......  ← OP_PONG (C→S)
                                            └── CRC32（對整包 14 bytes 計算）
```

`OP_PONG` 的 seq 回顯收到的 `OP_PING` 的 seq（兩者皆為 `0`），因此 Client 不需要用 seq
來配對心跳，只需「收到 PING 就回 PONG」。

**心跳由 server 主動發起**，而不是由 Client 送 PING、server 回 PONG。理由摘要：
session、房間成員名單與 `online_users` 計數器全在 server 側，半開連線不會送 FIN，
server 只能靠主動探測無回應才抓得到；被動等 Client 送 PING 的話死連線永遠清不掉。
Client 單向探測則覆蓋不了「server 死掉」，所以 client 側仍需自己的 idle 讀超時——
兩者互補，不是擇一。

> **Server 側實做**（探測間隔、超時閾值、`epoll` 排程、session 清理流程）見
> [server.md](server.md) §3.3。本節只定義 wire format 與方向。
> **Client 側實做**見 server.md §3.4。

**取捨**：

- **PONG 超時是否廣播「某某離線」**：本規格預設**不廣播**，避免大量成員同時掉線時產生
  推播風暴；Client 重新拉房間列表時自然發現 `member_count` 變化。
- **TCP keepalive 不能取代本機制**：內核默認 `tcp_keepalive_time` 為 2 小時，且只能判斷
  「連線死不死」，無法與 application 層的 session 清理聯動。`SO_KEEPALIVE` 可作為補充，
  不作為主要機制。

**`OP_SERVER_INFO_REQ`（C→S）**：空 Payload。

**`OP_SERVER_INFO_RESP`（S→C）**（固定 16 bytes）：

| 位移 | 欄位 | 型別 | 說明 |
|---|---|---|---|
| `0..3` | `online_users` | uint32 | 目前線上人數（讀自 Shared Memory） |
| `4..7` | `total_rooms` | uint32 | 聊天室總數 |
| `8..15` | `total_requests` | uint64 | 伺服器啟動以來處理的請求總數（讀自 Shared Memory） |

### 4.3 註冊與登入

**`OP_REGISTER_REQ`（C→S）**：

| 順序 | 欄位 | 型別 | 上限 | 說明 |
|---|---|---|---|---|
| 1 | `account` | string | 64 B | 登入帳號 |
| 2 | `password` | string | 128 B | 密碼 |
| 3 | `username` | string | 64 B | 顯示名稱 |

**`OP_REGISTER_RESP`（S→C）**：

| 欄位 | 型別 | 說明 |
|---|---|---|
| `status` | uint16 | `0` = 成功；非零見 §4.8 業務錯誤碼 |
| `user_id` | uint32 | 僅 `status = 0` 時有意義 |

**`OP_LOGIN_REQ`（C→S）**：`account`（string ≤ 64 B）＋ `password`（string ≤ 128 B）。

**`OP_LOGIN_RESP`（S→C）**：

| 欄位 | 型別 | 說明 |
|---|---|---|
| `status` | uint16 | `0` = 成功 |
| `user_id` | uint32 | `status = 0` 時有效 |
| `username` | string ≤ 64 B | 顯示名稱，`status = 0` 時有效 |

帳號密碼錯誤回 `INVALID_CREDENTIALS`；連續失敗 5 次遭封鎖後回 `ACCOUNT_BLOCKED`（封鎖表跨所有 Worker 同步，見 README 安全性設計）。

**`OP_LOGOUT`（C→S）**：空 Payload。伺服器清除該連線的 session 狀態後**直接關閉 TCP 連線**，不回應該封包。

### 4.4 聊天室

**`OP_ROOM_LIST_REQ`（C→S）**：

| 欄位 | 型別 | 上限 | 說明 |
|---|---|---|---|
| `keyword` | string | 64 B | 搜尋關鍵字（子字串比對房名）；空字串 = 列出全部公開聊天室 |

**`OP_ROOM_LIST_RESP`（S→C）**：

| 欄位 | 型別 | 說明 |
|---|---|---|
| `status` | uint16 | |
| `room_count` | uint32 | 下方房間結構的數量 |
| 重複 ×`room_count` | — | 每個房間結構如下 |

單一房間結構：

| 欄位 | 型別 | 說明 |
|---|---|---|
| `room_id` | uint32 | |
| `name` | string ≤ 64 B | |
| `member_count` | uint32 | 目前成員數 |
| `is_private` | uint8 | `0` = 公開、`1` = 私人 |

**`OP_ROOM_CREATE_REQ`（C→S）**：

| 欄位 | 型別 | 上限 | 說明 |
|---|---|---|---|
| `name` | string | 64 B | 房名（全伺服器唯一） |
| `is_private` | uint8 | | `0` = 公開、`1` = 私人 |
| `password` | string | 128 B | `is_private = 1` 時必填；公開房間時為空字串 |

**`OP_ROOM_CREATE_RESP`（S→C）**：`status`（uint16）＋ `room_id`（uint32，`status = 0` 時有效）。

**`OP_ROOM_JOIN_REQ`（C→S）**：`room_id`（uint32）＋ `password`（string ≤ 128 B；私人房間必填，公開房間為空字串）。

**`OP_ROOM_JOIN_RESP`（S→C）**：`status`（uint16）＋ `member_count`（uint32，`status = 0` 時有效）。

**`OP_ROOM_LEAVE`（C→S）**：`room_id`（uint32）。無回應封包，伺服器靜默確認。

### 4.5 訊息

私人訊息等同私人聊天室，直接對該房間送 `OP_MSG_SEND`，不另設指令。

**`OP_MSG_SEND`（C→S）**：

| 欄位 | 型別 | 上限 | 說明 |
|---|---|---|---|
| `room_id` | uint32 | | 目標房間 |
| `content` | string | 4096 B | 訊息內容 |

**`OP_MSG_ACK`（S→C）**：回顯請求的 seq。

| 欄位 | 型別 | 說明 |
|---|---|---|
| `status` | uint16 | `0` = 已受理（已投入廣播與落盤佇列） |
| `server_ts_ms` | uint64 | 伺服器記錄的發送時間（對應需求「紀錄聊天訊息發送時間」） |

**`OP_MSG_PUSH`（S→C）**：伺服器主動推播（公開訊息與私人訊息相同格式），seq 固定為 `0`。

| 欄位 | 型別 | 說明 |
|---|---|---|
| `room_id` | uint32 | 訊息所屬房間 |
| `sender_name` | string ≤ 64 B | 發送者顯示名稱 |
| `server_ts_ms` | uint64 | 伺服器記錄的發送時間 |
| `content` | string ≤ 4096 B | 訊息內容 |

### 4.6 歷史訊息

**`OP_HISTORY_REQ`（C→S）**：`room_id`（uint32）＋ `limit`（uint32；最多回報筆數，`0` = 伺服器預設 50 筆，上限 200 筆）。

**`OP_HISTORY_RESP`（S→C）**：

| 欄位 | 型別 | 說明 |
|---|---|---|
| `status` | uint16 | |
| `room_id` | uint32 | |
| `count` | uint32 | 實際回報筆數（可能少於 `limit`，以整包 ≤ 64 KB 為限） |
| 重複 ×`count` | — | 依時間順序（舊 → 新） |

單筆訊息結構：`sender_name`（string ≤ 64 B）＋ `server_ts_ms`（uint64）＋ `content`（string ≤ 4096 B）。

### 4.7 錯誤回應

**`OP_ERROR_RESP`（S→C）**：用於**協定層／連線層／系統層**錯誤。業務失敗（帳密錯誤、房名重複…）一律用各 RESP 的 `status` 欄位（§4.8），不走此封包。能對應到特定請求時回顯該請求的 seq；無法對應時 seq = `0`。

| 欄位 | 型別 | 說明 |
|---|---|---|
| `error_code` | uint16 | 見下表 |
| `message` | string ≤ 256 B | 人類可讀描述（供 client 顯示與日誌） |

### 4.8 錯誤碼表

**業務錯誤碼（各 RESP 的 `status`）**：

| 值 | 名稱 | 意義 |
|---|---|---|
| 0 | `OK` | 成功 |
| 1 | `INVALID_CREDENTIALS` | 帳號或密碼錯誤 |
| 2 | `ACCOUNT_EXISTS` | 註冊：帳號已被使用 |
| 3 | `ACCOUNT_BLOCKED` | 登入：帳號因連續失敗遭封鎖 |
| 4 | `ROOM_NAME_EXISTS` | 建房：房名已被使用 |
| 5 | `ROOM_NOT_FOUND` | 聊天室不存在 |
| 6 | `ROOM_PASSWORD_REQUIRED` | 私人房間未提供密碼 |
| 7 | `ROOM_PASSWORD_WRONG` | 私人房間密碼錯誤 |
| 8 | `NOT_ROOM_MEMBER` | 對未加入的房間發送訊息 |
| 9 | `INVALID_INPUT` | 帳號／房名／訊息內容為空等格式問題 |
| 10 | `INTERNAL_ERROR` | 伺服器內部錯誤 |

**協定／系統錯誤碼（`OP_ERROR_RESP` 的 `error_code`）**：

| 值 | 名稱 | 意義 |
|---|---|---|
| 1 | `PROTO_ERR` | 封包格式錯誤、CRC 驗證失敗、未知 OpCode（伺服器得直接關閉連線） |
| 2 | `UNAUTHORIZED` | 未完成登入即操作需授權的指令 |
| 3 | `QUEUE_FULL` | 寫入佇列額滿（backpressure 拒收，見 README 寫入路徑設計） |
| 4 | `SERVER_SHUTTING_DOWN` | 伺服器關閉中，請稍後再試 |
| 5 | `INTERNAL_ERROR` | 伺服器內部錯誤 |

### 4.9 完整封包範例（由 `libchatnet.a` 實際編碼產生）

以註冊請求為例：`account = "alice"`、`password = "***"`、`username = "Alice"`、`seq = 1`，Payload 共 22 bytes（`0x16`）：

```text
Header:  43 52 | 00 20 | 00 01 | 00 00 00 16 | 5C D0 28 DF
         magic  opcode  seq     length=22    CRC32

Payload: 00 05 | 61 6C 69 63 65        len=5  "alice"
         00 06 | 73 65 63 72 65 74     len=6  "secret"
         00 05 | 41 6C 69 63 65        len=5  "Alice"
```

完整 36 bytes 傳輸流：

```text
43 52 00 20 00 01 00 00 00 16 5C D0 28 DF
00 05 61 6C 69 63 65 00 06 73 65 63 72 65 74 00 05 41 6C 69 63 65
```
