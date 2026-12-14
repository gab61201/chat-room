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
