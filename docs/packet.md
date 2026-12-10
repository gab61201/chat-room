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

| OpCode | 值 | 用途 |
|---|---|---|
| `OP_PING` / `OP_PONG` | `0x0001` / `0x0002` | 心跳保活與斷線偵測 |
| `OP_SERVER_INFO_REQ` / `RESP` | `0x0010` / `0x0011` | 查詢伺服器狀態（線上人數、聊天室數） |
| `OP_REGISTER_REQ` / `RESP` | `0x0020` / `0x0021` | 帳號註冊 |
| `OP_LOGIN_REQ` / `RESP` | `0x0030` / `0x0031` | 登入驗證 |
| `OP_LOGOUT` | `0x0032` | 登出 |
| `OP_ROOM_LIST_REQ` / `RESP` | `0x0040` / `0x0041` | 查詢公開聊天室列表 |
| `OP_ROOM_CREATE_REQ` / `RESP` | `0x0042` / `0x0043` | 建立公開/私人聊天室 |
| `OP_ROOM_JOIN_REQ` / `RESP` | `0x0044` / `0x0045` | 加入聊天室 |
| `OP_ROOM_LEAVE` | `0x0046` | 離開聊天室 |
| `OP_MSG_SEND` / `OP_MSG_ACK` | `0x0050` / `0x0051` | 發送聊天訊息與伺服器確認 |
| `OP_MSG_PUSH` | `0x0052` | 伺服器主動推播新訊息 |
| `OP_HISTORY_REQ` / `RESP` | `0x0054` / `0x0055` | 載入歷史聊天紀錄 |
| `OP_ERROR_RESP` | `0x00FF` | 通用錯誤回應 |
