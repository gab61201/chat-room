# 共用記憶體模組（`shm` 模組）

對應標頭檔與實做：[server/include/shm.h](../server/include/shm.h)、[server/src/shm.c](../server/src/shm.c)。
架構設計與取捨見 [server.md](server.md) §4.1。

本模組實做 server 各行程（Master / Worker / Writer）共用的 POSIX Shared Memory 區段，
放置**需要被所有行程讀到的全域狀態**：線上人數、聊天室總數、請求總數、登入失敗封鎖表。
連線級 session 狀態（server.md §3.2）一律留在各 Worker 行程內，**不進 shm**。

---

## 1. 記憶體佈局

```text
shm_global_t
├── lock           pthread_mutex_t（PTHREAD_PROCESS_SHARED）
├── online_users   uint32   線上人數（OP_SERVER_INFO_RESP 讀取）
├── total_rooms    uint32   聊天室總數
├── total_requests uint64   啟動以來處理的請求總數
├── account_cap    uint32   封鎖表容量（建立時決定，attach 端自動讀回）
└── accounts[]     shm_account_t × account_cap（柔性陣列，以 user_id 索引）
      ├── fail_count      uint32   累計登入失敗次數
      └── block_until_ms  uint64   封鎖到期時刻，0 = 未封鎖
```

配置大小 = `sizeof(shm_global_t) + account_cap × sizeof(shm_account_t)`。

- **Mutex**：以 `PTHREAD_PROCESS_SHARED` attr 初始化，Master 建立、所有行程 attach
  後共用同一把鎖；所有讀改操作都在鎖內完成。
- **時間基**：`CLOCK_MONOTONIC` 毫秒。同一台機器上跨行程一致，不受系統時鐘調整影響。

## 2. 生命週期 API

| 函式 | 使用端 | 行為 |
|---|---|---|
| `shm_create(name, cap, &out)` | Master | `shm_open(O_CREAT\|O_EXCL)` + `ftruncate` + `mmap`，清零後初始化 mutex。名稱已存在回 `SHM_ERR_IO`（防止重複啟動） |
| `shm_attach(name, &out)` | Worker / Writer | `shm_open(O_RDWR)` + `fstat` 取得實際大小 + `mmap`；`account_cap` 直接讀自佈局，attach 端不需要预先知道容量 |
| `shm_detach(shm)` | 各行程退出前 | `pthread_mutex_destroy` + `munmap`（**不** unlink 名稱） |
| `shm_destroy(name)` | Master 關機時 | `shm_unlink`，須在所有行程 detach 之後呼叫一次 |

名稱必須以 `/` 開頭（如 `/chat_shm`），否則回 `SHM_ERR_ARG`。

## 3. 計數器與封鎖表 API

所有操作內部持 mutex，呼叫端不需自行加鎖。

| 函式 | 說明 |
|---|---|
| `shm_inc_requests(shm)` | `total_requests += 1` |
| `shm_online_add(shm)` | `online_users += 1` |
| `shm_online_sub(shm)` | `online_users -= 1`；已為 0 時回 `SHM_ERR_UNDERFLOW` 且**不變數值** |
| `shm_record_login_fail(shm, uid)` | `fail_count += 1`；達 `SHM_BLOCK_THRESHOLD`（5）次即標記封鎖至 `now + 60s`。回傳新的事務次數 |
| `shm_is_blocked(shm, uid)` | 1 = 目前封鎖中。到期會**就地清除**（`fail_count` 歸零、解除封鎖）。回傳 0/1 |
| `shm_clear_login_fail(shm, uid)` | 登入成功時重置該帳號的失敗狀態 |

`user_id >= account_cap` 時，`record` / `is_blocked` 回 `SHM_ERR_RANGE`；
`clear` 靜默忽略。

## 4. 已定案的決策（對應 server.md §7 #7）

| 決策 | 選定 | 理由 |
|---|---|---|
| 封鎖 key | **account id（`user_id`）** | 失敗記錄發生在驗密階段，此時已查過帳號拿到 id；用 id 當陣列索引免去字串雜湊與碰撞處理 |
| 封鎖時長 | **60 秒自動解鎖** | 需求只說「錯誤 5 次封鎖」未說時長；固定時長免管理工具，到期由 `shm_is_blocked` 惰性清除（不需背景執行緒） |
| 到期清除時機 | **惰性（lazy）** | 只有被查詢的帳號會清狀態，未被查詢的過期 entries 留到下次查詢時清；無任何背景成本 |

`SHM_BLOCK_THRESHOLD` / `SHM_BLOCK_SECONDS` 為標頭檔常數，調整時重編譯即可。

## 5. 測試

[tests/test_shm.c](../tests/test_shm.c)（`make test` 中的 `test_shm`）：

- 生命週期：建立清零、attach 讀到相同狀態、重複建立失敗、attach 不存在的名稱失敗、非法參數。
- 計數器：請求累計、線上人數 add/sub 與下溢保護。
- 封鎖表：5 次達標封鎖、帳號間互相獨立、超Range 錯誤、登入成功清零、**過期封鎖就地清除**。
- **跨行程可見性**：`fork()` 出子行程 attach 同一份 shm 後修改，父行程可觀察到
  （同時覆蓋 `PTHREAD_PROCESS_SHARED` mutex 的正確性）。

## 6. 取捨

- **attach 端不需傳容量**：以 `fstat` 的檔案大小為準，Master 與 Worker 對 `account_cap`
  不會認知不一致。
- **柔性陣列以固定容量配置**：帳號池固定大小，超過容量的 `user_id` 明確報錯而非動態
  擴張——shm 大小在 create 後不可變，動態擴張會迫使所有行程重新 attach。Master 預設容量
  `MASTER_SHM_ACCOUNT_CAP = 65536U`（定義於 `server/include/master.h`，約 1 MB，對齊 16 核心
  預設連線上限並保留歷史註冊 ID 餘量）。
- **`shm_destroy` 與 detach 分離**：unlink 只移除名稱，已 mmap 的行程仍能繼續使用；
  Master 關機流程（server.md §6）因此在通知子行程結束後才 unlink，順序錯誤不會造成
  正在運作的 Worker 突然失效。