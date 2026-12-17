# TUI Chat Room — 高併發 Client-Server 網路服務系統

> **Network and System Programming & Security — Final Project（Group 12）**

基於原生 TCP Socket 與自訂二進位應用層協定的多行程聊天室系統，包含：
- **Master-Worker-Writer 多行程伺服器**（`epoll` + POSIX Shared Memory + Unix Domain Socket IPC + Writer 批次落盤 + SQLite WAL）
- **多執行緒 TUI 客戶端**（註冊、登入防暴力破解、公開／私人密碼聊天室、跨 Worker 即時推播、歷史訊息載入）
- **多執行緒壓力測試工具**（模擬 ≥ 100 併發連線，統計 Throughput 與 Latency 百分位）
- **共用靜態函式庫 `libchatnet.a`**（封裝 Socket 收發、自訂協定編解碼、Payload 編解碼、CRC32、Logger）

> 本專案禁用 HTTP / WebSocket，所有通訊皆透過自訂 14-byte 二進位協定於原生 TCP Socket 上傳輸。

---

## 組員分工（Individual Contribution）

| 班級 | 學號 | 姓名 | GitHub | 負責模組與主要工作 |
|---|---|---|---|---|
| 電資三 | `113820025` | **黃佳葆** | `gab61201` | 共用函式庫 `common/`（二進位協定與 CRC32、`net` TCP 封裝與逾時、`log` 日誌系統）；Server 核心架構（Master-Worker prefork、`SCM_RIGHTS` fd 派發與配額、POSIX SHM 與跨行程鎖、Worker `epoll` 與心跳探測、Graceful Shutdown、`session` 表、DB 帳號認證雜湊、`chat-server` 入口） |
| 電資三 | `113820014` | **吳恩彤** | `06wuuntt` | Server 進階業務與跨行程資料流（房間列表／建立／加入／離開、跨 Worker UDS 廣播路由、獨立 Writer 行程 UDS 寫入佇列與批次落盤、DB `rooms` / `messages` 資料表與歷史訊息查詢、`OP_SERVER_INFO`、`OP_LOGOUT`） |
| 電資三 | `113820026` | **陳柏希** | `bschen410` | 共用 `payload` 欄位編解碼；多執行緒 ncurses TUI 客戶端 `client/`（`conn`、`link` 背景收訊執行緒、`chat`、`command`、`app`、`prompt`、`tui` / `tui_text`、`chat-room` 入口）；多執行緒壓測工具 `bench/`（≥ 100 併發連線、Throughput / Latency 統計）與自動化壓測腳本 `scripts/stress_test.sh` |

---

## 系統架構圖

```mermaid
flowchart TB
    TUI["TUI Client（多執行緒）"]
    BENCH["Stress Client（≥100 執行緒）"]

    subgraph SERVER["Server（Linux）"]
        MASTER["Master 行程<br/>accept 新連線、SCM_RIGHTS 派發 fd、廣播路由"]
        W1["Worker #1<br/>epoll loop"]
        WN["Worker #N<br/>epoll loop"]
        WRITER["Writer 行程<br/>寫入佇列批次落盤（write-behind）"]
        SHM[("POSIX Shared Memory<br/>線上人數、總請求數、登入封鎖表<br/>PTHREAD_PROCESS_SHARED mutex")]
        DB[("SQLite（WAL 模式）<br/>帳號、聊天室、歷史訊息")]
    end

    TUI -->|TCP・自訂二進位協定| MASTER
    BENCH -->|TCP・自訂二進位協定| MASTER
    MASTER -->|SCM_RIGHTS least-assigned 派發 client fd| W1
    MASTER -->|SCM_RIGHTS least-assigned 派發 client fd| WN
    MASTER -->|fork| WRITER
    W1 <-->|UDS socketpair・廣播路由| MASTER
    WN <-->|UDS socketpair・廣播路由| MASTER
    W1 <-->|全域狀態同步| SHM
    WN <-->|全域狀態同步| SHM
    W1 -->|寫入佇列（UDS）| WRITER
    WN -->|寫入佇列（UDS）| WRITER
    W1 -->|歷史查詢・各自 connection 直讀| DB
    WN -->|歷史查詢・各自 connection 直讀| DB
    WRITER -->|批次 INSERT + COMMIT| DB
```

---

## 模組與目錄規劃

| 目錄 / 檔案 | 產出 | 狀態 | 職責 |
|---|---|---|---|
| `common/` | `build/libchatnet.a` | 已完成 | 共用靜態函式庫：自訂協定編解碼、Payload 欄位編解碼、IEEE CRC32 校驗、TCP Socket 封裝（`send_all`/`recv_exact`/timeout）、Logger |
| `server/` | `build/chat-server` | 已完成 | Master-Worker-Writer 多行程架構、POSIX SHM 與 UDS IPC、認證／防暴力破解、房間管理、跨 Worker 廣播、Writer 批次落盤、歷史查詢、心跳與優雅關閉 |
| `client/` | `build/chat-room` | 已完成 | 多執行緒 ncurses TUI 客戶端（狀態查詢、`-r` 註冊、`-l` 登入、背景收訊執行緒、房間與即時聊天畫面） |
| `bench/` | `build/chat-bench` | 已完成 | 多執行緒壓測工具（複用 `client/` 與 `libchatnet.a`，支援 ≥ 100 併發連線與 Throughput / Latency 統計，見 [docs/bench.md](docs/bench.md)） |
| `scripts/` | `stress_test.sh` | 已完成 | 一鍵自動化壓測腳本（隔離臨時 DB、自動啟動 `chat-server`、執行 100 併發壓測、送 `SIGINT` 優雅關閉並清理） |
| `tests/` | 25 個測試執行檔 | 已完成 | 涵蓋 `common/`、`server/`、`client/`、`bench/` 的 TDD 單元與黑箱整合測試（含 100 併發壓測測試） |
| `docs/` | 設計與協定文件 | 已完成 | 封包與 Payload 規格、Server / IPC / Writer / Heartbeat / Client / Bench 設計文件與實測截圖 |
| `third_party/sqlite/` | — | 已 vendored | SQLite 3.50.4 amalgamation（零額外系統套件依賴建置，見 [docs/db.md](docs/db.md)） |

---

## 通訊協定設計

詳細欄位與位元組範例請見 [docs/packet.md](docs/packet.md) 與 [docs/payload.md](docs/payload.md)。

- **Header（固定 14 bytes，Big-Endian）**：`Magic (2B, 0x4352)` + `OpCode (2B)` + `Seq (2B)` + `Payload Length (4B)` + `CRC32 (4B)`
- **Payload**：`0 ~ 64 KB`，依 `OpCode` 承載狀態查詢、註冊、登入、房間管理、聊天訊息、推播、歷史紀錄與錯誤回應。
- **Framing**：接收端先透過 `net_recv_exact` 讀滿 14-byte Header，檢查 `Magic` 與 `Length` 上限，再讀滿 Payload 並驗證 `CRC32`，徹底解決 TCP 黏包與拆包問題。

---

## Server 設計

完整設計見 [docs/server.md](docs/server.md)、[docs/broadcast.md](docs/broadcast.md)、[docs/writer.md](docs/writer.md) 與 [docs/shm.md](docs/shm.md)。

- **三類行程**：Master（`accept4` + `SCM_RIGHTS` least-assigned 派發 fd + 廣播路由 + 訊號控管）、Worker × N（各自 `epoll` 處理封包、業務邏輯與心跳探測）、Writer × 1（獨佔 SQLite 寫入路徑，湊批 `INSERT + COMMIT`）。
- **Master 派發的是 fd，不是封包資料**：封包的 read / 解 header / 驗 CRC / 業務處理 / write 全部由持有該 fd 的 Worker 完成，避免 Master 成為資料路徑瓶頸。
- **多重 IPC 協作**：
  - **POSIX Shared Memory + `PTHREAD_PROCESS_SHARED` mutex**：共享 `online_users`、`total_rooms`、`total_requests` 與登入失敗封鎖表。
  - **UDS `SOCK_STREAM` + `SCM_RIGHTS`**：Master → Worker 傳遞 client fd，Worker → Master 回報連線關閉配額。
  - **UDS `SOCK_SEQPACKET`**：跨 Worker 廣播路由與 Worker → Writer 寫入佇列。
- **寫入路徑 write-behind**：delivery 與 persistence 解耦，Writer 批次落盤至 SQLite WAL，兼顧高吞吐與持久化。

---

## Security & Reliability 設計理由

### Security（安全性）

1. **封包完整性驗證（Integrity Check — IEEE 802.3 CRC32）**
   - **實作位置**：`common/src/protocol.c`、`server/src/worker.c`
   - **設計理由**：封包編碼時先將 Header 中的 `crc32` 欄位歸零，對整個封包（14-byte Header + Payload）計算 IEEE CRC32 再寫入；接收端驗證 `Magic` 與 `CRC32`，若不符即視為損毀或惡意偽造流量，回覆 `OP_ERROR_RESP (PROTO_ERR)` 後立即切斷連線，防止錯誤位元組流破壞協定狀態。
2. **認證握手與防暴力破解（Authentication & Brute-Force Protection）**
   - **實作位置**：`server/src/dispatch.c`、`server/src/db.c`、`server/src/shm.c`
   - **設計理由**：
     - 除心跳、狀態查詢、註冊與登入外，所有聊天室操作皆受登入授權保護，未登入請求會直接收到 `OP_ERROR_RESP (UNAUTHORIZED)`。
     - 帳號密碼與私人房間密碼皆從 `/dev/urandom` 取 16-byte 隨機鹽，透過 SHA-512 `crypt_r` 雜湊儲存並以常數時間（constant-time）比對，避免明文外洩與時序攻擊。
     - 登入失敗次數記錄於受 `PTHREAD_PROCESS_SHARED` mutex 保護的 POSIX Shared Memory 封鎖表，連續失敗 5 次即跨所有 Worker 鎖定 60 秒，避免攻擊者透過分散連線到不同 Worker 繞過限流。

### Reliability（可靠度）

1. **優雅關閉與資源回收（Graceful Shutdown）**
   - **實作位置**：`server/src/master.c`、`server/src/writer.c`
   - **設計理由**：Master 啟動時遮蔽 `SIGINT` / `SIGTERM` 並交由 `signalfd` 納入 `epoll` 迴圈，避免在非 async-signal-safe 區段被強制中斷。收到關閉訊號後依序執行：關閉所有 Worker UDS 觸發 Worker EOF 退出 → `waitpid` 回收全部 Worker → Writer 收到佇列 EOF 後將剩餘批次全數 `COMMIT` 落盤再退出 → `waitpid` 回收 Writer → 執行 `shm_detach` + `shm_unlink` 與關閉所有 fd，確保不留殭屍行程、不殘留 `/dev/shm` 物件且不遺失已確認訊息。
2. **超時處理與滿載背壓（Timeout Handling & Backpressure）**
   - **實作位置**：`common/src/net.c`、`client/src/conn.c`、`client/src/link.c`、`server/src/master.c`
   - **設計理由**：
     - 共用層以 `SO_RCVTIMEO` / `SO_SNDTIMEO` 封裝超時；Client 同步請求計算整體剩餘 deadline（防止無關封包無限延長等待），登入後背景收訊架構以 `CLOCK_MONOTONIC` 的 `pthread_cond_timedwait` 控管請求逾時，避免系統校時影響判斷。
     - Server 端當所有 Worker 達連線上限時，Master 暫時將 `listen_fd` 移出 `epoll`，由核心 TCP backlog 吸收尖峰連線；Writer 佇列滿載時則回覆 `PERR_QUEUE_FULL`，防止記憶體無限膨脹。
3. **心跳探測與死連線清理（Keep-Alive / Heartbeat）**
   - **實作位置**：`server/src/worker.c`、`client/src/link.c`（詳見 [docs/heartbeat.md](docs/heartbeat.md)）
   - **設計理由**：由於 session 與 `online_users` 狀態位於 Server 側，採 **Server 主動送 `OP_PING`、Client 自動回 `OP_PONG`** 設計，可在客戶端異常斷網（半開連線無 FIN）時自動回收連線與修正線上人數；Client 側亦以 75 秒 `SO_RCVTIMEO` 偵測 Server 失聯並提示使用者。

---

## 執行結果與截圖（Runtime Screenshots）

### 1. 高併發壓力測試（100 併發執行緒、`make stress`）

透過 `chat-bench` 以 100 條併發執行緒同步連線至 4-Worker `chat-server`（經 POSIX SHM 驗證 `Peak Online Users = 100`），每條執行緒連發 10 則訊息（總計 1,000 筆請求與 58,000+ 跨 Worker 推播），0 錯誤，吞吐量達 **41,633 req/s**，平均延遲 **1.809 ms**（p99 = 4.018 ms）：

![100 併發壓力測試報表](docs/screenshots/stress_test.png)

### 2. 多人即時 TUI 聊天室互動（跨 Worker 推播 + SQLite WAL 歷史載入）

兩位使用者（Alice 與 Charlie）透過 `chat-room -l` 登入：Alice 建立並加入 `general` 房間發言，Charlie 以 `/list` 查詢後加入 `general` 即自動載入 SQLite WAL 歷史訊息（`general last 1 messages`），雙方訊息跨 Worker 即時推播顯示：

![雙人 TUI 聊天室互動畫面](docs/screenshots/tui_chat.png)

### 3. 安全性與可靠度實測（認證、SHM 防暴力破解鎖定、Graceful Shutdown）

依序驗證帳號註冊、連續 5 次錯誤密碼觸發跨行程 SHM 鎖定（第 6 次即使輸入正確密碼仍被拒）、即時查詢 SHM 全域計數器，以及送出 `SIGINT` 後 `chat-server` 優雅關閉（exit code 0）：

![安全性與可靠度實測](docs/screenshots/security_reliability.png)

### 4. 完整單元與整合測試（`make test` — 25 個測試執行檔全數通過）

![全部單元與整合測試通過](docs/screenshots/unit_tests.png)

---

## 建置與測試

```bash
# 編譯共用函式庫 (build/libchatnet.a)、server (build/chat-server)、client (build/chat-room) 與壓測工具 (build/chat-bench)
# client 需要 ncursesw（Arch：ncurses；Debian/Ubuntu：libncurses-dev）
make

# 啟動 server（預設 0.0.0.0:8888、Worker 數 = CPU 核心數）
./build/chat-server
./build/chat-server -p 9000 -w 4   # 自訂埠與 Worker 數

# 啟動 client（預設連 127.0.0.1:8888）
./build/chat-room            # 查詢伺服器狀態（SHM 線上人數、房間數、總請求數）
./build/chat-room -r         # 註冊（互動式輸入帳號、密碼、顯示名稱）
./build/chat-room -l         # 登入後進入 ncurses 聊天畫面（/help 查看指令，/quit 離開）
./build/chat-room -h 10.0.0.5 -p 9000 -l

# 一鍵執行多執行緒併發壓力測試（自動啟動 chat-server → 100 併發連線壓測 → 優雅關閉）
make stress
# 或指定連線數 / 訊息數：
CLIENTS=100 MSGS=10 WORKERS=4 ./scripts/stress_test.sh
# 亦可對已啟動的 chat-server 直接執行：
./build/chat-bench -h 127.0.0.1 -p 8888 -n 100 -m 10

# 編譯並執行全部單元與整合測試（含 100 併發壓測測試 test_bench_main）
make test

# 清除建置產物
make clean
```

Makefile 以 `-MMD -MP` 追蹤標頭檔依賴（`build/*.d`）：修改標頭檔中的結構（例如被 `Worker` 內嵌的 `DispatchCtx`）會自動重編所有包含它的物件；遇到異常建置狀態時亦可先執行 `make clean` 後重編。
