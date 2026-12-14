# Worker 業務 Dispatch 設計（server/include/dispatch.h）

對應設計：[packet.md](packet.md) §4.3（註冊/登入 wire format）、§4.7-§4.8（錯誤）、
[server.md](server.md) §3（Worker 職責）、§6（授權檢查、防暴力破解）。

## 1. 定位與範圍

Worker 收到完整封包後（`net_recv_packet()` 已負責收帧、驗 Magic、驗 CRC），
本模組依 OpCode 分派到業務處理，並負責回封包。本單位只實做：

- `OP_REGISTER_REQ` → 註冊
- `OP_LOGIN_REQ` → 登入（含 shm 封鎖表連動）
- `OP_SERVER_INFO_REQ` → 伺服器資訊（見 §3.6）
- `OP_LOGOUT` → 登出（見 §3.7）
- `OP_ROOM_LIST_REQ` / `OP_ROOM_CREATE_REQ` → 列房、建房（見 §3.8、§3.9）
- `OP_ROOM_JOIN_REQ` / `OP_ROOM_LEAVE` → 加入、離開房間（見 §3.10、§3.11）
- `OP_MSG_SEND` → 發訊息，Worker 內推播（見 §3.12）
- 其餘 OpCode → 错误回應（見 §3.3），不關連線（協定層錯誤除外）

**依賴（皆已就緒）**：`db.h`（accounts）、`shm.h`（封鎖表、total_requests）、
`session.h`（session 狀態）、`net.h`（回封包）、`protocol.h`（OpCode）。

**明確排除（後續單位）**：
- 心跳（OP_PING 發送、OP_PONG 處理、超時回收）
- 聊天室 / 訊息 / 歷史業務
- `online_users` 增減：登入成功(+1)與斷線清理(-1)分屬不同單位，為避免中間態
  不一致，**兩個邊都留給後續「session 生命週期／清理」單位一次接上**。
  本單位不碰 `online_users`。

## 2. 介面規格

```c
typedef struct {
    int             client_fd; /* 回應由net_send_packet 寫到這裡 */
    Db             *db;        /* accounts 存取 */
    shm_global_t   *shm;       /* total_requests、封鎖表 */
    session_table_t *sessions; /* 連線 session 狀態 */
    int             writer_fd; /* 落盤佇列（writer.md §2）的傳送端；< 0 = 未接 Writer */
    int             bcast_fd;  /* 跨 Worker 廣播通道的 Worker 端；< 0 = 無（broadcast.md） */
} DispatchCtx;

typedef enum {
    DISP_OK    = 0,   /* 處理完成，連線保留 */
    DISP_CLOSE = 1,   /* 協定層錯誤：已回 OP_ERROR_RESP(PROTO_ERR)，呼叫端應close */
    DISP_ERR   = -500 /* 回應寫入失敗（client 已走）：呼叫端 close 並回报 Master */
} DispResult;

/* 處理一個已驗幀的封包：更新 session 存活時間、shm total_requests += 1、
 * 依 §3 分派、必要時回封包。session_index 是該連線在 sessions 表的槽位
 * （呼叫端由 epoll data 取得）。回 DispResult。 */
int dispatch_packet(DispatchCtx *ctx, uint32_t session_index,
                    const PacketHeader *hdr,
                    const uint8_t *payload, uint32_t payload_len);
```

Payload 編解碼輔助（string 欄位 = `uint16` Big-Endian 長度 + 內容，packet.md
§4.1）為本模組私有函式，不進標頭檔。

## 3. 分派規則

### 3.1 通用前導（所有封包）

1. `session_touch(session, now)`：任何封包都是存活證明（server.md §3.3）。
   時間源：`clock_gettime(CLOCK_MONOTONIC)`（此模組是業務层，允许直接取時）。
2. `shm_inc_requests(shm)`：total_requests +1。

### 3.2 OP_REGISTER_REQ（未登入可呼叫）

1. 解 payload：`account` / `password` / `username` 三個 string。
   - 解碼失敗（欄位截斷、長度不符）→ 回 `OP_ERROR_RESP(PROTO_ERR, seq)`，
     回 `DISP_CLOSE`（封包格式错误，packet.md §4.7）。
   - 欄位合法但内容不合（空字串、超長 64/128/64 B）→ 回
     `OP_REGISTER_RESP(status=INVALID_INPUT)`，連線保留。業務失敗走 status。
2. `db_register_user()`：
   - `DB_OK` → `OP_REGISTER_RESP(status=OK, user_id)`
   - `DB_ERR_EXISTS` → `status=ACCOUNT_EXISTS`
   - 其他 → `status=INTERNAL_ERROR`

### 3.3 OP_LOGIN_REQ（未登入可呼叫）

1. 解 payload：`account` / `password`。解碼失敗同上 → `DISP_CLOSE`；
   内容不合 → `OP_LOGIN_RESP(status=INVALID_INPUT)`。
2. `db_verify_user()`：
   - `DB_ERR_NOT_FOUND`（含密碼錯）→ `status=INVALID_CREDENTIALS`。
     **不記失敗次數**：封鎖表以 user_id 為 key，不存在的帳號查不到 id、
     也無法封鎖；防爆破由「已知帳號」的失敗計數承担。
   - `DB_ERR_ARG` / `DB_ERR_IO` → `status=INTERNAL_ERROR`
   - `DB_OK`（帳密正確）：
     a. `shm_is_blocked(user_id)` 為 1 → `status=ACCOUNT_BLOCKED`，不通過。
     b. 否则 `shm_clear_login_fail(user_id)`、`session_set_user(session,
        user_id)`，取 `db_get_username()` →
        `OP_LOGIN_RESP(status=OK, user_id, username)`。
3. **密码错误时**（`db_verify_user` 回 `NOT_FOUND` 且……无法区分！）：
   見下方“記失敗次數的方式”。

### 3.4 記失敗次數的方式（設計decision，见 §5 取捨）

封鎖表以 `user_id` 為 key（shm.md §4 定案），但登入時只有 account。
若「帳密錯誤」與「帳號不存在」在 db 層不可区分（防列舉設計），Worker
就無法只对「已知帳號的密碼錯誤」記失敗。兩個选项：

- **A（採用）**：给 `db.h` 加一個**唯读查询** `db_lookup_user_id(db, account,
  *out_id)`（只回 id，不碰密码）：
  1. `db_lookup_user_id` 查无此人 → `INVALID_CREDENTIALS`（不記失敗）。
  2. 有此人 → `shm_is_blocked` 檢查封鎖（封鎖中直接回 `ACCOUNT_BLOCKED`，
     不驗證密码、不累加失敗）。
  3. 未封鎖 → `db_verify_user`：成功 → 清失敗、建 session、回 OK；
     失敗 → `shm_record_login_fail(user_id)` → 回 `INVALID_CREDENTIALS`。
- B：封鎖表改用 account 字串為 key。要改 shm 布局與既有测试，破坏面大，不採。

### 3.5 其他 OpCode

| 情境 | 回應 |
|---|---|
| 未登入（session.user_id == 0）且非註冊/登入指令 | `OP_ERROR_RESP(UNAUTHORIZED=2, seq 回顯)`，保留連線 |
| 已登入但 server 不處理的 OpCode（例如只該由 server 發出的 `OP_MSG_PUSH`） | `OP_ERROR_RESP(INTERNAL_ERROR=5, seq 回顯, message="not implemented")`，保留連線 |

### 3.6 OP_SERVER_INFO_REQ（未登入可呼叫，packet.md §4.2.1）

- 輸入：空 payload（`payload_len` 不為 0 時**忽略多餘位元組**，不視為協定錯誤，
  理由：此指令無欄位可解，嚴格檢查沒有收益）。
- 流程：持有 `shm->lock`，一次讀出 `online_users`、`total_rooms`、`total_requests`
  （同一把鎖內讀三個值，確保快照一致），解鎖後回應。
- 輸出：`OP_SERVER_INFO_RESP`，回顯 seq，payload 固定 16 bytes（Big-Endian）：
  `online_users`(u32) ＋ `total_rooms`(u32) ＋ `total_requests`(u64)。
- `total_requests` 已包含本封包（§3.1 前導先於分派執行）。
- 無失敗分支；回應寫入失敗回 `DISP_ERR`。
- 不新增 shm API：以 dispatch 內私有 helper 直接取鎖讀取。

### 3.7 OP_LOGOUT（需登入，packet.md §4.3）

- 輸入：空 payload（多餘位元組忽略，理由同 §3.6）。
- 未登入（`session.user_id == 0`）：不在白名單，回
  `OP_ERROR_RESP(UNAUTHORIZED, seq 回顯)`，連線保留（§3.5 既有規則）。
- 已登入：**不回任何封包**，回傳 `DISP_CLOSE`。收尾全部由 Worker 既有的
  `worker_close_client()` 承擔：`online_users` 減 1（持 shm 鎖）、drain、
  `close(fd)`、移除 session、向 Master 回報關閉計數。dispatch 本身不碰
  `online_users` 與 session 表，避免與 Worker 收尾重複扣減。
- 因此 `DispResult.DISP_CLOSE` 的語意擴充為「呼叫端應關閉連線」，
  不再保證已送出 `OP_ERROR_RESP`（見 dispatch.h 註解）。
- 無失敗分支。

### 3.8 OP_ROOM_LIST_REQ（需登入，packet.md §4.4）

- 輸入：`keyword`（string）。解碼失敗（含 payload 為空、長度超出）→
  `OP_ERROR_RESP(PROTO_ERR)` + `DISP_CLOSE`。`keyword` > 64 B →
  `OP_ROOM_LIST_RESP(status=INVALID_INPUT)`，連線保留。
- 流程：`db_list_rooms(keyword, cap = DISP_ROOM_LIST_MAX)`。
- 輸出：`OP_ROOM_LIST_RESP`，回顯 seq：`status`(u16) ＋ `room_count`(u32) ＋
  每房 `room_id`(u32)、`name`(string)、`member_count`(u32)、`is_private`(u8)。
  DB 錯誤 → 只帶 `status=INTERNAL_ERROR`（client 在 status ≠ 0 時不再讀後續欄位）。
- `DISP_ROOM_LIST_MAX = 200`：每房最多 4+2+64+4+1 = 75 B，200 房約 15 KB，
  遠低於 64 KB 上限（packet.md §4.1）。超過時依 id 遞增截斷，使用者可用
  `keyword` 縮小範圍。
- **`member_count` 目前恆為 0**：成員數是連線期暫態，等房間成員單位
  （4b 之後的跨 Worker 成員統計）補上。

### 3.9 OP_ROOM_CREATE_REQ（需登入，packet.md §4.4）

- 輸入：`name`(string) ＋ `is_private`(u8) ＋ `password`(string)。解碼失敗 →
  `OP_ERROR_RESP(PROTO_ERR)` + `DISP_CLOSE`。
- 內容檢查（失敗回 `OP_ROOM_CREATE_RESP(status=INVALID_INPUT)`，連線保留）：
  `name` 空或 > 64 B；`is_private` 不是 0/1；`password` > 128 B；
  `is_private = 1` 且 `password` 為空。公開房間帶非空密碼時**忽略密碼**
  （寬鬆接收，db 層已定義）。
- 流程：`db_create_room()`：
  - `DB_OK` → `status=OK` ＋ `room_id`(u32)；並在 shm 鎖內 `total_rooms += 1`。
  - `DB_ERR_EXISTS` → `status=ROOM_NAME_EXISTS`（4），`total_rooms` 不變。
  - `DB_ERR_ARG` → `status=INVALID_INPUT`；其他 → `status=INTERNAL_ERROR`。
- 建房者**不會自動加入**房間，需另送 `OP_ROOM_JOIN_REQ`（單位 4b）。
- `total_rooms` 只在建房時累加；伺服器重啟後的初值由 `master_start()` 啟動播種
  （server.md §2.1，4c 已補上），不在 dispatch 內處理。

### 3.10 OP_ROOM_JOIN_REQ（需登入，packet.md §4.4）

- 輸入：`room_id`(u32) ＋ `password`(string)。解碼失敗 → `OP_ERROR_RESP(PROTO_ERR)`
  + `DISP_CLOSE`。
- 流程（失敗皆回 `OP_ROOM_JOIN_RESP(status)`，只帶 status，連線保留）：
  1. `db_get_room()`：`DB_ERR_NOT_FOUND` → `ROOM_NOT_FOUND`(5)；其他錯誤 →
     `INTERNAL_ERROR`。
  2. 私人房間：`password` 為空 → `ROOM_PASSWORD_REQUIRED`(6)；
     `db_verify_room_password()` 回 `DB_ERR_BAD_PASSWORD`（或 `DB_ERR_ARG`，
     即密碼 > 128 B）→ `ROOM_PASSWORD_WRONG`(7)。公開房間忽略 `password`。
  3. `session_join_room()`：已是成員為冪等（回成功、不重複）；session 房間清單
     已滿（`SESS_ERR_FULL`）→ `INTERNAL_ERROR`（packet.md §4.8 無專屬碼，視為
     資源上限；待協定補碼時改）。
- 輸出：`OP_ROOM_JOIN_RESP`：`status=OK`(u16) ＋ `member_count`(u32)。
- **`member_count` 為本 Worker 視角**：數本 Worker session 表中含該房的連線數
  （含剛加入者，故 ≥ 1）。跨 Worker 的全域成員數需要另一個單位（每房計數放 shm；單位 7 的廣播不含此項）
  才能正確；此處不假裝精確。

### 3.11 OP_ROOM_LEAVE（需登入，packet.md §4.4）

- 輸入：`room_id`(u32)，payload 不足 4 B → `PROTO_ERR` + `DISP_CLOSE`。
- 流程：`session_leave_room()`。**無回應封包**（伺服器靜默確認）；本來就不是
  成員或房間不存在皆靜默忽略，回 `DISP_OK`。
- 連線關閉時 session 槽位整個重置，房間清單隨之釋放，不需逐房退出。

### 3.12 OP_MSG_SEND（需登入，packet.md §4.5）

- 輸入：`room_id`(u32) ＋ `content`(string ≤ 4096 B)。解碼失敗 →
  `OP_ERROR_RESP(PROTO_ERR)` + `DISP_CLOSE`。
- 檢查順序（失敗回 `OP_MSG_ACK(status)`，只帶 status，連線保留）：
  1. `content` 為空或 > 4096 B → `INVALID_INPUT`(9)。
  2. 發送者 session 不在該房間（含房間不存在）→ `NOT_ROOM_MEMBER`(8)。
- 成功流程（順序是刻意的：**先入佇列、成功才推播與 ACK**）：
  1. `server_ts_ms` = `CLOCK_REALTIME` 的 Unix epoch 毫秒（packet.md §4.1 時間戳）。
  2. `db_get_username()` 取發送者顯示名；失敗 → `INTERNAL_ERROR`(10)。
  3. **投遞落盤佇列**（`ctx->writer_fd >= 0` 時）：`writer_send()` 送出
     `{room_id, sender user_id, server_ts_ms, content}`。
     - `WRITER_ERR_FULL` → `OP_ERROR_RESP(QUEUE_FULL=3, "write queue full")`
       （packet.md §4.7，回顯 seq）；**不推播、不回 ACK**，連線保留。
     - 其他錯誤 → `OP_MSG_ACK(status=INTERNAL_ERROR)`，同樣不推播。
     - `ctx->writer_fd < 0` 表示未接 Writer（單元測試或尚未接線），略過這一步。
  4. 對**本 Worker** session 表中**其他**連線（槽位 ≠ 發送者、`fd >= 0`、房間清單含
     該房）送 `OP_MSG_PUSH`（seq=0）：`room_id`(u32) ＋ `sender_name`(string) ＋
     `server_ts_ms`(u64) ＋ `content`(string)。**不推回發送者**（client 以 ACK 的
     `server_ts_ms` 自行顯示，見 feat/client 的 docs/client_app.md §3）；同一使用者
     的其他連線視為不同連線，照推。
  5. 回 `OP_MSG_ACK`：`status=OK`(u16) ＋ `server_ts_ms`(u64)，回顯 seq。
- **為何先入佇列再推播**：若先推播後才發現佇列滿，會出現「對方已看到、發送者卻被告知
  失敗」的矛盾（發送者重送會造成重複）。先入佇列則 ACK 的語意單純：「已受理，
  既會送達也會落盤」。代價：入佇列成功但推播中途失敗的對端只是漏收，與 best-effort
  推播一致。
- **推播為 best-effort**：某個對端寫入失敗只略過該對端，不影響 ACK、不從這裡
  關閉它的連線（該連線自己的 epoll 事件會偵測並走既有關閉流程）。
- **跨 Worker 廣播**：本地推播之後，同一份 payload 以 `MSG_DONTWAIT` 送到廣播通道
  （`ctx->bcast_fd >= 0` 時），由 Master 轉給其他 Worker；見 [broadcast.md](broadcast.md)。
  接收端的房內推播是 `dispatch_deliver_push()`。落盤佇列由 Master fork 的 Writer 消化
  （writer.md §8）。
- **已知取捨**：對端以阻塞 `send` 寫入，慢消費者可能拖住整個 Worker 迴圈（與
  worker_integration.md §5 的阻塞讀同類風險，壓測後再改非阻塞寫）。

> 真封包層的協定錯誤（Magic、CRC、未知 OpCode 的帧）由 `net_recv_packet()`
> 在進 dispatch 之前擋下，呼叫端直接關連線；不经过本模組。

### 3.13 OP_HISTORY_REQ（需登入，packet.md §4.6）

- 輸入：`room_id`(u32) ＋ `limit`(u32)。payload 不足 8 B → `OP_ERROR_RESP(PROTO_ERR)`
  + `DISP_CLOSE`。
- `limit` 正規化：`0` → 預設 50；`> 200` → 夾到 200（packet.md：上限 200 筆）。
- 檢查（失敗回 `OP_HISTORY_RESP(status)`，只帶 status，連線保留）：
  1. 發送者 session 不在該房間（含房間不存在）→ `NOT_ROOM_MEMBER`(8)，與 `OP_MSG_SEND`
     一致：沒加入就看不到內容。
  2. `db_load_history()` 失敗 → `INTERNAL_ERROR`(10)。
- 成功回應：`status=OK`(u16) ＋ `room_id`(u32) ＋ `count`(u32) ＋ `count` 筆
  （`sender_name`(string) ＋ `server_ts_ms`(u64) ＋ `content`(string)），**舊 → 新**。
- **整包 ≤ 64 KB**（`PROTO_MAX_PAYLOAD`）：資料庫取回「最新 limit 筆」後，從**最舊**的
  開始捨棄直到放得進；`count` 回報實際筆數。留下的永遠是最新的連續一段，client 要更早的
  需另行分頁（協定目前不支援，列為已知限制）。
- 不經 Writer（server.md §5）：Worker 以自己的 DB 連線直接讀。Writer 批次尚未提交的
  訊息暫時查不到（最多數十毫秒），這是批次落盤的已知取捨。
- 無房內成員狀態變動、不推播。

## 4. 回應封包格式（packet.md §4.3、§4.7）

- `OP_REGISTER_RESP`：`status` (u16) ＋ `user_id` (u32，status=0 时)。
- `OP_LOGIN_RESP`：`status` (u16) ＋ `user_id` (u32) ＋ `username` (string)，
  status=0 时后两者有效；失敗时只带 status。
- `OP_ERROR_RESP`：`error_code` (u16) ＋ `message` (string ≤ 256 B)。
- 所有回應回顯请求封包的 `seq`。

## 5. 取捨

- **封鎖檢查放在密码驗證之前**（方案 A 流程 2）：封鎖中的帳號連密碼都不
  驗證，省一次 crypt、也符合「封鎖即拒絕服務」語意。代價是登入路徑多一次
  DB 查询（lookup + verify 两次 SELECT），登录低频，可接受。
- **未知帳號不計失敗**：攻擊者用不存在的帳號爆破不會觸發封鎖，但也不會
  造成任何損害（驗證必失敗）；已知帳號爆破才會被 5 次/60s 封鎖擋住。
- **未實做 OpCode 回 INTERNAL_ERROR 而非關連線**：開發階段 client 工具鏈
  先到位時，逐指令开放不会误伤；上线前若要求嚴格，可改為 PROTO_ERR 關線
  （待定案，不影響本單位測試）。

## 6. 測試大綱（tests/test_dispatch.c）

測試手法：`socketpair` 一端当 client（呼叫端），一端给 DispatchCtx；
真 DB（暂时档）＋真 shm（`shm_create` 独立名称）＋真 session 表。
每個測試用 helper 读回回應封包並解碼比對 status。

1. 註冊成功：回 status=OK + user_id=1；同帳號再註冊回 ACCOUNT_EXISTS。
2. 註冊 payload 截斷（string 長度超出實際位元組）→ ERROR_RESP(PROTO_ERR) +
   DISP_CLOSE。
3. 註冊空帳號 / 超長帳號 → REGISTER_RESP status=INVALID_INPUT，連線保留。
4. 登入成功：status=OK + user_id + username；session.user_id 同步更新。
5. 密码错误：status=INVALID_CREDENTIALS；shm fail_count 累加 1。
6. 連錯 5 次后第 6 次：status=ACCOUNT_BLOCKED；期間正确密码也进不去。
7. 未知帳號登入：INVALID_CREDENTIALS，不 crash、不記失敗。
8. 未登入送 OP_MSG_SEND → ERROR_RESP(UNAUTHORIZED)，seq 回顯，連線保留。
9. 已登入送 OP_ROOM_LIST_REQ → ERROR_RESP(INTERNAL_ERROR)，連線保留。
10. 每個封包 total_requests +1。

## 7. 連動修改（本單位一併做）

- `db.h/db.c`：新增 `db_lookup_user_id()`（方案 A 所需，規格：
  成功回 DB_OK + id；無此人回 DB_ERR_NOT_FOUND；參數錯回 DB_ERR_ARG）。
  同步更新 `docs/db.md` §4 與測試。
## 8. 實做狀態

`server/src/dispatch.c` 已落地，`tests/test_dispatch.c` 8 組測試全部通過
（覆蓋 §6 大綱）。與設計落差：

1. 測試手法：`send_req()` helper 同時負責「送請求 + 在 server 端
   `net_recv_packet` + 呼叫 dispatch」，模擬真實 Worker 路徑；截斷測試
   直接断言 `DISP_CLOSE` 回傳值。
2. 登入成功但 `db_get_username` 失敗時回 INTERNAL_ERROR，session 已寫入
   user_id（不影響安全性：後續授權檢查仍看 user_id，用戶可重登）。
3. 本單位尚未接進 `worker.c` 的 epoll 迴圈（client 位元組目前仍丢弃）；
   接線是下一個「Worker 整合」單位的範圍。

### 8.1 OP_SERVER_INFO_REQ 單位（feat/server）

`handle_server_info()` 已落地，`tests/test_dispatch.c` 新增
`test_server_info_unauthenticated`：未登入呼叫即得 16 bytes 回應、seq 回顯、
`online_users` / `total_rooms` / `total_requests` 與 shm 一致（`total_requests`
含本封包），連續呼叫連線保留。與設計無落差。

### 8.2 OP_LOGOUT 單位（feat/server）

`dispatch.c` 在授權檢查通過後對 `OP_LOGOUT` 回 `DISP_CLOSE`、不回封包；
`tests/test_dispatch.c` 新增 `test_logout`（未登入 → UNAUTHORIZED 且連線保留；
已登入 → `DISP_CLOSE`、client 端讀到 EOF、dispatch 不自行扣 `online_users`）。
`dispatch.h` 的 `DISP_CLOSE` 註解同步更新。與設計無落差。`online_users` 減 1
與 Worker 端整合由既有 `worker_close_client()` 負責，尚未新增 Worker 層
logout 專屬測試（`test_worker` 目前不穩定，見 8.1 後記）。

### 8.3 房間列表與建房單位（feat/server 4a）

`handle_room_list()` / `handle_room_create()` 已落地，`tests/test_dispatch.c`
新增 `test_room_requires_login`、`test_room_create`、`test_room_list`，覆蓋 §3.8、
§3.9 全部分支（含 `total_rooms` 累加與重名不累加、關鍵字過濾、PROTO_ERR 關線）。
與設計落差：無。已知缺口：`member_count` 恆為 0、`total_rooms` 重啟後未從 DB 播種
（4c）。

### 8.4 加入／離開房間單位（feat/server 4b）

`handle_room_join()` / `handle_room_leave()` 已落地，`tests/test_dispatch.c` 新增
`test_room_join`、`test_room_join_session_full`、`test_room_leave`、
`test_room_join_leave_require_login`，覆蓋 §3.10、§3.11 全部分支（含冪等加入、
私人房密碼 REQUIRED/WRONG、session 房間清單已滿、離開無回應、PROTO_ERR 關線）。
與設計落差：無。已知缺口：`member_count` 僅為本 Worker 視角（待單位 7）；
房間清單已滿暫用 `INTERNAL_ERROR`（協定無專屬碼）。

### 8.5 OP_MSG_SEND 單位（feat/server 5）

`handle_msg_send()` 已落地，`tests/test_dispatch.c` 新增 `test_msg_send_checks`
（非成員、空 / 超長 / 恰好 4096 B 內容、PROTO_ERR 關線）與
`test_msg_send_pushes_to_room`（ACK 時間戳、不推回發送者、同房兩連線收到相同
push、他房連線無事件、對端消失仍成功）。與設計落差：無。
連動修改：兩個把 `OP_MSG_SEND` 當「已登入但未實做」的測試
（`test_dispatch.c` 的 `test_unauthorized_and_unimplemented`、`test_worker.c`
的 login e2e）改用仍未實做的 `OP_HISTORY_REQ`，worker_integration.md 同步。

### 8.6 OP_HISTORY_REQ 單位（feat/server 8）

`handle_history()` 已落地（§3.13）。測試（`test_dispatch`）：基本順序與 `limit` 取最新 N 筆、
空房間回 count 0、`limit` 0→50 與 >200→200、非成員／不存在房間→`NOT_ROOM_MEMBER`、payload
過短→`PROTO_ERR`+`DISP_CLOSE`、未登入→`UNAUTHORIZED`、30 筆 4 KB 訊息時整包 ≤ 64 KB 且保留
**最新** 15 筆。`test_server_main` 的黑箱測試另以真 TCP 輪詢歷史直到 Writer 提交可見。

連動：「已登入但不處理」的探測改用只該由 server 發出的 `OP_MSG_PUSH`（`test_dispatch`、
`test_worker`、worker_integration.md 同步），因為已沒有未實做的 C→S 請求。

已知限制：訊息被截到 64 KB 時，client 無法往更早分頁（協定無游標）；Writer 尚未提交的
訊息短暫查不到。
