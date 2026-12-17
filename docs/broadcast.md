# 跨 Worker 廣播（單位 7）

目的：不同 Worker 上、同一房間的成員也能收到 `OP_MSG_PUSH`。目前 `handle_msg_send`
只推給本 Worker 的連線（dispatch.md §3.12 「不含跨 Worker 廣播」）。

## 1. 設計

```text
Worker A ──datagram──▶ Master ──datagram──▶ Worker B, C ...   (A 自己不收)
   (本地推播照舊)        (只轉送，不解析房間)     (各自查本地 session 表推給房內成員)
```

- **專用通道**：每個 Worker 與 Master 之間多一對 `AF_UNIX / SOCK_SEQPACKET` socketpair
  （`bcast`），不混進既有的 `SOCK_STREAM` 控制 UDS。理由：控制 UDS 是位元組流且夾帶
  `SCM_RIGHTS`（分派 fd），在同一條流上插入變長資料會讓 `recvmsg` 邊界難以保證；
  SEQPACKET 保留訊息邊界，一個 datagram 就是一則廣播，無需自訂分幀。
- **datagram 內容 = 完整的 `OP_MSG_PUSH` payload**
  （`room_id u32 | sender_name | server_ts_ms u64 | content`，dispatch.md §3.12）。
  開頭 4 B 就是 `room_id`，Master 與接收 Worker 都不需再解碼其餘欄位。最大
  約 4.2 KB。
- **發送端（`handle_msg_send`）**：本地推播之後，若 `ctx->bcast_fd >= 0`，
  `send(bcast_fd, push, n, MSG_DONTWAIT)`。失敗（滿、對端關閉）直接略過——與本地
  推播一致為 best-effort，不影響 ACK。順序：入 Writer 佇列 → 本地推播 → 廣播 → ACK。
- **Master**：epoll 監看每個 Worker 的 `bcast` fd；可讀時 `recv` 一個 datagram，
  以 `send(MSG_DONTWAIT)` 轉給**其他存活的** Worker（不回給來源）。轉送失敗略過
  （慢 Worker 掉訊息，不拖住 Master）。Worker 死亡時一併關閉並自 epoll 移除其 `bcast` fd。
- **接收端（Worker）**：epoll 可讀時 `recv` 一個 datagram，驗長度 ≥ 4，取 `room_id`，
  對本地 session 表中房間清單含該房、`fd >= 0` 的連線送 `OP_MSG_PUSH`（seq 0）。
  不去重、不落盤（落盤已由發送 Worker 入 Writer 佇列）。
- **`DispatchCtx.bcast_fd`**：`<0` = 無廣播通道（單元測試、單 Worker 模式），略過。
  `Worker` 在 `worker_start` 註冊該 fd 到 epoll；對端 EOF（Master 結束）時自 epoll 移除，
  不視為錯誤（關閉流程由控制 UDS 的 EOF 驅動）。
- **新函式** `dispatch_deliver_push(ctx, buf, len)`：接收端的「房內推播」邏輯，放在
  dispatch.c，讓 Worker 呼叫、也便於單元測試。

## 2. 輸入／輸出

| 階段 | 輸入 | 輸出 |
|------|------|------|
| `handle_msg_send` | 已驗證、已入 Writer 佇列的訊息 | 本地推播 + 1 個 datagram 到 `bcast_fd` |
| Master relay | 來自 Worker i 的 datagram | 對每個存活的 j ≠ i 各送一份 |
| Worker 接收 | datagram（push payload） | 對本地房內成員送 `OP_MSG_PUSH` |

## 3. 取捨與範圍

- **掉訊息可能發生**：廣播緩衝滿時被丟棄（與本地推播的 best-effort 一致）；歷史查詢
  （單位 8）可補回。不為此引入重送或序號。
- **不含全域 `member_count`**：`OP_ROOM_JOIN_RESP` 的 `member_count` 仍是本 Worker 視角。
  要精確須在 shm 維護每房計數（含 Worker 死亡時的回收），是另一個獨立單位，建議視
  client 需求再做。
- **不含 Worker 重生後的廣播通道**：本專案 Worker 事件③ 目前不重生 Worker，故無需
  重建通道。
- Master 單執行緒轉送，每則廣播 = 1 次 recv + (N−1) 次 send；N 為 Worker 數，預期很小。

## 4. 測試計畫（先紅燈）

1. `test_dispatch`：`bcast_fd` 設為 SEQPACKET 一端時，`OP_MSG_SEND` 後另一端收到
   與本地推播相同的 push payload；`bcast_fd < 0` 不報錯；通道滿（`MSG_DONTWAIT` 失敗）
   仍回 ACK(OK)。
2. `test_dispatch`：`dispatch_deliver_push` 只推給房內連線、不推給房外連線；payload
   < 4 B 靜默忽略。
3. `test_master`：2 Worker 下，從 Worker 0 的 `bcast` 端寫入 datagram，只有 Worker 1 端收到、
   Worker 0 端沒有；Worker 死亡後不再轉送給它、Master 不崩潰。
4. `test_server_main`（黑箱，`-w 2`）：兩個 client 落在不同 Worker 且同房，A 發言，B 收到
   `OP_MSG_PUSH`。（Master 以最少連線輪詢分派，前兩個連線必在不同 Worker。）

## 5. 實做狀態

已落地：

- `ipc.h`：`IPC_BCAST_MAX`（4352 B，> 一則 push 最大 4144 B）。
- `master.c`：`master_start` 為每個 Worker 另建 SEQPACKET 通道（`worker_bcast[]`，子行程
  關閉其他 Worker 的 master 端與自己那對的 master 端）並加入 epoll；`master_handle_bcast`
  每次喚醒最多收 16 個 datagram 交給 `master_relay_broadcast`（`MSG_DONTWAIT` 送給其他存活
  Worker）；Worker 死亡時（事件③）關閉並移出 epoll；`master_stop` 關閉並釋放。
- `worker.c`：`worker_start` 把 `biz->bcast_fd` 納入 epoll，並**接管其所有權**
  （`worker_stop` 關閉）；`worker_handle_bcast` 每次最多收 16 個 datagram 呼叫
  `dispatch_deliver_push`；收到 EOF 時移出 epoll 並關閉，關閉流程仍由控制 UDS 的 EOF 驅動。
- `dispatch.c`：`handle_msg_send` 在本地推播後 `send(..., MSG_DONTWAIT)`；新增
  `dispatch_deliver_push`（回傳實際寫出的連線數；與本地推播不同，**不排除任何連線**，
  因為發送者在另一個 Worker）。

與設計落差：無。順序維持「入 Writer 佇列 → 本地推播 → 廣播 → ACK」。測試全綠；
`test_server_main` 12、`test_master` 8、`test_worker`／`test_dispatch` 各 10 次連跑 0 失敗；
`kill -9` Master 後 Master 的 3 個 Worker 與 Writer 全數退出，無殘留。
