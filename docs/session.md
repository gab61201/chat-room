# Session 表模組設計（server/include/session.h）

對應設計：[server.md](server.md) §3.2「連線 session 狀態」。

## 1. 定位與範圍

每個 Worker 行程持有一張 session 表，記錄它名下所有 client 連線的
**per-connection 狀態**。這份狀態**不進 Shared Memory**（server.md §3.2 原則：
session 是「誰持有這條 fd」的私有知識，放 shm 只增同步成本）。

本模組是**純記憶體、無 I/O 依賴**的容器物件：

- 不碰 socket、不碰 shm、不碰 DB、不依賴 epoll。
- 時間一律由呼叫端傳入 `now_ms`（CLOCK_MONOTONIC 毫秒，與 shm 同時基），
  模組內部不呼叫時鐘 —— 讓測試可以完全控制時間。
- 心跳排程（誰該送 PING、逾時判定）是**下一個單位**，本模組只提供欄位與
  讀寫函式，不做掃描與決策。

## 2. 資料結構

```c
/* 單一連線的 session 狀態（server.md §3.2）。 */
typedef struct {
    int      fd;            /* client socket；-1 = 空槽（未使用） */
    uint32_t user_id;       /* 登入後才有值，未登入為 0 */
    uint64_t last_recv_ms;  /* 最後一次收到任何封包的時間（CLOCK_MONOTONIC ms） */
    uint64_t next_ping_at;  /* 下次該送 OP_PING 的時間（心跳單位使用） */
    uint8_t  pending_ping;  /* 已送 PING 尚未收到 PONG 的次數 */
    uint32_t rooms_cap;     /* 房間名單容量（init 時由表寫入，join 滿載檢查用） */
    uint32_t room_count;
    uint32_t *rooms;        /* room_id 清單，容量 rooms_cap；指標由表持有 */
} session_t;

/* Worker 的 session 表：固定容量陣列 + 使用中計數。 */
typedef struct {
    uint32_t cap;        /* 槽位上限（init 時決定，之後不變） */
    uint32_t max_rooms;  /* 每筆 session 可加入的房間數上限 */
    uint32_t count;      /* 使用中的 session 數 */
    session_t *slots;    /* cap 個槽位，init 時配置 */
} session_table_t;
```

- 固定容量、配置一次、不中途擴張：Worker 的連線數上限在建站時已知
  （per_worker_cap，server.md §2.5），動態擴張沒有必要，也避免 realloc 與
  既有指標（epoll data 存的 index）失效。
- `rooms` 用 `uint32_t *` 指標而非彈性陣列：C 的彈性陣列成員不可指派，改用
  「單次 calloc 一整塊（cap 個 session_t + cap 個 room 區塊），init 時逐槽
  指向對應區塊」的配置；`rooms_cap` 讓 session 自帶容量，join 的滿載檢查
  不需回頭查表。正式 `max_rooms` 值待定（不影響介面）。
- 配置失敗（calloc 回 NULL）亦回 `SESS_ERR_ARG`，表維持未初始化狀態。

## 3. 介面規格

錯誤碼（沿用本專案 style，負值）：

```c
typedef enum {
    SESS_OK            = 0,
    SESS_ERR_ARG       = -300, /* NULL 指標、fd < 0、now_ms 無效 */
    SESS_ERR_FULL      = -301, /* 表已滿（count == cap） */
    SESS_ERR_NOT_FOUND = -302  /* 找不到對應 fd 或 room_id */
} SessionError;
```

### 3.1 生命週期

```c
/* 初始化：配置 cap 個槽位（全部 fd = -1）。cap / max_rooms 為 0 回
 * SESS_ERR_ARG。成功回 SESS_OK，*out->slots 由表持有。 */
int session_table_init(session_table_t *t, uint32_t cap, uint32_t max_rooms);

/* 釋放 slots。對未 init 的表呼叫是 no-op（slots == NULL 可安全釋放）。 */
void session_table_destroy(session_table_t *t);
```

### 3.2 新增與查詢

```c
/* 為 fd 建立新 session：user_id = 0（未登入）、last_recv_ms = now_ms、
 * next_ping_at = now_ms、pending_ping = 0、無房間。
 * 回傳槽位 index（0 .. cap-1，可作為 epoll_event.data 的指標值）；
 * 失敗回負值 SessionError。 */
int session_add(session_table_t *t, int fd, uint64_t now_ms);

/* 依 fd 線性搜尋，回傳 slot index；找不到回 SESS_ERR_NOT_FOUND。
 * 線性搜尋 O(n)：n ≤ per_worker_cap，且只在收封包路徑呼叫；
 * 若 bench 顯示熱點，之後再做 fd→index 映射（本單位不做）。 */
int session_find_fd(const session_table_t *t, int fd);

/* 依 index 取指標（呼叫端保證 index < cap）；NULL 輸入回 NULL。
 * 供 epoll 回呼用：data 存 index 時免二次搜尋。 */
session_t *session_get(const session_table_t *t, uint32_t index);
```

### 3.3 移除

```c
/* 移除 fd 對應的 session：槽位重設為空（fd = -1）、count -= 1。
 * 找不到回 SESS_ERR_NOT_FOUND。
 * 注意：只清 session 表本身；shm online_users 扣減、房間成員名單移除
 * 是呼叫端（Worker 的 session 清理流程）的責任，本模組不碰 shm。 */
int session_remove_fd(session_table_t *t, int fd);
```

### 3.4 狀態更新（供後續單位呼叫）

以下對 NULL session 均安全：`session_touch` / `session_set_user` 靜默忽略，
`session_join_room` / `session_leave_room` 回 `SESS_ERR_ARG`。

```c
/* 收到任何封包：更新 last_recv_ms = now_ms、pending_ping = 0
 * （server.md §3.3 規則 2：任何封包都是存活證明）。 */
void session_touch(session_t *s, uint64_t now_ms);

/* 登入成功：設定 user_id。 */
void session_set_user(session_t *s, uint32_t user_id);

/* 房間管理：加入 / 離開房間。
 * session_join 回 SESS_OK；已在名單內為冪等（回 SESS_OK，不重複加入）；
 * 名單已滿回 SESS_ERR_FULL。
 * session_leave 不在名單內回 SESS_ERR_NOT_FOUND，在名單內移除並回 SESS_OK。 */
int session_join_room(session_t *s, uint32_t room_id);
int session_leave_room(session_t *s, uint32_t room_id);
```

## 4. 不在本單位的範圍（明確排除）

- 心跳掃描與 `next_ping_at` 的推導（下一個 heartbeat 單位）。
- shm `online_users` 連動、房間成員名單的跨行程同步（Worker 業務層）。
- fd→index 高效映射（等 bench 數據再說）。
- session 表執行緒安全：每張表只被單一 Worker 行程執行緒存取，**不加鎖**。

## 5. 測試大綱（已依此撰寫 tests/test_session.c，全部通過）

1. init 後槽位全空、count = 0；cap = 0 回 SESS_ERR_ARG。
2. session_add 成功回遞增 index、欄位初始值正確；表滿回 SESS_ERR_FULL。
3. session_find_fd：存在的 fd 回正確 index；不存在回 SESS_ERR_NOT_FOUND。
4. session_remove_fd：count 減少、槽位可 reused、找不到回錯。
5. session_touch：更新 last_recv_ms、pending_ping 歸零。
6. session_set_user / join / leave：正常路徑 + 冪等 + 滿載 + 不存在。

## 6. 實做狀態

`server/src/session.c` 已落地，`tests/test_session.c` 13 個測試全部通過，
覆蓋 §5 大綱全部案例。與原設計的唯一落差如上 §2：`rooms` 改指標、新增
`rooms_cap`（原因見 §2 說明）。