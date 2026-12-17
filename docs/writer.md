# Writer 行程設計（server/include/writer.h）

對應設計：[server.md](server.md) §5（寫入路徑：write-behind、批次 commit）、
[db.md](db.md) §9（`db_insert_messages`）。

## 1. 定位與範圍

Writer 是 server 唯一的訊息寫入者：從 IPC 通道收訊息、湊批、以單一交易落盤。
本單位（feat/server 6b）只做 **Writer 的迴圈與傳送端 helper**，可在測試中以
thread 執行；**不含** fork、Worker 投遞、背壓回 `QUEUE_FULL`（單位 6c）。

## 2. IPC 形式（定案）

**一條 `socketpair(AF_UNIX, SOCK_SEQPACKET)`，Writer 持有一端，所有 Worker 共用
另一端（fork 繼承）。**

| 性質 | 說明 |
|---|---|
| 訊息邊界 | `SOCK_SEQPACKET` 保留 datagram 邊界，Writer 一次 `recv` 恰好一則，不需自行拆幀 |
| 多寫者原子性 | 單一 `send` 不超過緩衝即為原子，N 個 Worker 同時寫同一端**不會交錯**，不需鎖 |
| EOF | 所有寫端（Master 與全部 Worker）都關閉後，Writer 的 `recv` 回 0：這就是「該收工了」的信號 |
| 背壓 | 緩衝滿時 `send(MSG_DONTWAIT)` 回 `EAGAIN`，Worker 據此回 `QUEUE_FULL`（6c），不阻塞 Worker 迴圈 |

不採「每 Worker 一對 socketpair」：Writer 要多 epoll N 條、EOF 要 N 條都關才算收工，
對單一消費者沒有收益。

**佇列上限的偏離**：server.md §5.3 寫「10,000 則」，實際上限由 kernel socket
緩衝（位元組）決定，不是則數；訊息小則可容納更多。需要精確則數時再改為應用層
計數，目前不值得。

## 3. 訊息格式（內部協定，非 client wire protocol）

主機內通訊，沿用本機位元組序。每個 datagram：

```c
typedef struct {
    uint32_t room_id;       /* 非 0 */
    uint32_t sender_id;     /* 非 0 */
    uint64_t server_ts_ms;
    uint32_t content_len;   /* 1..DB_MSG_CONTENT_MAX */
    uint32_t reserved;      /* 0 */
} WriterMsgHeader;          /* 24 bytes，後接 content_len 位元組內容 */
```

datagram 長度必須**恰好**等於 `24 + content_len`。

## 4. 介面

```c
#define WRITER_BATCH_MAX_DEFAULT 100U   /* server.md §5.3 */
#define WRITER_FLUSH_MS_DEFAULT   50U

typedef enum {
    WRITER_OK       = 0,
    WRITER_ERR_ARG  = -600,  /* NULL、長度不合、非法欄位 */
    WRITER_ERR_FULL = -601,  /* 傳送端：緩衝已滿（背壓） */
    WRITER_ERR_IO   = -602   /* 傳送端 / 迴圈：IPC 或 DB 致命錯誤 */
} WriterError;

typedef struct {
    int      in_fd;        /* SEQPACKET 的 Writer 端（借用，不關閉） */
    Db      *db;           /* Writer 專屬連線（借用） */
    uint32_t batch_max;    /* 湊滿幾則就 flush */
    uint32_t flush_ms;     /* 第一則到達後最多等多久 */
    /* 計數（writer_run 結束後讀；執行中只有 Writer 自己寫） */
    uint64_t flushed_msgs;     /* 成功落盤則數 */
    uint64_t flushed_batches;  /* 成功落盤批數 */
    uint64_t dropped_msgs;     /* 丟棄則數（格式不合 + 整批寫入失敗） */
} Writer;

/* 初始化。batch_max / flush_ms 為 0 時用預設值。參數不合回 WRITER_ERR_ARG。 */
int writer_init(Writer *w, int in_fd, Db *db, uint32_t batch_max,
                uint32_t flush_ms);

/* 主迴圈：阻塞到 in_fd EOF；EOF 時把殘留批次 flush 完才回傳 0（server.md §7 #6
 * 決定：「清空佇列才退出」，不設時限）。IPC 致命錯誤回 WRITER_ERR_IO（殘留
 * 批次仍盡力 flush）。 */
int writer_run(Writer *w);

/* 傳送端 helper（Worker 用）：編碼並以 MSG_DONTWAIT 送出一則。content_len
 * 超限 / 欄位為 0 回 WRITER_ERR_ARG；緩衝滿回 WRITER_ERR_FULL；其他送出錯誤
 * 回 WRITER_ERR_IO。 */
int writer_send(int out_fd, const DbMessage *msg);
```

## 5. 迴圈規則

```text
loop:
  timeout = 批內為空 ? 無限 : (首則到達時間 + flush_ms − now)
  poll(in_fd, timeout)
  可讀 → 以 MSG_DONTWAIT 連續 recv（含 MSG_TRUNC 偵測過長）直到 EAGAIN：
       r == 0           → EOF：flush 殘批、return 0
       格式不合          → dropped_msgs++，略過（不污染同批好訊息）
       合法              → 入批；批內達 batch_max → 立即 flush
  逾時（批非空且已過 flush_ms）→ flush
```

- **flush 失敗**（`db_insert_messages` 回 IO）：記 log、整批計入 `dropped_msgs`、
  **繼續運轉**。與 server.md §5.4「crash window 可接受」同一取捨：寧可丟一批，
  不讓 Writer 卡死在壞掉的 DB 上拖垮背壓。
- **逐則驗證**：收到時即以與 `db_insert_messages` 相同的規則檢查，壞訊息單獨丟棄，
  不讓 `db_insert_messages` 因一則壞資料整批回 `DB_ERR_ARG`。
- 時間基準：`CLOCK_MONOTONIC`（只量相對時間）。
- 批緩衝：`batch_max × (DB_MSG_CONTENT_MAX)` 的內容池，啟動時一次配置。

## 6. 測試大綱（tests/test_writer.c）

以 thread 跑 `writer_run`，另一端用 `writer_send`；暫時 DB 檔，用第二條連線
讀回驗證（WAL 下讀者不阻塞寫者）。

1. 達 `batch_max` 立即落盤：`batch_max=3`、`flush_ms` 很大，送 3 則 → 逾時前即可讀到。
2. 逾時 flush：`batch_max=100`、`flush_ms=50`，送 2 則 → 約 50 ms 後可讀到，同一批。
3. **EOF 清空殘批**：`flush_ms` 極大、送 5 則、關閉寫端 → `writer_run` 回 0 且 5 則皆在 DB。
4. 多批與順序：`batch_max=4` 送 10 則後 EOF → `flushed_batches == 3`、`flushed_msgs == 10`、
   歷史順序正確。
5. 壞 datagram（過短 / 長度不符 / `content_len == 0` / 欄位為 0）被丟棄、好訊息照存、
   `dropped_msgs` 正確。
6. 背壓：沒人收時反覆 `writer_send` 終將得到 `WRITER_ERR_FULL`，且全程不阻塞。
7. `writer_send` / `writer_init` 參數檢查。

## 7. 實做狀態（6b）

`server/src/writer.c` 已落地，`tests/test_writer.c` 7 組測試全部通過（覆蓋 §6 大綱），
連跑 30 次無失敗；完整 `make test` 無回歸。與設計落差：

1. 傳送端與接收端共用 `fields_valid()`，同一套規則決定「能不能送」與「收到後丟不丟」。
2. `SOCK_SEQPACKET` 上 `recv` 回 0 既可能是 EOF 也可能是空 datagram；`writer_send`
   不會送空 datagram（最小 25 bytes），所以通道內的 0 一律視為 EOF。
3. Writer 迴圈不清空 `reserved` 欄位的檢查（只要求長度與 id / 長度欄位合法）。
4. 連結 libchatnet（為了 `log_msg`）；Makefile 的 `test_writer` 規則與
   `SERVER_TEST_OBJS`（`chat-server` 用）都已加入 `server_writer.o`。
5. 尚未 fork、尚未被 Worker 呼叫：`writer_send` 的實際接線與 `QUEUE_FULL` 回應是 6c。

## 8. 接線：Master fork Writer、Worker 投遞（6c-2）

### 8.1 啟動順序（`master_start`）

```text
shm_create → DB 播種 total_rooms → signalfd / epoll
  → socketpair(AF_UNIX, SOCK_SEQPACKET) = {tx, rx}
  → fork Writer：
        子：關 tx、listen_fd、signal_fd、epfd；自己 db_open(MASTER_DB_PATH)；
            writer_init(rx, db, 預設) → writer_run → _exit
        父：關 rx
  → fork Worker × N：子行程繼承 tx，DispatchCtx.writer_fd = tx
  → 父關自己的 tx（Master 從不投遞訊息）
```

- **Writer 先於 Worker fork**：Worker 才能繼承 `tx`；Writer 不會繼承任何 Worker UDS。
- **Writer 的 DB 連線在子行程內開**：SQLite 連線不可跨 fork 持有（與 Worker 同理）。
- **信號**：SIGINT / SIGTERM 在 fork 前已被 Master 封鎖，子行程繼承該遮罩。終端機 Ctrl+C
  會送給整個行程群組，Writer 與 Worker 因此不會在排空前被信號殺掉；它們只在 EOF 時退出。
- `Master` 新增 `writer_pid`（未 fork 為 -1）與 `writer_fd`（Master 持有的 `tx`，
  fork 完 Worker 後關閉，為 -1）。

### 8.2 關閉順序（`master_stop`，必須如此）

1. 關各 Worker 的 UDS master 端 → Worker 因 EOF 退出 → 它們持有的 `tx` 隨之關閉。
2. `waitpid` 回收全部 Worker。
3. 若 Master 仍持有 `tx`（啟動中途失敗的路徑）則關閉。
4. 此時**所有寫端都已關閉**，Writer 的 `recv` 回 0 → flush 殘批 → 退出；
   Master 阻塞 `waitpid(writer_pid)`（與 Worker 一致：卡死要暴露，不以逾時掩蓋）。

因此 graceful shutdown 時，已被 ACK 的訊息一定會落盤（server.md §6：Writer 退出前需 flush）。

### 8.3 取捨與已知限制

- **Writer 起不來**（例如 DB 打不開）：子行程 `_exit(2)`，Master 不監看。之後 Worker 的
  `writer_send` 因對端已關閉回 `WRITER_ERR_IO`，使用者會收到 `INTERNAL_ERROR` 的 ACK，
  問題可見而不是默默丟訊息。Writer 重生（類似 Worker 事件③）不在本單位。
- **Writer 中途死亡**：同上，之後的發訊息都回 `INTERNAL_ERROR`，直到重啟。
- **佇列容量**：沿用 kernel 預設 socket 緩衝，未調 `SO_SNDBUF`；`chat-bench` 掃參時再定。

### 8.4 實做狀態（6c-2）

`master.c` 已 fork Writer 並把送端交給 Worker（`start_writer()`），`master_stop()` 依 §8.2
順序回收。測試：

- `tests/test_master.c::test_writer_forked_and_reaped`：`master_start` 後 `writer_pid > 0`、
  `writer_fd == -1`、行程存活；`master_stop` 後已回收（`kill(pid, 0)` 回 `ESRCH`）。
- `tests/test_server_main.c::test_e2e_messages_persisted`（黑箱，真 TCP）：兩個 client 註冊
  登入、建房加入、alice 發兩則訊息、bob 即時收到 push；**SIGTERM 後不等待**，server 退出
  就必須能從 DB 讀回兩則訊息（順序、發送者名稱、時間戳正確）。這同時驗證了「排空後才退出」。

另外手動驗證：對 Master 送 `kill -9`，其 2 個 Worker 與 Writer 在 1 秒內全部退出，沒有孤兒
行程（Worker 因 UDS EOF 退出 → 送端全關 → Writer 見 EOF 排空退出）。

與設計落差：無。`test_server_main` 現在連結 `server_db.o` 與 vendored sqlite 以讀回資料
（見 server_main.md §5）。完整 `make test` 全綠；`test_server_main` 12 次、`test_master`
8 次、`test_worker` 15 次連跑皆 0 失敗。

## 9. Graceful shutdown 的保證與驗證（單位 9）

**保證**：`master_stop()` 回傳（`chat-server` 以 0 退出）時，**所有已回 `OP_MSG_ACK(OK)`
的訊息都已 commit**。理由：ACK 在 `writer_send()` 成功之後才送（dispatch.md §3.12）；
訊息一旦在佇列裡，Writer 在 EOF 之前不會退出，且 EOF 之後仍會把佇列讀到空（`recv`
回 0 才代表空且無寫端）、flush 殘批後才回傳（§5）。

**邊界**：
- 退出順序依賴「所有送端關閉」。任何一個持有送端的行程沒退出，Writer 就不會結束，
  Master 會卡在 `waitpid`——這是刻意的，卡住要被看見。
- `kill -9` 或機器崩潰不在保證內，會遺失最多一個 flush 窗口（server.md §5.3）。
- 佇列滿時 `OP_ERROR_RESP(QUEUE_FULL)` 的訊息沒有 ACK，也不落盤，client 可重送。

**測試**（`test_server_main::test_e2e_shutdown_drains_queue`，黑箱）：連續送 450 則
訊息（超過一批 100 則，且尾端 50 則停在未滿批的 flush 窗口內），每則收到 ACK 才算數，**最後一個 ACK 後立刻 SIGTERM**，
server 退出後直接以 sqlite 計數：落盤筆數必須等於 ACK 筆數。
