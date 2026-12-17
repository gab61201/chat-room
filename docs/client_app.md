# 聊天畫面背後的應用層（`client/app` 模組）

對應標頭檔與實做：[client/include/app.h](../client/include/app.h)、[client/src/app.c](../client/src/app.c)。

ncurses 畫面（下一單元）只負責「畫出訊息紀錄、收集輸入列」。其餘的事——解析指令、呼叫
`cli_*`、處理推播與斷線、把結果寫成一行行文字——都在本模組，不碰終端機，所以可以用假
server 自動測試。

---

## 1. 組成

| 元件 | 職責 |
|---|---|
| `AppLog` | 執行緒安全的訊息紀錄（環狀，最多 `APP_LOG_LINES = 1000` 行）＋喚醒用的 pipe |
| `App` | 目前使用者、目前聊天室、`AppLog`、是否要離開、斷線原因 |
| `app_submit` | 處理輸入列的一行（UI 執行緒呼叫） |
| `app_handlers` | 交給 `cli_link_start` 的回呼：推播與斷線寫進 `AppLog`（收訊執行緒呼叫） |

```text
UI 執行緒                         收訊執行緒（CliLink）
  輸入一行 → app_submit             on_push / on_disconnect
     │ cmd_parse                        │ cli_parse_push / cli_parse_error
     │ cli_room_* / cli_msg_send …      │
     └──────────► AppLog ◄──────────────┘
                    │ 每次新增寫 1 byte 到 wake pipe
  poll(stdin, wake_fd) → applog_tail 重畫
```

---

## 2. 介面

```c
#define APP_LOG_LINES 1000

void     applog_append(AppLog *log, const char *fmt, ...);   /* 依 \n 拆成多行 */
size_t   applog_tail(AppLog *log, size_t n,
                     void (*fn)(void *ctx, const char *line), void *ctx);
uint64_t applog_version(AppLog *log);                        /* 每新增一行 +1 */
int      applog_wake_fd(const AppLog *log);                  /* 可讀 = 有新內容 */
void     applog_drain_wake(AppLog *log);

int  app_init(App *a, CliLink *link, const char *username);
void app_destroy(App *a);
CliLinkHandlers app_handlers(App *a);
void app_submit(App *a, const char *line);
int  app_should_quit(const App *a);       /* /quit 之後為 1 */
int  app_disconnected(const App *a);      /* 0 或斷線原因（CliError） */
uint32_t app_room(const App *a);          /* 目前聊天室，0 = 沒有 */
const char *app_room_name(const App *a);  /* 目前聊天室名稱，未加入為 "" */

void app_format_message(const CliMessage *m, int show_room,
                        char *buf, size_t cap);
```

- `applog_tail` 在持鎖狀態下依「舊 → 新」呼叫 `fn`，回傳呼叫次數；`fn` 內不得再呼叫
  `applog_*`。
- `app_room`、`app_disconnected`、`app_should_quit` 以 C11 atomic 讀寫，兩條執行緒都能安全
  讀取。

---

## 3. 指令的行為

文字格式：一般結果直接寫；錯誤以 `! ` 開頭。業務失敗的文字用 `cli_status_text`，本地錯誤
用 `cli_error_text`，`CLI_ERR_SERVER` 附上 code 與 message。

| 指令 | 成功時寫入 | 其他 |
|---|---|---|
| 發言 | `[HH:MM] <自己>: <內容>`（時間取 `OP_MSG_ACK` 的 `server_ts_ms`） | 不在聊天室：`! Not in a room; use /join <name> first`，不送出 |
| `/list [kw]` | `Rooms (N):`，每間一行 `  <name> (M members)`，私人房加 ` [private]`；0 間寫 `No matching rooms` | 最多列 50 間 |
| `/create name [pw]` | `Created room <name>; type /join <name> to join` | 有密碼即私人房 |
| `/join name [pw]` | 先以 `cli_room_list` 查詢完全相符的 `room_id`（找不到則顯示 `Room does not exist`），再加入新房間；成功後若原本在其他房間，再送 `OP_ROOM_LEAVE` 離開原房間；`Joined <name> (M members)`，接著載入最近 50 則歷史 | 失敗時留在原房間（因為是先加入、後離開） |
| `/leave` | 送 `OP_ROOM_LEAVE`；`Left <name>` | 不在聊天室：`! Not in any room` |
| `/history [n]` | `── <name> last N messages ──`，再逐則寫入 | 不在聊天室：同上 |
| `/help` | `cmd_help_text()` 的每一行 | |
| `/quit` | 不寫入，`app_should_quit` 變 1（登出由 UI 處理） | |
| 解析錯誤 | `! <錯誤說明>` | |

**一個 client 同時只在一個聊天室**：切換房間會先離開原房間，畫面只顯示目前房間的對話。

**自己的發言**：以 `OP_MSG_ACK` 確認後由 client 自行寫入紀錄。本模組假設 server 的
`OP_MSG_PUSH` 不會推給發言者本人（packet.md 未明訂，需與 server 端確認）；若 server 也推給
本人，畫面上會重複一次。

---

## 4. 推播與斷線（收訊執行緒）

| 事件 | 寫入 |
|---|---|
| `OP_MSG_PUSH`，目前聊天室 | `[HH:MM] <發送者>: <內容>` |
| `OP_MSG_PUSH`，其他聊天室 | `[HH:MM] #id <發送者>: <內容>` |
| `OP_MSG_PUSH` 無法解析 | `! Received malformed push message` |
| seq 0 的 `OP_ERROR_RESP` | `! Server error <code>: <message>` |
| 斷線 | `! Disconnected from server: <reason>`，`app_disconnected` 回傳原因 |

`app_format_message` 以本地時區的 `HH:MM` 顯示 `ts_ms`。訊息內容若含換行，會被
`applog_append` 拆成多行。

---

## 5. 實做備註

- **`AppLog`**：環狀陣列存 heap 字串，滿了就釋放最舊的一行。`applog_append` 先在鎖外
  `vsnprintf` 出完整文字，再持鎖依 `\n` 拆行加入；結尾的換行不會產生空行。每次呼叫寫
  1 byte 到非阻塞的 wake pipe，pipe 滿了就略過（代表 UI 已經會被喚醒）。
- **跨執行緒的狀態**：`room_id`、`quit`、`disconnected` 是 C11 atomic。`/join` 以
  `atomic_exchange` 換上新房間並取得舊房間，推播的「是否為目前房間」判斷直接讀 atomic。
- **大型暫存**：歷史最多 200 則（約 840 KiB）在 heap 配置；推播的 `CliMessage` 也在
  heap 配置，避免占用收訊執行緒的 stack。`app_submit` 內的 `Command` 與自己發言的
  `CliMessage` 是 `static`，因為 `app_submit` 只會在 UI 執行緒呼叫。
- **錯誤文字**：`log_failure` 統一處理 `status > 0`（`cli_status_text`）、
  `CLI_ERR_SERVER`（附 code 與 message）與其他 `CliError`（`cli_error_text`）。
- **驗證**：`test_app` 連續 20 次通過；以 `-fsanitize=thread` 執行無警告。

## 6. 測試（`tests/test_app.c`）

- `AppLog`：依 `\n` 拆行、`applog_tail` 順序、超過容量時丟棄最舊、`version` 遞增、
  新增後 `wake_fd` 可讀、`drain` 後不可讀
- `app_format_message`（`TZ=UTC`）：同房與跨房兩種格式
- `app_submit` 對假 server（`socketpair` + `CliLink`，假 server 依腳本依序回應）：
  - 不在聊天室時發言、`/leave`、`/history` 被拒且沒有送出任何封包
  - `/join`：送 JOIN 再送 HISTORY，`app_room` 變更，紀錄有加入訊息與歷史
  - 已在 #7 時 `/join 9`：依序送 JOIN 9、`OP_ROOM_LEAVE 7`、HISTORY 9
  - 發言：送出的 `room_id` / 內容正確，紀錄有 `[HH:MM] 自己: 內容`
  - 業務失敗（如密碼錯誤）寫入 `! 聊天室密碼錯誤`，`app_room` 不變
  - `/list`、`/create` 的請求與紀錄格式
  - `/help`、解析錯誤、`/quit`
- 推播：同房 / 跨房格式、seq 0 錯誤、server 關閉後 `app_disconnected` 為 `CLI_ERR_CLOSED`
