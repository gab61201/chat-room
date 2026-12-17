# Server 設計（Master-Worker 多行程架構）

本文件描述 `chat-server` 的行程架構、IPC 機制、心跳與 session 管理、寫入路徑，
以及各項設計取捨與**待實做時定案的決策清單**。

封包的 wire format（Header 欄位、OpCode、Payload 序列化）不在本文件，見 [packet.md](packet.md)。
專案總覽與建置測試見 [../README.md](../README.md)。

---

## 1. 行程架構總覽

Master 啟動時 fork 出三類行程，各司其職：

| 行程 | 數量 | 職責 | 明確**不做**的事 |
|---|---|---|---|
| **Master** | 1 | `accept()` 新連線、`SCM_RIGHTS` least-assigned 派發 client fd、廣播路由、攔截 signal 做 graceful shutdown | 不 read/write 任何 client 位元組、不碰業務邏輯、不碰 SQLite |
| **Worker** | N = CPU 核心數（`sysconf(_SC_NPROCESSORS_ONLN)`，可由啟動參數覆蓋） | 各自 `epoll` 監看一批 client fd 與一條 UDS，負責封包解析、業務邏輯、回應、推播、心跳探測；每 Worker 連線上限見 §2.5 | 不直接寫 SQLite（改投寫入佇列） |
| **Writer** | 1 | 獨佔 SQLite 連線，消化寫入佇列，批次 `INSERT + COMMIT` | 不接 client 連線、不處理廣播 |

派工關係：

```text
client ──TCP──> Master.accept() ──SCM_RIGHTS(fd)──> Worker_i
                                                       │
                                                       ├─ epoll 迴圈：read 封包 → 業務 → write 回應
                                                       ├─ UDS ──> Master（廣播路由）
                                                       └─ UDS ──> Writer（寫入佇列）
```

每個 Worker 內部的 `epoll` 同時監看三類 fd：自己的 client fd 集合、連往 Master 的 UDS、
（Writer 的 UDS 由 Writer 自己監看）。

---

## 2. Master

### 2.1 啟動流程

1. 建立 `listen_fd`（`SO_REUSEADDR`）。
2. `shm_open` + `mmap` 初始化 Shared Memory，取得 `PTHREAD_PROCESS_SHARED` mutex（見 §4.1）。
3. 為每個 Worker 建立一對 `socketpair(AF_UNIX, SOCK_STREAM)`。
4. `fork()` 出 N 個 Worker 與 1 個 Writer；子行程關掉不屬於自己的 fd。
5. 進入 Master 的 `epoll` 迴圈，只監看 `listen_fd`、N 個 UDS、signal fd。

**啟動播種（feat/server 4c）**：`master_start()` 在 `shm_create` 之後、fork Worker
**之前**，短暫開一條 DB 連線（`MASTER_DB_PATH`），`db_init_schema` 後以
`db_count_rooms` 取得既有房間數寫入 `shm->total_rooms`，隨即關閉。這是「Master
不碰 SQLite」的**唯一例外**：只發生在啟動、尚無任何連線與 Worker 時，且連線在
fork 前已關閉（SQLite 連線不可跨 fork 持有），Master 執行期仍不持有 DB。播種
失敗（DB 開不了）讓 `master_start` 回 `-EIO`，因為 Worker 也會因同一原因無法
啟動。伺服器重啟後 `OP_SERVER_INFO_RESP.total_rooms` 因此與 DB 一致。

**Writer 行程（feat/server 6c-2）**：`master_start()` 在 fork Worker 之前先 fork Writer，
並建立 Worker 共用的 `SOCK_SEQPACKET` 佇列；`master_stop()` 先回收 Worker、再讓 Writer
見 EOF 排空後回收。fork／關閉順序與限制見 [writer.md](writer.md) §8。

**實做狀態**：`server/src/master.c` 已提供 `master_start()` / `master_pick_worker()` /
`master_run()` / `master_stop()`（`tests/test_master.c`）：listen socket、`signalfd(SIGINT|SIGTERM)` +
epoll 迴圈、收 signal 後 graceful shutdown（退場前 drain signalfd：Linux 在 close 時會把未讀
的 siginfo 還回 pending set，不讀就會污染下一個 Master 實體的 signalfd）。shm 初始化已完成：
`master_start()` 以 `shm_create("/chat_shm", 1024)` 建立區域並持於 `Master.shm`，`master_stop()` 則
`shm_detach()` + `shm_destroy()` 释放（名稱以 `MASTER_SHM_NAME` /
`MASTER_SHM_ACCOUNT_CAP` 定義於 `master.h`）。fork 派工已完成：`master_start()` 新增
`n_workers` 參數（`<= 0` 表自動，取 `sysconf(_SC_NPROCESSORS_ONLN)`，§2.5），每條
Worker 一對 `socketpair`（parent 不持有 peer 端，否則 Worker 死亡時永遠不會出現 EOF），
子行程只保留自己那端並跑 `worker_run()`；`master_stop()` 關閉全部存活 Worker 的 UDS
master 端讓 Worker 因 EOF 退出，再以阻塞 `waitpid` 回收（Worker 卡死時應該暴露而非被超時
掩蓋）。**fd 派發與配額已完成（§2.4-§2.6）**：`master_start()` 新增 `per_worker_cap` 參數
（`<= 0` 表自動，取 `min(4096, RLIMIT_NOFILE − 32)`）；`master_run()` 派發時以
`master_pick_worker()`（least-assigned + `rr_next` tie-break）選 Worker，`sendmsg(SCM_RIGHTS)`
派 fd 後.close 自己那份；Master 維護 `assigned[]`，Worker UDS master 端全部入 epoll：
事件②（`WORKER_MSG_CONNECTIONS_CLOSED`）扣配額、事件③（EOF/硬錯誤）重置配額並標記
死亡（pid 留給 `master_stop` 統一回收，Worker 重生留待後續單位）；全員額滿時將
`listen_fd` 移出 epoll（靠 backlog 擋新連線），計額回落後重新加回。跨 Worker 廣播路由
（[broadcast.md](broadcast.md)）、Worker 業務派發（[dispatch.md](dispatch.md)）與獨立
Writer 批次寫入（[writer.md](writer.md)）均已完成整合。

### 2.2 派發的是 fd，不是封包資料

`SCM_RIGHTS` 傳遞的是「一條已建立 TCP 連線的描述符」，不是封包內容。派發完成後 Master
就**再也不 read 這條連線的任何位元組**：

| 動作 | 誰做 |
|---|---|
| `accept()` 新連線 | Master |
| 決定派給哪個 Worker（§2.6 least-assigned） | Master |
| **read 封包、解 header、驗 CRC** | **Worker**（`net_recv_packet()`） |
| 業務邏輯、查房間、組回應 | Worker |
| `write()` 回應給 client | Worker |

Master 對 `OP_LOGIN_REQ` 或任何指令內容**零知識**。這是 prefork + fd-passing 相對
「Master 讀完再轉傳」的核心效益：省掉一次 user-space copy 與 syscall 往返，
Master 也不會成為吞吐瓶頸。

### 2.3 不採「Master 統一收封包再派給 Worker」

經典的 front-end / back-end 分離模型（Master 讀完封包、把請求交給 Worker 處理）對本需求
是**反向優化**：

| | 現設計（fd 派發） | Master 統一收封包 |
|---|---|---|
| 誰的 syscall 扛量 | N 個 Worker 分攤 read/write | 全部集中在 Master |
| Master 角色 | 只 accept + 派 fd，迴圈極輕 | 讀全部封包 + 解析 + 寫回全部回應 |
| 瓶頸 | 廣播時的扇出點 | 所有 inbound + outbound 流量 |
| 單點故障 | Master 掛了只是不能收新連線 | Master 掛了整個服務掛 |

Prefork 的全部意義就是把 socket I/O 攤到多核心，這個模型把它收回單一行程，等於自己拆掉
架構的立足點；而且它**也解決不了廣播**——Master 還是要 write 每一個推播對象。

### 2.4 fd 派發的失敗路徑（已定案：Master 配額制）

`SCM_RIGHTS` 的寫入在 Worker 忙碌時可能額滿；而 fd 一經送出，Master 就不再持有它
（注意：`SCM_RIGHTS` 是**複製** fd，Master 技術上可以選擇自己留一份）。

Worker 拒收（例如已達單行程連線上限）時若沒有歸還機制，這條連線會直接洩漏。
兩個可選方向：

- **A**：定義明確的拒絕訊號，讓 Worker 把 fd 歸還給 Master `close()`。
- **B**：改由 Master 自己控管每 Worker 配額（Master 已知派過幾個），無條件相信 Worker，
  Worker 端不設上限。

**決策：採 B**。理由：

- A 的歸還路徑本身會失敗（Worker 收到 fd 後才發現額滿、歸還途中 Worker 掛了），
  洩漏只是從「派發時」搬到「歸還時」；B 把決策點全部留在 Master 單點，沒有分布式一致性問題。
- 「派發前問 Worker 要現在幾條連線」不可行：查詢到派發之間有 TOCTOU 空檔，且每條
  新連線多一次 UDS 往返，把派發吞吐砍半。

#### Master 計數器的同步規則

Master 維護 `assigned[N]`（每 Worker 當前配額占用），**不查詢 Worker，只靠三個事件同步**：

| 事件 | `assigned[i]` 變化 | 如何得知 |
|---|---|---|
| ① 派 fd 給 Worker i | +1 | Master 自己派發時累加 |
| ② Worker i 回報「連線關閉」 | -n（可批次合併） | 既有 UDS IPC 消息搭便車：Worker 本就需要在連線關閉時通知 Master（shm `online_users` 減 1、房間成員名單更新），同一條消息攜帶關閉計數即可，非新增協議 |
| ③ Worker i process 死亡 | 重置為 0 | Master epoll 監看每條 Worker UDS，讀到 EOF/`EPOLLHUP` 是 process 死亡的確定性信號；該 Worker 手上所有連線隨process 死亡，重置是事实而非估算 |

Worker 侧連線關閉的三個時機（client 送 FIN、心跳判定死連線、shutdown）都走事件②；
若 Worker 自己的 fd 表真被填滿（配額已擋住，理論上不應該），close 該 fd 並经事件②
通知 Master 減數，語意是「配額同步」而非「歸還」。

**關鍵性質**：計數器的定位是 admission control / 負載均衡的依據，**不是正確性來源**：

- 高估 → 少派給這個 Worker，僅影響負載公平；
- 低估 → Worker 端 fd 表上限 + 事件②的通知會把它拉回；
- 派發瞬間 client 恰好斷開的 ±1 競態無害；
- 事件③保證計數器不會永久漂移：没有任何路徑能讓它錯下去。

---

### 2.5 Worker 數與每 Worker 連線上限（已定案）

**N = CPU 核心數**（`sysconf(_SC_NPROCESSORS_ONLN)`，可由啟動參數覆蓋）。I/O 型
workload 的 prefork 模型不需要超過核心數的 Worker。

**per_worker_cap = `min(4096, RLIMIT_NOFILE − 32)`**，即 §2.4 配額制中 `assigned[i]`
的比較基準。兩個數各管一種失败模式，缺一不可：

| 失敗模式 | 由谁挡住 |
|---|---|
| 部署環境 rlimit 小（如 1024） | `rlimit − 32` → cap≈992，Worker 不會 `EMFILE` |
| rlimit 大（如 524288）+ 連線风暴 | 4096 → Master 停派，listen backlog 挡新連線 |

只用 `rlimit − 32` 会让配额制在大 rlimit 环境下名存实亡：accept 风暴一路灌进单个
Worker，直到 kernel 記憶體先 OOM（52 万条 idle 連線 × ~20KB ≈ 10GB/Worker），死法比
拒绝连线更难看。32 是固定开销余量（Master UDS + Writer UDS + SQLite read conn +
epoll + signalfd + 预留）。

**4096 的定位**：需求目标 ≥100 併發下有 40 倍余量，此阶段 cap 的角色纯粹是保险丝，
精确值不重要、方向（宁小勿大）重要。它**不是最终答案**：

- 每连线成本需实测定：idle 連線成本几乎全在 kernel TCP buffer（预期 10~30KB/条，
  busy 随窗口成长到数百 KB）。
- 最终值由 `chat-bench` 扫参决定：`cap = min(cap_ram, rlimit − 32, 效能拐点)`，
  其中 `cap_ram = RAM × 0.5 ÷ N ÷ 每连线成本`，拐点来自连线数扫描（100 → 1k → 4k
  → …）的 p99 latency 劣化点。cap 届时做成启动参数。

### 2.6 派工選擇規則（已定案：least-assigned + 輪詢指標 tie-break）

Master 派 fd 時不走固定順序輪轉，而是挑 `assigned[i]` 最小的 Worker（計數器同步
規則見 §2.4），數值並列時用既存的輪詢指標 `rr_next` 決定：從 `rr_next` 起向前掃描、
先遇到者贏，派完令 `rr_next = (best + 1) % N`。

三個性質：

- 冷啟動（計數全 0、尚無關閉通知）時派發序列等價於純輪詢；
- 連線批次關閉（事件②）時立即回填計數掉下去的 Worker，而非沿死指標繼續派；
- 配額檢查退化為一行：`min(assigned[i]) >= per_worker_cap` 等價於全員額滿，此時
  停派、由 listen backlog 擋新連線（§2.5「Master 停派」）。

代價是 O(N) 掃描（N = 核心數），對比每次派發的 `accept()` + `sendmsg(SCM_RIGHTS)`
兩次 syscall 可忽略不計。計數 stale（關閉通知批次合併）只影響選擇公平性、不影響
正確性，理由同 §2.4「關鍵性質」。

---

## 3. Worker

**實做狀態（骨架）**：`server/src/worker.c` 已提供 `worker_start()` / `worker_run()` /
`worker_stop()`（`tests/test_worker.c`）。UDS 可讀時以 `recvmsg` 收取 Master 經 SCM_RIGHTS 派發的
client fd，加入同一個 epoll 監看；client fd 讀到 EOF（或硬錯誤）
即 close，並借同一條 UDS 向 Master 回報關閉計數（§2.4 事件②，訊息格式見
`server/include/ipc.h` 的 `worker_msg_t`）；UDS 對端關閉（Master 關機或死亡）即乾淨
退出。通知失敗時 Worker 直接結束，由 Master 的事件③重置配額自愈。收到的 client
位元組目前一律丟棄；封包解析、業務邏輯、心跳 deadline 與 client fd 表留待後續單位。
Master 端的派發與配額計數（§2.4-§2.6）已落地，見 §2 實做狀態。

### 3.1 epoll 迴圈

每個 Worker 維護一張 client fd 表，並在**每次迴圈前重算最短 deadline**：

```text
timeout = min(各連線的 next_ping_at 與 now 的差值, 預設上限)
evts = epoll_wait(epfd, ..., timeout)
```

- 收到 I/O 事件 → `net_recv_packet()` → 業務 dispatch → `net_send_packet()` 回應。
- `timeout` 到期但沒有 I/O 事件 → 掃過期連線，送心跳（見 §3.3）。
- UDS  readable → 處理來自 Master 的廣播，或 Worker 間的 IPC 訊息。

### 3.2 連線 session 狀態

每筆連線在**所屬 Worker 的行程內存內**維護：

| 欄位 | 型別 | 說明 |
|---|---|---|
| `fd` | `int` | client socket |
| `user_id` | `uint32` | 登入後才有值，未登入為 0 |
| `rooms` | 集合 | 已加入的 `room_id` 清單 |
| `last_recv_ms` | `uint64` | 最後一次收到任何封包的時間 |
| `next_ping_at` | `uint64` | 下次該送 `OP_PING` 的時間 |
| `pending_ping` | `uint8` | 已送 PING 但尚未收到 PONG 的次數 |

**這份狀態不進 Shared Memory。** shm 只放全域計數器與封鎖表（§4.1），因為它們需要被
所有行程讀到；而 session 是「誰持有這條 fd」的私有知識，只有 owner Worker 需要，
放 shm 只會徒增同步成本。

### 3.3 心跳與 session 回收

Wire format（`OP_PING` 為 S→C、`OP_PONG` 為 C→S、雙方 payload 皆空、seq 皆 0）見
[packet.md](packet.md) §4.2.1。此處只述 server 側實做。

**為什麼由 server 主動探測**：session、房間成員名單、shm 的 `online_users` 計數器全部
掛在 server 側。半開連線（用戶無預警拔網路、NAT 逾時、process 被 `kill -9`）不會送
FIN，server 只能靠「主動探測無回應」才抓得到；若被動等 Client 送 PING，死連線永遠不會
被清掉，session 與 `online_users` 都會洩漏。

Worker 已經是 `epoll` 迴圈，加一條 timer 掃過期連線成本極低，不需要額外 thread。

**參數（預設值，實做時可調）**：

| 參數 | 端 | 預設 | 說明 |
|---|---|---|---|
| `PING_INTERVAL` | Server | 30 s | 每條連線兩次 PING 的間隔 |
| `PONG_MISS_LIMIT` | Server | 2 | 連續 miss 幾次 PONG 即判定死連線 |
| `CLIENT_IDLE_TIMEOUT` | Client | 90 s（3 × `PING_INTERVAL`） | Client 側判死閾值，見 packet.md §4.2.1 |

**流程**：

1. 到點的連線送 `OP_PING`，`pending_ping += 1`，重排 `next_ping_at`。
2. 收到 `OP_PONG` → `pending_ping = 0`。收到**任何**來自該連線的封包都算存活證明，
   一併清零並更新 `last_recv_ms`。
3. `pending_ping > PONG_MISS_LIMIT` → `close()` 連線，並執行 session 清理：
   - 從所有 `rooms` 的成員名單移除該 `user_id`；
   - shm `online_users` 減 1（需持 mutex）；
   - 可選：通知同房間成員（預設**不**通知，見 packet.md §4.2.1 取捨）。

### 3.4 與 Client 側的分工

Server 主動探測覆蓋「client 死掉」，但**覆蓋不了「server 死掉」**——此時 client 只是
收不到東西，無法據此判斷。所以 Client 側另設 `CLIENT_IDLE_TIMEOUT`：收到任何位元組就
重設計時器，超時即認定斷線、關閉 fd 並重連（重連後需重新登入，不假設 server 保留
session）。兩者是互補關係，不是擇一。

---

## 4. IPC

### 4.1 POSIX Shared Memory

`shm_open` + `mmap`，互斥鎖用 `PTHREAD_PROCESS_SHARED` attr 初始化，讓所有行程都能 lock。

| 共用狀態 | 型別 | 用途 |
|---|---|---|
| `online_users` | `uint32` | 線上人數，供 `OP_SERVER_INFO_RESP` 讀取 |
| `total_rooms` | `uint32` | 聊天室總數 |
| `total_requests` | `uint64` | 啟動以來處理的請求總數 |
| 登入失敗封鎖表 | 陣列 | 記錄失敗次數，錯誤 5 次即跨所有 Worker 同步封鎖（見 §5） |

**原則**：shm 只放「需要被所有行程讀到的全域狀態」。連線級狀態（§3.2）一律留在
Worker 行程內。

### 4.2 Unix Domain Socket

| 用途 | 路徑 |
|---|---|
| 廣播路由 | 每個 Worker 一對 `socketpair`，Master 居中轉發 |
| 寫入佇列 | Worker → Writer，傳遞待落盤訊息 |
| fd 派發 | 複用同一對 `socketpair`，以 `SCM_RIGHTS` 附帶 fd |

### 4.3 廣播路徑：為何必須中轉，與備選方案

廣播走「Worker → Master → 各 Worker」看似多餘，但它是目前派工模型下的必要做法：

- **收發言的永遠是 Worker，不是 Master**。Master 只在 `accept()` 時碰過這條 fd，之後
  從未 read 過它。所以「Worker 收到發言」的下一站必須有人通知其他成員所在的行程。
- **一個 fd 只能由持有它的行程寫入**。Worker A 手上只有發送者的 fd，房間裡其他人的 fd
  在 Worker B、C 手上；兩個行程同時 write 同一條 socket 會交錯，也會與該行程自己的
  session 狀態脫節。所以推播只能由對方去 write，剩下的只是「怎麼通知它」。
- Master 不是必要角色，只是現成最省事的樞紐（它本來就與所有 Worker 都有 UDS）。

一筆訊息的成本結構：

```text
1 次 inbound read  +  O(W) 次 UDS 傳輸  +  K 次 outbound write
K = 房間成員數、W = 涉及的 Worker 數
```

K 大時 socket write 主導，IPC 開銷可忽略；K 小時（尤其是私人房間恆為 2 人）IPC 佔比才會
浮出來。瓶頸在哪取決於實際的房間大小分佈，**目前沒有數據**。

| 方案 | 推播路徑 | 取捨 |
|---|---|---|
| **A（現設計，採用）** | Worker → Master → 全部 Worker → 各自 write | 實現最簡、UDS 只有 N 條；Master 為扇出點 |
| B（演進路徑） | Master 維護「房間 → Worker 集合」表，只發給相關 Worker | 保留現有派工模型，扇出降為 O(相關 Worker)；Master 多一份房間表需與 shm 同步 |
| C | Worker 之間直接 mesh（每對一條 UDS） | 完全不經 Master；N 行程需 N² 條 socket，Master 只負責啟動時分發 peer 清單 |
| D | Master 保留每條 client fd 的副本，自己負責所有 push | `SCM_RIGHTS` 是複製 fd，讀在 Worker、寫集中在 Master，無需房間表；但 Master 仍是每條訊息的寫入點 |

**已評估但不採納：房間親和性分片**（把同房間的連線分給同一個 Worker，使推播變成行程內
write、完全省掉 IPC）。優點真實，但對本需求有四個硬問題：

1. **accept 時無從得知房間**。新連線此時既未登入也未加入任何房間，分片只能在 JOIN 之後
   發生，意味著要在 Worker 之間中途遷移 fd。
2. **一個使用者可在多個房間——這是致命點**。連線是一條 fd，只能被一個行程持有；使用者
   同時在 3 個分屬不同 Worker 的公開房間時，owner 只能選一個，其餘房間的推播還是要走
   IPC。而公開房間成員數遠大於私人房間，實際結果是 IPC 從 O(房間數) 降為
   O(其他房間數)，並未消失。
3. **負載傾斜**。least-assigned 派發天然均攤；房間分片後一個 5000 人的熱門房間會全部砸在同一個
   Worker，而聊天房間的熱門程度是重尾分佈。
4. **故障爆炸半徑變大**。Worker 掛掉從「影響它手上那些連線」變成「整批房間瞬間全滅」。

**決策**：先按方案 A 落地，把方案 B 記為已知可演進路徑。等 `chat-bench` 量到 Master 的
UDS fd 確實成為瓶頸再改；現在就上 C 的 N² mesh 屬於過度設計。

---

## 5. 寫入路徑：Writer 行程 + 批次 commit（write-behind）

### 5.1 問題

多行程架構下 SQLite 是單一 writer：N 個 Worker 直接寫入會在寫鎖上串行化；且逐則 commit
的 fsync 成本（本機實測 WAL + `synchronous=FULL` 約 3 ms/次）成為全 server 的吞吐天花板
（332 msgs/s）。

### 5.2 方案

- Master fork N 個連線 Worker 之外，另 fork 一個專職 **Writer 行程**，由它獨佔 SQLite 連線。
- Worker 收到 `OP_MSG_SEND` 後，**delivery 與 persistence 解耦**：
  1. **Delivery**：經 Master 路由立即推播給房間內所有 Client，使用者體驗不等磁盤。
  2. **Persistence**：將訊息經 UDS 投入寫入佇列，由 Writer 異步落盤。
- Writer 收集佇列，湊滿 **N 則**或等滿 **T 毫秒**（先到先算）後，以單一交易
  `BEGIN; INSERT × batch; COMMIT`，一次 fsync 吞一批。

> **實做（feat/server 6b）**：Writer 迴圈與 IPC 形式（單一共用
> `SOCK_SEQPACKET` socketpair）見 [writer.md](writer.md)。佇列上限實際由 socket 緩衝
> （位元組）決定，不是 10,000 則；Writer 退出策略定案為「清空佇列才退出」（§7 #6）。

### 5.3 參數（預設值，實做時可調）

| 參數 | 預設 | 說明 |
|---|---|---|
| 批大小 N | 100 | 單次交易最多訊息數 |
| Flush 窗口 T | 50 ms | 未滿批時的最大等待，控制落盤延遲上限 |
| 佇列上限 | 10,000 則 | Backpressure：額滿回 `OP_ERROR_RESP`（`QUEUE_FULL`）拒收 |

### 5.4 取捨

- **Crash window**：崩潰時佇列中未 commit 的訊息（最多一個 flush 窗口）會遺失。聊天情境
  可接受；與採 WAL + `synchronous=NORMAL` 的 durability 取捨同源。
- **順序**：Writer FIFO 消化；跨 Worker 對同一房間的發言，落盤順序可能交錯，以訊息自帶
  的發送時間戳為準（REQUIREMENTS 本就要求記錄發送時間）。
- **收益**：本機實測批次化後 `FULL` 模式 332 → 33,340 msgs/s（100×）、`NORMAL` 模式
  47,436 → 1,084,930 msgs/s。正式數據以 `chat-bench` 掃參結果為準。

### 5.5 讀路徑

歷史訊息查詢（`OP_HISTORY_REQ`）不經 Writer：每個 Worker 各自持有 SQLite connection
**直讀**。WAL 模式下讀者不阻塞寫者，且讀取頻率遠低於寫入，不構成鎖競爭。

---

## 6. 安全性與可靠性

- **完整性驗證（Integrity）**：每個封包強制附帶 IEEE 802.3 CRC32，驗證失敗直接丟棄。
  可對應到特定請求時回 `OP_ERROR_RESP`（`PROTO_ERR`），否則由 server 直接關閉連線。
- **身份驗證與防暴力破解（Authentication）**：登入握手驗證；連續失敗 5 次透過 Shared
  Memory 封鎖表全域鎖定（見 §4.1），跨所有 Worker 生效。
- **授權檢查**：除 `OP_PING` / `OP_PONG`、`OP_SERVER_INFO_REQ`、`OP_REGISTER_REQ`、
  `OP_LOGIN_REQ` 外，未登入即操作一律回 `OP_ERROR_RESP`（`UNAUTHORIZED`）。檢查依據是
  Worker 行程內的 session `user_id`（§3.2）。
- **Graceful Shutdown**：Master 攔截 `SIGINT` / `SIGTERM`，停止接收新連線、通知 Worker
  關閉退出、`waitpid()` 回收子行程並 `shm_unlink()` 釋放 IPC 資源。
  Writer 退出前需把佇列殘留訊息 flush 完，否則丟掉一整個 crash window。
  **已實做**（writer.md §8.2、§9）：順序為 Worker 全數回收 → 送端全關 → Writer 見 EOF
  排空佇列（不限批次數與時間）→ 退出，Master 阻塞回收它；因此任何已被 ACK 的訊息在
  graceful shutdown 後都在 DB 裡。ACK 前尚在 Worker 內、未入佇列的訊息不在保證內
  （client 沒收到 ACK，視為失敗）。
- **Keep-Alive / Heartbeat**：server 主動送 `OP_PING`、client 回 `OP_PONG`，超時清理
  session（§3.3）；client 側另有 idle 讀超時（§3.4）。
- **Timeout Handling**：`net_set_timeout()` 提供 `SO_RCVTIMEO` / `SO_SNDTIMEO`，避免慢速
  或卡死連線耗盡資源。注意 Worker 的 `epoll` 迴圈本身不應依賴 `SO_RCVTIMEO` 來做心跳
  計時（計時由 §3.1 的 `epoll_wait` timeout 承擔），該選項留給單次收發或 Writer 的 UDS。

---

## 7. 待實做時定案的決策清單

以下是本文件中刻意標為「待定」或「預設值」的項目，實做 `server/` 時需逐一定案：

| # | 項目 | 位置 | 現況 |
|---|---|---|---|
| 1 | fd 派發失敗時如何歸還 fd | §2.4 | **已定案**：採 B（Master 配額制），計數器靠派發/關閉通知/Worker 死亡三事件同步，不查詢 Worker |
| 2 | 廣播方案是否演進到 B | §4.3 | 先按 A 落地，等 `chat-bench` 數據 |
| 3 | Worker 數 N 與每 Worker 連線上限 | §1 / §2.4 | **已定案**：N = CPU 核心數（可由啟動參數覆蓋）；per_worker_cap = `min(4096, RLIMIT_NOFILE − 32)`，4096 為 bench 前安全值，最終值待 `chat-bench` 扫参复核（見 §2.5） |
| 4 | 心跳參數最終值 | §3.3 | 30 s / 2 次為預設，需配合 `chat-bench` 的 idle 場景驗證 |
| 5 | 死連線是否廣播「某某離線」 | §3.3 | 預設不廣播；若產品要求實時成員數則需改 |
| 6 | Writer 退出時的 flush 策略 | §6 | **已定案**：清空佇列才退出（EOF 後 flush 殘批再回傳，見 writer.md §5） |
| 7 | 封鎖表的封鎖時長與解鎖方式 | §4.1 | **已定案**：以 account id 為 key，封鎖 60 秒後由 `shm_is_blocked` 惰性清除（見 [shm.md](shm.md) §4） |
| 8 | SQLite 的 `synchronous` 模式 | §5.4 | `NORMAL` 與 `FULL` 的 durability / 吞吐取捨待實測決定 |
| 9 | 派工選擇規則 | §2.6 | **已定案**：least-assigned（挑 `assigned[i]` 最小 + 輪詢指標 tie-break）；冷啟動等價純輪詢，配額檢查退化為 `min >= cap` |