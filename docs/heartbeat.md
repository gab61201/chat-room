# 心跳與 Session 回收設計（Worker 內建）

對應設計：[server.md](server.md) §3.3（流程與參數）、§3.4（client 分工）、
[packet.md](packet.md) §4.2.1（wire format）。

## 1. 定位與範圍

Server 主動探測：Worker 週期性對每條連線送 `OP_PING`，收不到 足夠 回應
就判定死連線並回收 session。本單位同時補上先前刻意留白的
`online_users` 生命週期：**登入成功 +1、連線終止 -1 兩邊一次接齊**
（docs/dispatch.md §1 的排除聲明在此兌現）。

**納入本單位**：
1. Worker 新增心跳參數欄位（間隔、miss 上限），`worker_start` 設預設值。
2. `epoll_wait` 改帶 deadline timeout；每輪迴圈後掃描過期連線。
3. 送 `OP_PING`（seq=0、空 payload）；`pending_ping` 累加、重排
   `next_ping_at`；超過上限關線回收。
4. `OP_PONG` 在 dispatch 層靜默吸收（不回應）；任何封包的存活證明
   效果已由 `session_touch` 承担，PONG 不需特別欄位邏輯。
5. `online_users`：登入成功 +1（dispatch）；連線終止時若已登入 -1
   （worker 關線路徑）。

**明確排除**：
- client 側 idle 超時（屬 client 單位）。
- 「某某離線」廣播（server.md §7 #5 預設不廣播）。
- 死連線的房間成員名單清理（房間業務未實做，無名單可清）。

## 2. 參數與計時

```c
/* worker.h 新增 */
#define WORKER_PING_INTERVAL_MS 30000U /* server.md §3.3 預設 30 s */
#define WORKER_PONG_MISS_LIMIT     2   /* 連續 miss 2 次即判死 */

typedef struct {
    ...
    uint64_t ping_interval_ms; /* 預設 WORKER_PING_INTERVAL_MS；
                                * 測試可於 start 後改短 */
    uint8_t  pong_miss_limit;   /* 預設 WORKER_PONG_MISS_LIMIT */
} Worker;
```

- 時間源：`CLOCK_MONOTONIC` ms（與 session 表、shm 同時基）。Worker 內部
  直接取時（業務層，非純容器，與 session 模組「時間由呼叫端傳入」的原則
  不衝突：那是对容器模組的要求）。
- `next_ping_at` 於 `session_add` 設為建立時刻：新連線立即接受首次探測。

## 3. 迴圈與掃描流程

```text
worker_run 每輪：
  timeout = 所有 session 的 min(next_ping_at - now)，夾到 >= 0；
            無 session 時 -1（阻塞）
  evs = epoll_wait(epfd, evs, 16, timeout)
  ...處理 I/O 事件（既有邏輯）...
  worker_heartbeat_scan(w, now)：
    走訪所有非空槽位，對 now >= next_ping_at 的連線：
      ├─ pending_ping > pong_miss_limit → close_client（回收）
      ├─ net_send_packet(fd, OP_PING, 0, NULL, 0)
      │    ├─ 成功 → pending_ping += 1；next_ping_at = now + interval
      │    └─ 失敗（client 已走）→ close_client（回收）
      └─ 未到期 → 不動
```

- `pending_ping` 的清零由 `session_touch` 承担：收到**任何**封包（含 PONG）
  即清零，server.md §3.3 規則 2。因此 dispatch 只需對 `OP_PONG` 靜默吸收。
- 掃描中關線：close_client 将槽位重置為空（fd=-1），走訪跳過空槽，無迭代器
  失效問題。

## 4. online_users 生命週期

| 事件 | 动作 | 位置 |
|---|---|---|
| 登入成功（dispatch） | `shm_online_add` | handle_login 成功路徑，緊接 session_set_user |
| 連線終止且 user_id != 0 | `shm_online_sub` | worker_close_client，session_remove_fd 之前 |

語意取捨：**線上連線數**而非去重後的線上人數——同一帳號開兩條連線計 2，
任一條斷開計 -1。實作単純且 monotonic 平衡；若產品要求「人數」語意，
再引入 account→連線計數表（待定案，不影響本單位介面）。

- `shm_online_sub` 回 `SHM_ERR_UNDERFLOW`（計數已為 0）：忽略並記-warning
  log（防禦性：正常流程不會發生；發生即是 bug，但不應 crash）。
- 防禦性 close 路徑（表滿未入表、fd 不在表）不碰 online_users：那些連線
  從未登入，本就不該計數。

## 5. dispatch 連動变更

1. `OP_PONG`：新增 case，回 `DISP_OK` 且不送任何封包（前導的 touch/計數
   照做；未登入也可收——packet.md §4.1 授权白名單含 PONG）。
2. `handle_login` 成功路徑：`session_set_user` 後 `shm_online_add`。
3. 既有測試更新：test_dispatch 的 total_requests 案例中 PONG 不再有待收
   回應，斷言方式隨之調整。

## 6. 測試大綱（tests/test_worker.c 新增 slice 11-13）

heartbeat 參數改短（interval 60 ms）讓測試在毫秒級完成：

11. **靜默客戶端被回收**：連線後不回應；client 端依序收到
    `OP_PING` × (limit+1) = 3 包（seq=0、空 payload），隨後 EOF；
    Master 收到关闭回報 count=1。
12. **守規客戶端存活**：每收到 PING 就回 PONG；時隔 4×interval 後連線
    仍在（讀超時無資料），主动斷開後才收到关闭回報。
13. **online_users 平衡**：登入成功 → `online_users == 1`；連線斷開、
    关闭回報後 → `online_users == 0`。

另更新 test_dispatch：PONG 靜默（無回應封包）、登入後 online_users +1。

## 7. 取捨

- **epoll timeout 用 min deadline 而非固定 tick**：連線數大時固定 tick 會
  空轉；min deadline 只在真正到點時醒。代價是每輪多一次 O(n) 掃描，n 上限
  4096，可忽略。
- **首次探測立即送**：新連線的 next_ping_at = 建立時刻，第一輪掃描就送
  PING。與「等一個間隔再探測」等效（晚到的探測只會延後發現死連線），取
  簡單。
- **PONG 靜默**：回 ack 無益（探測週期自帶確認語意），省封包開銷。

## 8. 實做狀態

`server/src/worker.c` 與 `server/src/dispatch.c` 已落地，`tests/test_worker.c`
13 組測試全部通過（新 slice 11-13 + 既有 slice 接線更新），test_dispatch
同步更新 PONG 靜默與 online_users 斷言。與設計落差／额外修正：

1. **新連線立即受測**：`session_add` 帶真實 `now_ms`，第一輪掃描就送首个
   PING。所有業務測試的收包 helper 改為 `recv_response`（跳过意外到來的
   PING 並回 PONG），否則首包可能是 PING 而非業務回應。
2. **關線前 drain**：close() 時 buffer 裡有未讀資料（如 client 回的 PONG）
   會使核心發 RST 而非 FIN，可能銷毀 client 尚未讀取的回應封包（實測
   ECONNRESET）。新增 `worker_drain_fd`：關線前以 MSG_DONTWAIT 有界排空
   （上限 8 輪，避免被洪水peer卡死）。
3. **bug 修正**：`worker_close_client` 原把 fd 當作 index 傳给 `session_get`
   （fd=9 讀到的是 index 9 的空槽，user_id 恆為 0，online_users 永不遞減）；
   先 `session_find_fd` 解析再取值。此 bug 由 slice 13 的平衡斷言捕捉。