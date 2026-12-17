# 登入後的收訊執行緒與請求轉交（`client/link` 模組）

對應標頭檔與實做：[client/include/link.h](../client/include/link.h)、[client/src/link.c](../client/src/link.c)。

登入前，`cli_request`（[client_conn.md](client_conn.md)）由呼叫者自己讀 socket：送出請求後
一直讀到回應為止。登入後情況不同：server 會隨時推播訊息（`OP_MSG_PUSH`）、每 30 秒探測
一次（`OP_PING`），而使用者同時可能在輸入。本模組讓**一條收訊執行緒獨佔讀取**，其他
執行緒透過它發請求、等回應。

---

## 1. 定位與範圍

**納入本模組**：

- `CliLink`：接手一條已登入的 `CliConn`，啟動收訊執行緒（`cli_link_start`）、停止並回收
  （`cli_link_stop`）。
- 收訊執行緒：回 PING、依 seq 把回應交給等待中的請求、把推播交給回呼、偵測斷線。
- 請求：`cli_link_request`（等回應，語意同 `cli_request`）、`cli_link_send`（不等回應，
  用於 `OP_ROOM_LEAVE`、`OP_LOGOUT` 這類 server 不回應的封包）。

**明確排除**：

- 畫面（ncurses TUI 屬下一單元）。推播只透過回呼交出原始 payload，不解析內容。
- 房間、訊息、歷史的具型別包裝函式：之後的單元以 `cli_link_request` 實做。
- 斷線重連：只負責回報斷線，是否重連由上層決定（server.md §3.4）。
- `chat-room -l` 本單元仍維持「登入後登出」，下一單元接上 TUI 時才改用本模組。

---

## 2. 執行緒模型

```text
          ┌──────────── 呼叫端執行緒（輸入、TUI）────────────┐
          │ cli_link_request / cli_link_send                 │
          │   send_mu 保護寫入 ─────────────┐                │
          │   在 cv 上等待自己的回應 ◀──┐   │                │
          └─────────────────────────────┼───┼────────────────┘
                                        │   ▼
                                  ┌─────┴──────── socket fd
          ┌──── 收訊執行緒 ─────────┼──────────┐
          │ 唯一讀取 fd 的執行緒      │          │
          │  PING      → 回 PONG（經 send_mu）  │
          │  seq 相符  → 填入等待中的請求、signal cv
          │  MSG_PUSH  → on_push 回呼           │
          │  逾時／EOF／錯誤 → 標記斷線、喚醒等待者、on_disconnect
          └────────────────────────────────────┘
```

- **讀取只有一個執行緒**：其他執行緒永遠不讀 fd，所以不會搶到別人的回應。
- **寫入有兩個來源**（請求、PONG），用 `send_mu` 確保一次寫完一整個封包，不會交錯。
- **同一時間只有一個請求在等回應**：`cli_link_request` 以 `req_mu` 排隊。TUI 只有一個輸入
  執行緒，一次一個請求已足夠；換來的是不需要 pending 表，回應配對只比對一個 seq。

---

## 3. 介面

```c
#define CLI_IDLE_TIMEOUT_MS 75000

typedef struct {
    /* 推播（OP_MSG_PUSH）與 seq 0 的 OP_ERROR_RESP。在收訊執行緒呼叫。 */
    void (*on_push)(void *ctx, uint16_t opcode,
                    const uint8_t *payload, uint32_t len);
    /* 非主動停止的斷線，只呼叫一次。reason 為 CliError。在收訊執行緒呼叫。 */
    void (*on_disconnect)(void *ctx, int reason);
    void *ctx;
} CliLinkHandlers;

int  cli_link_start(CliLink *l, CliConn *c, const CliLinkHandlers *h,
                    int idle_timeout_ms);
void cli_link_stop(CliLink *l);

int  cli_link_request(CliLink *l,
                      uint16_t req_op, const void *req, uint32_t req_len,
                      uint16_t resp_op,
                      uint8_t *resp, size_t resp_cap, uint32_t *resp_len);
int  cli_link_send(CliLink *l, uint16_t op, const void *payload, uint32_t len);
```

| 函式 | 行為 |
|---|---|
| `cli_link_start` | 接手 `c`（之後只能透過 link 使用它），以 `c->next_seq` 接續配發 seq，啟動收訊執行緒。`h` 的兩個回呼都可為 `NULL`。`idle_timeout_ms <= 0` 時用 `CLI_IDLE_TIMEOUT_MS` |
| `cli_link_stop` | 以 `shutdown(fd, SHUT_RDWR)` 喚醒收訊執行緒並 `join`；喚醒仍在等待的請求（回 `CLI_ERR_CLOSED`）。**不呼叫** `on_disconnect`、**不關閉** fd（fd 仍屬於 `CliConn`，由呼叫端 `cli_close`）。重複呼叫無害 |
| `cli_link_request` | 見 §4 |
| `cli_link_send` | 以新 seq 送出一個封包，不等回應。回 `CLI_OK` 或錯誤碼 |

回傳值沿用 [client_conn.md](client_conn.md) §5 的 `CliError`。`CLI_ERR_SERVER` 的細節寫入
`c->last_err_code` / `c->last_err_msg`。

**回呼的限制**：回呼在收訊執行緒執行，期間收訊暫停，所以要盡快返回；回呼內**不得**呼叫
`cli_link_request` 或 `cli_link_stop`（前者會等一個永遠不會被讀到的回應，後者會 join
自己）。

---

## 4. `cli_link_request` 流程

```text
lock req_mu                                   ── 一次一個請求
lock mu
  已斷線 → unlock，回 CLI_ERR_CLOSED（或斷線原因）
  pending = { seq = 新 seq, resp_op, resp, resp_cap, done = 0 }
unlock mu
lock send_mu; 送出; unlock send_mu            ── 失敗 → 取消 pending，回錯誤
lock mu
  while (!pending.done && !斷線)
      pthread_cond_timedwait(cv, deadline)     ── CLOCK_MONOTONIC
      逾時 → 取消 pending，回 CLI_ERR_TIMEOUT
  結果 = pending.result
  清除 pending
unlock mu; unlock req_mu
```

收訊執行緒收到 `seq == pending.seq` 的封包時（持 `mu`）：

| 封包 | 結果 |
|---|---|
| `opcode == resp_op` 且 payload ≤ `resp_cap` | 複製 payload，`CLI_OK` |
| `opcode == resp_op` 但 payload 過大 | `CLI_ERR_PROTO` |
| `OP_ERROR_RESP` | 記錄 code / message，`CLI_ERR_SERVER` |
| 其他 opcode | `CLI_ERR_PROTO` |

- **等待期限**：沿用 `CliConn` 的 `timeout_ms`（`cli_connect` / `cli_conn_init_fd` 設定）。
- **逾時後連線仍可用**：與 `cli_request` 不同，收訊執行緒永遠讀完整個封包，逾時只是放棄
  等待。遲到的回應因為 seq 已不在 pending，會被當成過期封包丟棄。
- **seq 0 的 `OP_ERROR_RESP`**：連線層錯誤。若有請求在等，該請求回 `CLI_ERR_SERVER`；
  同時交給 `on_push`，讓畫面顯示。

---

## 5. 斷線偵測

| 收訊執行緒遇到 | `reason` |
|---|---|
| `idle_timeout_ms` 內沒收到任何位元組（`SO_RCVTIMEO`） | `CLI_ERR_TIMEOUT` |
| 對端關閉（EOF） | `CLI_ERR_CLOSED` |
| 封包格式、CRC 錯誤 | `CLI_ERR_PROTO` |
| 其他 socket 錯誤、送 PONG 失敗 | `CLI_ERR_IO` / `CLI_ERR_CLOSED` |

發生時：標記斷線並記下原因、喚醒等待中的請求（回該原因）、呼叫 `on_disconnect` 一次，
然後執行緒結束。之後的 `cli_link_request` / `cli_link_send` 立即回同一原因。

**`CLI_IDLE_TIMEOUT_MS = 75000` 的理由**：server 每 30 秒送一次 PING
（`WORKER_PING_INTERVAL_MS`），正常連線最多 30 秒就會收到位元組。75 秒容許連續錯過兩次
探測再加上網路延遲，才判定 server 已死（server.md §3.4）。

---

## 6. 實做備註

- **鎖的順序**：巢狀時一律 `req_mu → mu`；`send_mu` 從不與 `mu` 同時持有。回呼在不持有
  任何鎖的情況下呼叫。
- **seq**：直接沿用 `CliConn` 的 `next_seq`（在 `mu` 內配發），link 不另存計數器，
  停止後 `CliConn` 的 seq 仍是連續的。
- **回應寫入的時機**：收訊執行緒只在持有 `mu` 且 `has_pending` 時寫入呼叫端的 `resp`；
  請求返回前在 `mu` 內清掉 `has_pending`，所以逾時之後不會再有人寫入已經失效的 buffer。
- **收訊 buffer**：64 KiB 的區域陣列，放在收訊執行緒的 stack 上（預設 8 MiB）。
- **閒置偵測**：`cli_link_start` 以 `SO_RCVTIMEO = idle_timeout_ms` 設定一次即可，因為
  任何封包都會讓 `recv` 返回、重新開始計時。
- **`cli_link_stop` 不銷毀 mutex**：請求執行緒可能還在返回途中；銷毀會造成 use-after-
  destroy。因此 `CliLink` 的生命週期必須長於所有呼叫它的執行緒。
- **共用輔助函式**：seq 配發、`NetError → CliError` 對應、`OP_ERROR_RESP` 解析與
  `conn.c` 共用，宣告在內部標頭 `client/src/conn_internal.h`，不屬於公開介面。
- **驗證**：`test_link` 連續執行 30 次皆通過；以 `-fsanitize=thread` 編譯執行無任何
  ThreadSanitizer 警告。

## 7. 測試（`tests/test_link.c`）

以 `socketpair` 另一端在測試主執行緒假扮 server，link 跑自己的收訊執行緒。

回應**不能**像 `test_conn` 那樣預先塞進 socket：收訊執行緒會在請求登記前就讀走它，當成
過期封包丟棄。所以請求在輔助執行緒發出，主執行緒先讀到請求、再回應。

- 請求來回：送出的 opcode / seq / payload 正確，回應交回呼叫端；seq 接續 `CliConn`
- 閒置時收到 PING 自動回 PONG（沒有任何請求進行中）
- `OP_MSG_PUSH` 交給 `on_push`，payload 原樣
- 請求收到 `OP_ERROR_RESP` → `CLI_ERR_SERVER`，code / message 寫入 `CliConn`
- 請求逾時 → `CLI_ERR_TIMEOUT`；遲到的回應被丟棄，下一個請求仍正常
- 回應過大、opcode 不符 → `CLI_ERR_PROTO`
- server 關閉 → `on_disconnect(CLI_ERR_CLOSED)` 恰好一次；等待中的請求回 `CLI_ERR_CLOSED`；
  之後的請求立即回 `CLI_ERR_CLOSED`
- 閒置逾時（測試用短 timeout）→ `on_disconnect(CLI_ERR_TIMEOUT)`
- `cli_link_send` 送出新 seq 的封包
- `cli_link_stop`：等待中的請求被喚醒；不呼叫 `on_disconnect`；fd 未被關閉
- 兩個執行緒同時發請求：各自拿到自己的回應（驗證排隊與配對）
