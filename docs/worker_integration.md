# Worker 整合設計：epoll 迴圈接上業務 dispatch

對應設計：[server.md](server.md) §3.1（epoll 迴圈）、[dispatch.md](dispatch.md) §8
落差 3（本單位補上）、[packet.md](packet.md) §4.7（協定層錯誤處置）。

## 1. 定位與範圍

把已有的三塊拼起來：Worker epoll 迴圈（worker.c）、業務分派（dispatch.c）、
session 表（session.c）。完成後 server 即可透過 TCP 實際完成註冊/登入。

**納入本單位**：
1. `worker_start()` 改簽名：接收業務依賴（`DispatchCtx*`）與 session 表容量，
   內部持有並初始化 session 表。
2. client fd 事件路徑：收封包 → dispatch → 依回傳處置（保留 / 關線 + 回報）。
3. 協定層錯誤（Magic 錯、CRC 錯）：回 `OP_ERROR_RESP(PROTO_ERR)` 後關線。
4. `master.c` Worker 子行程：fork 後 `shm_attach` + `db_open`，接上新簽名。

**明確排除（後續單位）**：
- 心跳（PONG 計時、PING 發送）——封包路徑已就緒，只差 timer。
- 非阻塞增量解帧：目前 client fd 為阻塞讀，`net_recv_packet` 會湊滿整包；
  慢速客戶端送半包會卡住整個 Worker（slowloris 取捨見 §5）。
- 廣播路由、Writer、`chat-server` 主程式組裝。

## 2. 介面變更

### 2.1 worker.h

```c
/* 每 Worker 的 session 表容量：與 per_worker_cap 安全值一致
 * （server.md §2.5 的 4096）；房間名單上限 64 為預設，待業務收斂。 */
#define WORKER_SESS_CAP       4096U
#define WORKER_SESS_MAX_ROOMS   64U

typedef struct {
    int uds_fd;             /* socketpair 本端 */
    int epfd;               /* epoll fd */
    session_table_t sessions; /* 本 Worker 私有的 session 表 */
    const DispatchCtx *biz;   /* db/shm/sessions 依賴；client_fd 欄位
                               * 由迴圈逐事件覆寫，呼叫端不需維護 */
} Worker;

/* 建立 epoll 監看 uds_fd，並初始化 session 表（cap / max_rooms）。
 * biz 不可為 NULL（db/shm/sessions 三指標由呼叫端持有，Worker 只借用；
 * biz->sessions 必須與 Worker 內部表一致，見 §2.3）。
 * 成功回 0；失敗釋放已配置資源並回負值 errno 风格码。 */
int worker_start(int uds_fd, DispatchCtx *biz, Worker *out);
```

> 容量常數進標頭而非參數：per_worker_cap 由 server.md §2.5 定案為
> `min(4096, RLIMIT_NOFILE − 32)`，Worker 表容量与之对齊即可；測試不需要
> 小容量表（4096 個 slot 的 calloc 成本可忽略）。

### 2.2 worker_stop

語意不變（關 epfd/uds_fd），並銷毀 session 表；對未 start 的 Worker 仍
安全（現行測試 slice 3 依賴此冪等性）。

### 2.3 DispatchCtx 的擁有權

- `biz->db` / `biz->shm`：呼叫端（master.c 子行程或測試）配置並持有，
  Worker 只借用；Worker 不 close db、不 detach shm。
- `biz->sessions`：必填，且必須指向 `Worker.sessions` 同一張表。
  `worker_start` 校驗：若 `biz->sessions != &out->sessions` 回失敗
  （防止呼叫端誤接別張表，session 更新會靜默遺失）。
- `biz->client_fd`：Worker 每事件覆寫為當前 fd 後呼叫 dispatch；
  呼叫端初始值不影響行為。

### 2.4 master.c 連動

Worker 子行程 fork 後、`worker_start` 前：

1. `shm_attach(MASTER_SHM_NAME, &shm)`（Master 已 `shm_create`）。
2. `db_open(path, &db)` + `db_init_schema(db)`（路徑常數 `MASTER_DB_PATH`
   新增至 master.h，預設 `"./build/chat.db"`；WAL 模式多行程可並存）。
3. 組 `DispatchCtx{db, shm, sessions=NULL→由 worker_start 補}` 传入。

任一失敗：`_exit(2)`（與現行 worker_start 失敗路徑一致，Master 的事件③
死亡偵測自愈配額）。

## 3. client fd 事件處理流程

```text
epoll 事件 fd != uds_fd：
  n = net_recv_packet(fd, &hdr, payload_buf, 64KB)
  ├─ n >= 0（完整封包）：
  │    idx = session_find_fd(sessions, fd)
  │    rc  = dispatch_packet(&ctx, idx, &hdr, payload, n)
  │    ├─ DISP_OK            → 繼續（連線保留）
  │    └─ DISP_CLOSE / DISP_ERR → close_connection(fd)
  ├─ PROTO_ERR_BAD_MAGIC / PROTO_ERR_BAD_CRC：
  │    best-effort 回 OP_ERROR_RESP(PROTO_ERR, seq=0)（header 驗不过，
  │    seq 不可信，固定 0；packet.md §4.7）→ close_connection(fd)
  ├─ PROTO_ERR_TOO_LARGE / BUF_TOO_SMALL / TRUNCATED：
  │    不回包，直接 close_connection(fd)（超界封包不值得回話）
  └─ NET_ERR_EOF / NET_ERR_IO / NET_ERR_TIMEOUT：
       close_connection(fd)

close_connection(fd)：close(fd) → session_remove_fd() →
向 Master 回報 WORKER_MSG_CONNECTIONS_CLOSED（既有機制，批量計數沿用）。
```

- `session_find_fd` 回 `SESS_ERR_NOT_FOUND`（理論上不會：收 fd 時已入表；
  防禦性处理）→ 直接 close，不 dispatch、不回報（表與 fd 已不同步，
  回報反而污染 Master 配額計數——fd 从未成功入表即不屬該 Worker 配額）。
  實作上：收 fd 時 `session_add` 失敗（表满）也走同一防禦路徑：close fd、
  不回報、不 dispatch。
- 回報失敗（Master UDS 坏）→ 整個 Worker 結束，由 Master 事件③重置配額
  自愈（沿用現行行為）。

## 4. 測試大綱（tests/test_worker.c 新增 slice 7-9；舊 slice 1-6 更新接線）

環境：真 shm（獨立名稱）＋真 DB（暫時檔）＋pthread 跑 `worker_run`
（主執行緒當 Master/client 模擬端），結束時關 UDS 讓迴圈退出。

7. **註冊端到端**：派發 fd → client 送 `OP_REGISTER_REQ` → 收到
   `OP_REGISTER_RESP(status=OK, user_id=1)`。
8. **登入端到端 + 授权路由**：注册→登入收 `OP_LOGIN_RESP(OK, username)`；
   再送 server 專屬的 `OP_MSG_PUSH` → `OP_ERROR_RESP(INTERNAL_ERROR)`（已登入但不處理）。
9. **垃圾位元組**：送非封包位元組 → 收到 `OP_ERROR_RESP(PROTO_ERR)`，
   隨後 EOF（Worker 關線）；Master 端收到關闭回報 count=1。
10. 舊 slice 5 语义更新：client 送垃圾後，除了關闭回報，現在多一個
    ERROR_RESP——斷言两者都發生。

11. **垃圾輸入測試不回 PONG**（feat/server）：slice 5 與 slice 9 的測試改用
    `recv_response_quiet`——只跳過探測 PING、不回 PONG。Worker 處理完垃圾封包
    就關線，若測試端此時才回 PONG，會打到已關閉的連線（EPIPE），或觸發 RST 讓
    最後的 EOF 讀取變成 `ECONNRESET`，造成隨機失敗。這兩個測試本就不驗證心跳
    回應，故不回 PONG 不改變驗證目標。修正後連跑 40 次無失敗。

> 旧 slice 1-4、6 不送業務封包，行为不变，仅 `fork_worker` 接線更新。

## 5. 取捨

- **阻塞讀的 slowloris 風險**：一个送半包的客戶端會卡住整個 Worker 的迴圈。
  現在階段接受：心跳單位上線後，`epoll_wait` timeout 已能偵測 idle；真正的
  非阻塞增量解幀（每 fd 重組緩衝）留待壓測暴露問題後再做，屬重構而非新功能。
- **表满 defensive close 不回報 Master**：見 §3。代價是 Master 的 assigned
  計數短暫多 1（Worker 死了才由事件③自愈）；反过来，誤回報会雙扣計數、
  更難修復。
- **ERROR_RESP best-effort**：写回失败（client 已走）不改变關線结果，
  只少一個封包；不為此重试。

## 6. 實做狀態

`server/src/worker.c` 已改寫、`worker.h` 新簽名落地，`tests/test_worker.c`
10 組測試全部通過（原 6 組接線更新 + 新 slice 7-10）。與設計落差：

1. `Worker.biz` 由指標改為**值拷貝**（`DispatchCtx biz`）：呼叫端的 ctx
   常為區域變數（如 in-process 測試），存指標會懸空。
2. 收 fd 時先 `session_add` 再入 epoll；表滿則 close fd 且不回報 Master
   （§3 防御路徑的實做落地點）。
3. `db_open` 的 pragma 順序修正：`busy_timeout` 必须在 `journal_mode=WAL`
   之前（WAL 切換需獨佔鎖，未設 timeout 時併發 open 的落敗者會直接
   SQLITE_BUSY；test_master 曾因此翻車）。詳見 docs/db.md §3。
4. master.c Worker 子行程：`shm_attach` → `db_open(MASTER_DB_PATH)` →
   `db_init_schema` → `worker_start`，失敗路徑皆 `_exit(2)` 交給 Master
   事件③自愈。