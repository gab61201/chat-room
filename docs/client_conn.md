# Client 連線與同步請求（`client/conn` 模組）

對應標頭檔與實做：[client/include/conn.h](../client/include/conn.h)、[client/src/conn.c](../client/src/conn.c)。

CLI 的註冊、登入、狀態查詢都是「送一個請求、等一個回應」的一問一答。本模組把這段流程
封裝起來：建立 TCP 連線、配發 seq、送出請求、等待 seq 相符的回應，並在等待期間處理
server 主動送來的封包（`OP_PING`、`OP_ERROR_RESP`）。

---

## 1. 定位與範圍

**納入本模組**：

- 連線物件 `CliConn` 的建立（`cli_connect`、`cli_conn_init_fd`）與關閉（`cli_close`）。
- 通用同步請求 `cli_request`：送出請求，等到 seq 相符的回應才回傳。
- 具型別的包裝函式：`cli_register`、`cli_login`、`cli_server_info`、`cli_logout`。

**明確排除**：

- 多執行緒收訊（登入後由收訊執行緒接手 fd，屬第 4 單元）。本模組**不是 thread-safe**，
  只能在收訊執行緒啟動前，由單一執行緒使用。
- 斷線重連：由呼叫端決定是否重連（server.md §3.4：重連後要重新登入）。
- 房間、訊息、歷史相關請求：之後的單元再加包裝函式，底層都沿用 `cli_request`。

**實做輪次**（每輪各自走完六步驟）：

| 輪 | 範圍 |
|---|---|
| 2a | `CliConn`、`cli_connect`、`cli_conn_init_fd`、`cli_close`、`cli_request` |
| 2b | `cli_register`、`cli_login`、`cli_server_info`、`cli_logout` |

---

## 2. 資料結構

```c
#define CLI_DEFAULT_TIMEOUT_MS 5000

typedef struct {
    int      fd;            /* -1 表示未連線 */
    uint16_t next_seq;      /* 下一個請求的 seq，從 1 開始，繞回時跳過 0 */
    int      timeout_ms;    /* 單一請求等待回應的上限 */
    uint16_t last_err_code; /* 最近一次 OP_ERROR_RESP 的 error_code */
    char     last_err_msg[257]; /* 最近一次 OP_ERROR_RESP 的 message（NUL 結尾） */
} CliConn;
```

- **seq 從 1 開始、跳過 0**：packet.md §4.1 規定 server 主動送出的封包 seq 為 `0`，
  client 請求避開 `0`，才不會把 `OP_PING` 或推播誤認成某個請求的回應。

---

## 3. 介面

```c
int  cli_connect(CliConn *c, const char *host, uint16_t port, int timeout_ms);
void cli_conn_init_fd(CliConn *c, int fd, int timeout_ms);
void cli_close(CliConn *c);

int  cli_request(CliConn *c,
                 uint16_t req_op, const void *req, uint32_t req_len,
                 uint16_t resp_op,
                 uint8_t *resp, size_t resp_cap, uint32_t *resp_len);

int  cli_register(CliConn *c, const char *account, const char *password,
                  const char *username, uint32_t *out_user_id);
int  cli_login(CliConn *c, const char *account, const char *password,
               uint32_t *out_user_id, char *out_username, size_t username_cap);
int  cli_server_info(CliConn *c, CliServerInfo *out);
int  cli_logout(CliConn *c);
```

| 函式 | 行為 |
|---|---|
| `cli_connect` | `getaddrinfo` 解析 `host`（IPv4/IPv6、主機名皆可），依序嘗試連線；連線前以 `SO_SNDTIMEO` 限制 `connect` 等待時間（Linux 對 `connect` 生效）。成功後 `fd` 有效、`next_seq = 1`；失敗時 `fd = -1` |
| `cli_conn_init_fd` | 用既有的 fd 初始化（測試以 `socketpair` 假扮 server 時使用） |
| `cli_close` | 關閉 fd 並設為 `-1`；重複呼叫無害 |
| `cli_request` | 見 §4 |
| `cli_register` | 編碼 `OP_REGISTER_REQ`，回傳業務 `status`；成功時寫入 `*out_user_id` |
| `cli_login` | 編碼 `OP_LOGIN_REQ`，回傳業務 `status`；成功時寫入 user_id 與顯示名稱 |
| `cli_server_info` | 送空 payload 的 `OP_SERVER_INFO_REQ`，解出 16 bytes 的回應 |
| `cli_logout` | 送 `OP_LOGOUT`（server 不回應、直接關線，packet.md §4.3），然後 `cli_close` |

```c
typedef struct {
    uint32_t online_users;
    uint32_t total_rooms;
    uint64_t total_requests;
} CliServerInfo;
```

包裝函式在送出前先檢查欄位（packet.md §4.3）：帳號 1–64 bytes、密碼 1–128 bytes、
顯示名稱 1–64 bytes，不符合時回 `CLI_ERR_INVALID_ARG`，不會送出封包。
檢查失敗時也不會消耗 seq。

包裝函式的其他共同規則：

- **輸出只在成功時寫入**：業務 `status != 0` 時，`out_user_id`、`out_username` 維持原值。
- **成功回應缺欄位**：`status = 0` 但缺少 `user_id` 或顯示名稱、`OP_SERVER_INFO_RESP`
  不足 16 bytes，回 `CLI_ERR_PROTO`。
- **`cli_login` 的 `username_cap`**：至少要 `CLI_USERNAME_MAX + 1`（65），否則回
  `CLI_ERR_INVALID_ARG`。先擋掉，就不會出現「server 回了合法名稱但 buffer 放不下」的情況。
- **`cli_logout` 對未連線的 `CliConn`**：回 `CLI_ERR_INVALID_ARG`。
- **`cli_logout` 不等回應**：送出後立即 `cli_close`；送出失敗也一樣會關閉，並回傳對應的
  錯誤碼。
- **回應 buffer**：包裝函式以 `2 + 4 + 2 + CLI_USERNAME_MAX` bytes 接收回應，足以容納
  登入回應的上限；更大的回應依 `cli_request` 規則回 `CLI_ERR_PROTO`。
- **與現有 server 的相容性**：server 目前尚未實做 `OP_SERVER_INFO_REQ`，對真的 server
  呼叫 `cli_server_info` 會得到 `CLI_ERR_SERVER`（`last_err_code = 5`、
  `"not implemented"`）。註冊、登入已對真的 server 驗證過。

---

## 4. `cli_request` 流程

```text
seq = next_seq++（繞回時跳過 0）
net_send_packet(req_op, seq, req)          ── 失敗 → CLI_ERR_IO / CLI_ERR_CLOSED
deadline = now + timeout_ms
loop:
  以剩餘時間設定 SO_RCVTIMEO；剩餘 <= 0 → CLI_ERR_TIMEOUT
  net_recv_packet(...)
    ├─ 逾時 → CLI_ERR_TIMEOUT
    ├─ 對端關閉 → CLI_ERR_CLOSED
    ├─ 封包格式／CRC 錯誤 → CLI_ERR_PROTO
    ├─ OP_PING → 回 OP_PONG（seq 0），繼續等
    ├─ OP_ERROR_RESP 且 seq ∈ {本請求 seq, 0}
    │      → 記入 last_err_code / last_err_msg，回 CLI_ERR_SERVER
    ├─ seq == 本請求 seq 且 opcode == resp_op
    │      → payload 複製到 resp，*resp_len = 長度，回 CLI_OK
    ├─ seq == 本請求 seq 但 opcode 不符 → CLI_ERR_PROTO
    └─ 其他（推播、過期回應）→ 丟棄，繼續等
```

- **等待期間的 PING**：新連線一建立 server 就會立刻探測（heartbeat.md §2），所以第一個
  請求的回應前面很可能夾著一個 `OP_PING`。這裡必須回 `PONG`，否則 server 會累計
  miss 而關線。
- **seq 為 0 的 `OP_ERROR_RESP`**：無法對應到特定請求的連線層錯誤（packet.md §4.7），
  通常代表 server 即將關線，所以也當成本請求失敗。
- **逾時後連線不可再用**：`SO_RCVTIMEO` 可能在封包讀到一半時觸發，之後的位元組流已經
  對不齊。回傳 `CLI_ERR_TIMEOUT`、`CLI_ERR_PROTO`、`CLI_ERR_CLOSED`、`CLI_ERR_IO` 後，
  呼叫端應 `cli_close`。
- **回應太大**：payload 超過 `resp_cap` 時回 `CLI_ERR_PROTO`（同樣視為連線不可再用）。
- **整包讀完再判斷**：內部以 `PROTO_MAX_PAYLOAD` 大小的暫存 buffer 收包，任何封包（包含
  要丟棄或過大的）都完整讀出，位元組流不會因為拒收而錯位；符合條件才複製到 `resp`。
- **期限涵蓋整個請求**：`deadline` 在送出後算一次，每輪以剩餘時間重設 `SO_RCVTIMEO`，
  所以持續收到 PING 或無關封包也不會延長等待。
- **`OP_ERROR_RESP` 格式不完整**：仍回 `CLI_ERR_SERVER`，能解出的欄位照填，解不出的
  `last_err_code` 為 `0`、`last_err_msg` 為空字串。
- **送出失敗**：`net_send_packet` 的錯誤同樣對應到本模組錯誤碼（逾時 → `CLI_ERR_TIMEOUT`、
  對端關閉 → `CLI_ERR_CLOSED`、其他 → `CLI_ERR_IO`）。

### 4.1 `cli_connect` 細節

- 每個候選位址先設 `SO_SNDTIMEO = timeout_ms` 再 `connect`；連上後把 `SO_SNDTIMEO`
  清回 0（不逾時），避免連線期限誤套到之後的送出。`timeout_ms <= 0` 時不設限。
- 任何失敗（解析失敗、所有位址都連不上）一律回 `CLI_ERR_CONNECT`，且 `fd = -1`。

---

## 5. 回傳值

包裝函式的回傳值分兩段：`>= 0` 是 server 回的業務 `status`（packet.md §4.8，`0` 為成功），
`< 0` 是下表的本地錯誤。`cli_request`、`cli_connect`、`cli_server_info`、`cli_logout`
成功時回 `CLI_OK`。

| 常數 | 值 | 說明 |
|---|---|---|
| `CLI_OK` | `0` | 成功 |
| `CLI_ERR_INVALID_ARG` | `-300` | `NULL` 指標、未連線、欄位長度不合規格 |
| `CLI_ERR_CONNECT` | `-301` | 名稱解析或連線失敗 |
| `CLI_ERR_TIMEOUT` | `-302` | 等待回應或連線逾時 |
| `CLI_ERR_CLOSED` | `-303` | server 關閉連線 |
| `CLI_ERR_PROTO` | `-304` | 收到格式錯誤、CRC 錯誤、opcode 不符或過大的回應 |
| `CLI_ERR_SERVER` | `-305` | server 回 `OP_ERROR_RESP`，細節見 `last_err_code` / `last_err_msg` |
| `CLI_ERR_IO` | `-306` | 其他 socket 錯誤 |

錯誤碼取 `-300` 起，與 `ProtoError`（`-1..-6`）、`NetError`（`-100..-102`）、
`PlError`（`-200..`）不重疊。

### 5.1 給使用者看的文字

`cli_status_text(status)` 與 `cli_error_text(rc)` 回傳英文說明，CLI 與聊天畫面共用，
同一個錯誤在兩處顯示的文字一致。

| status | 文字 |
|---|---|
| 1 | Invalid account or password |
| 2 | Account already exists |
| 3 | Account temporarily locked due to too many failed logins; please try again later |
| 4 | Room name already exists |
| 5 | Room does not exist |
| 6 | This is a private room; password required |
| 7 | Incorrect room password |
| 8 | You are not in this room |
| 9 | Invalid input format |
| 10 | Internal server error |

`CliError` 依序為：`Invalid argument`、`Unable to connect to server`、
`Timed out waiting for server response`、`Server closed the connection`、
`Received malformed server response`、`Server error`、`Network error`。`0`、未知值回 `NULL`。

---

## 6. 測試（`tests/test_conn.c`）

以 `socketpair` 的另一端假扮 server，測試只透過公開介面驗證：

**2a**

- 請求的 opcode、payload 原樣送出，seq 從 1 開始遞增
- 回應前夾一個 `OP_PING`：client 回 `OP_PONG`（seq 0），並仍拿到正確回應
- seq 不符的封包被丟棄，之後 seq 相符的回應仍被收下
- `OP_ERROR_RESP`（請求 seq 與 seq 0 兩種）→ `CLI_ERR_SERVER`，並記錄 code 與 message
- 假 server 不回應 → `CLI_ERR_TIMEOUT`（以短 timeout 測）
- 假 server 關閉 → `CLI_ERR_CLOSED`
- seq 相符但 opcode 不符、回應超過 `resp_cap` → `CLI_ERR_PROTO`
- seq 繞回時跳過 0
- 持續收到 PING 但沒有回應時，仍在期限到時回 `CLI_ERR_TIMEOUT`
- `NULL` 參數、未連線時回 `CLI_ERR_INVALID_ARG`
- `cli_connect` 連到本機 listening socket 成功（IP 與 `localhost` 兩種）；連到沒人聽的
  port、解析不到的主機名（`.invalid` 保留網域）回 `CLI_ERR_CONNECT`

**2b**

- 各包裝函式送出的 payload 與 packet.md §4.3 的位元組一致（以 §4.9 為標準答案）
- 業務失敗的 `status` 原樣回傳，成功時解出 user_id、顯示名稱、server info
- 欄位長度不合規格 → `CLI_ERR_INVALID_ARG`，且假 server 端沒有收到任何位元組
- `cli_logout` 送出 `OP_LOGOUT` 並將 fd 設為 `-1`
