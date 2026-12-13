# 聊天室、訊息與歷史的請求函式（`client/chat` 模組）

對應標頭檔與實做：[client/include/chat.h](../client/include/chat.h)、[client/src/chat.c](../client/src/chat.c)。

登入後所有請求都經過 `CliLink`（[client_link.md](client_link.md)）。本模組把 packet.md
§4.4–4.6 的房間、訊息、歷史封包包成具型別的函式，並提供推播（`OP_MSG_PUSH`）與連線層
錯誤（seq 0 的 `OP_ERROR_RESP`）的解析，讓上層不必碰位元組。

---

## 1. 資料結構

```c
#define CLI_ROOM_NAME_MAX    64
#define CLI_ROOM_PASS_MAX    128
#define CLI_KEYWORD_MAX      64
#define CLI_CONTENT_MAX      4096
#define CLI_HISTORY_MAX      200

typedef struct {
    uint32_t room_id;
    char     name[CLI_ROOM_NAME_MAX + 1];
    uint32_t member_count;
    uint8_t  is_private;
} CliRoom;

typedef struct {
    uint32_t room_id;
    char     sender[CLI_USERNAME_MAX + 1];
    uint64_t ts_ms;
    char     content[CLI_CONTENT_MAX + 1];
} CliMessage;
```

---

## 2. 介面

| 函式 | 封包 | 成功時的輸出 |
|---|---|---|
| `cli_room_list(l, keyword, out, cap, &count)` | `OP_ROOM_LIST_REQ/RESP` | 最多 `cap` 個房間寫入 `out`，`count` 為寫入數 |
| `cli_room_create(l, name, is_private, password, &room_id)` | `OP_ROOM_CREATE_REQ/RESP` | 新房間的 `room_id` |
| `cli_room_join(l, room_id, password, &member_count)` | `OP_ROOM_JOIN_REQ/RESP` | 加入後的成員數 |
| `cli_room_leave(l, room_id)` | `OP_ROOM_LEAVE`（無回應） | — |
| `cli_msg_send(l, room_id, content, &ts_ms)` | `OP_MSG_SEND` / `OP_MSG_ACK` | server 記錄的發送時間 |
| `cli_history(l, room_id, limit, out, cap, &count)` | `OP_HISTORY_REQ/RESP` | 最多 `cap` 筆，舊 → 新 |
| `cli_parse_push(p, len, &msg)` | 解析 `OP_MSG_PUSH` | `CliMessage` |
| `cli_parse_error(p, len, &code, msg, cap)` | 解析 `OP_ERROR_RESP` | code 與 NUL 結尾的訊息 |

**回傳值**與 [client_conn.md](client_conn.md) 的包裝函式相同：`>= 0` 是 server 回的業務
`status`（packet.md §4.8），`< 0` 是 `CliError`；輸出只在 `status == 0` 時寫入。
`cli_room_leave` 與兩個解析函式回 `CLI_OK` 或 `CliError`。

例外：`cli_room_list` / `cli_history` 逐筆解析，若在中途遇到格式錯誤（回
`CLI_ERR_PROTO`），`out` 的前幾筆可能已被寫入；`count` 只在成功時設定，呼叫端以 `count`
為準即可。

**送出前的檢查**（不符合回 `CLI_ERR_INVALID_ARG`，不送出）：

| 欄位 | 規則 |
|---|---|
| `keyword` | 0–64 bytes（`NULL` 視為空字串） |
| 房名 | 1–64 bytes |
| 建房密碼 | 私人房 1–128 bytes；公開房必須為空（`NULL` 或 `""`） |
| 加房密碼 | 0–128 bytes（`NULL` 視為空字串） |
| 訊息內容 | 1–4096 bytes |
| `limit` | 0–200（`0` 交給 server 用預設 50） |
| `room_id` | 非 0 |
| 輸出陣列 | `cap` 可以為 0（只取得 status），但 `out` 為 `NULL` 時 `cap` 必須為 0 |

**解析回應**：

- 回應比規格短、字串超過上限或含 NUL → `CLI_ERR_PROTO`。
- `cli_room_list` / `cli_history`：server 回的筆數超過 `cap` 時只取前 `cap` 筆，其餘忽略。
- `cli_history`：回應的 `room_id` 與請求不同 → `CLI_ERR_PROTO`。
- 回應 buffer 為 `PROTO_MAX_PAYLOAD`，在 heap 上配置（房間列表與歷史可能接近 64 KiB）。

---

## 3. 實做備註

- 每個請求函式的流程相同：檢查欄位 → 用 `PlWriter` 組 payload → `cli_link_request` →
  用 `PlReader` 讀 `status`，`status == 0` 才讀其餘欄位。共用的部分是 `field_len`
  （長度檢查，`NULL` 視為空字串）、`request`（配置回應 buffer 並發送）、`read_status`、
  `read_message`（歷史與推播共用的訊息格式）。
- 建房密碼規則以 `field_len(password, 1, 128)`（私人）與 `field_len(password, 0, 0)`
  （公開）表達，公開房帶密碼即被拒。
- `cli_room_leave` 透過 `cli_link_send` 送出，不等回應。

## 4. 測試（`tests/test_chat.c`）

以 `socketpair` + `CliLink` 測試。假 server 跑在輔助執行緒：讀一個請求、記下 opcode /
seq / payload、回事先準備好的回應（seq 回顯）。主執行緒直接呼叫包裝函式。

- 每個請求函式送出的 payload 與 packet.md §4.4–4.6 的位元組一致，成功回應解析正確
- 業務失敗 `status` 原樣回傳、輸出不變
- 房間數、歷史筆數超過 `cap` 時只取前 `cap` 筆
- 回應截斷、歷史 `room_id` 不符 → `CLI_ERR_PROTO`
- 欄位檢查失敗 → `CLI_ERR_INVALID_ARG`，且假 server 沒有收到請求
- `cli_room_leave` 送出 `OP_ROOM_LEAVE`
- `cli_parse_push` / `cli_parse_error`：正常、截斷、訊息過長
