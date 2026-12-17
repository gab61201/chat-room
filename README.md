# TUI Chat Room — 高併發 Client-Server 網路服務系統

基於原生 TCP Socket 與自訂二進位應用層協定的多行程聊天室系統，包含：
- **Master-Worker 多行程伺服器**（`epoll` + POSIX Shared Memory + Unix Domain Socket IPC + Writer 批次落盤 + SQLite WAL）
- **多執行緒 TUI 客戶端**（註冊、登入防暴力破解、公開/私人聊天室、私訊、歷史訊息重載）
- **多執行緒壓力測試工具**（模擬 ≥ 100 併發連線，統計 Throughput 與 Latency）
- **共用函式庫 `libchatnet.a`**（封裝 Socket 收發、自訂協定編解碼、CRC32、Log）

> 本專案禁用 HTTP / WebSocket，所有通訊皆透過自訂 14-byte 二進位協定於 TCP 上傳輸。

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
| `common/` | `build/libchatnet.a` | 已完成 | 共用函式庫：自訂協定編解碼、Payload 欄位編解碼、CRC32 校驗、TCP Socket 封裝（`send_all`/`recv_exact`/timeout）、Logger |
| `tests/` | `build/test_protocol`, `build/test_net` | 開發中 | TDD 單元測試 |
| `docs/` | `packet.md`, `payload.md`, `client_conn.md`, `client_link.md`, `client_chat.md`, `client_command.md`, `client_app.md`, `client_tui.md`, `prompt.md`, `client_main.md`, `server.md`, `net.md`, `log.md`, `session.md`, `db.md` | 已建立 | 協定格式、Server 架構、Socket 封裝、日誌、Session 表與 DB 模組文件 |
| `server/` | `chat-server` | 開發中 | Master-Worker 多行程架構、IPC 同步、業務邏輯（註冊/登入/心跳）已完成；Writer 批次落盤與聊天室業務待實做 |
| `third_party/sqlite/` | — | 已 vendored | SQLite 3.50.4 amalgamation（零系統依賴建置，見 docs/db.md §2.1） |
| `client/` | `chat-room` | 已完成 | CLI 入口（狀態查詢、`-r` 註冊、`-l` 登入）與登入後的 ncurses 聊天畫面；聊天室與訊息功能需 server 端實做對應 opcode |
| `bench/` | `build/chat-bench` | 已完成 | 多執行緒壓測工具（複用既有 `client/` 與 `libchatnet.a`，支援 ≥ 100 併發連線與 Throughput/Latency 統計，見 [docs/bench.md](docs/bench.md)） |
| `scripts/` | `stress_test.sh` | 已完成 | 一鍵自動化壓測腳本（自動啟動 `chat-server`、執行 `chat-bench`、優雅關閉） |

---

## 通訊協定設計

詳細欄位與位元組範例請見 [docs/packet.md](docs/packet.md)。

- **Header（固定 14 bytes，Big-Endian）**：`Magic (2B, 0x4352)` + `OpCode (2B)` + `Seq (2B)` + `Payload Length (4B)` + `CRC32 (4B)`
- **Payload**：`0 ~ 64 KB`，依 `OpCode` 承載註冊、登入、房間管理、聊天訊息與錯誤回應。
- **Framing**：接收端先讀滿 14-byte Header，檢查 `Magic` 與 `Length` 上限，再依 `Length` 讀滿 Payload 並驗證 `CRC32`，解決 TCP 黏包與拆包問題。

---

## Server 設計

完整設計見 [docs/server.md](docs/server.md)（行程架構、IPC、心跳與 session 管理、寫入路徑、取捨與待決事項）。

- **三類行程**：Master（`accept` + `SCM_RIGHTS` 派發 fd + 廣播路由）、Worker × N（各自 `epoll` 處理封包與業務邏輯）、Writer × 1（獨佔 SQLite，批次落盤）。
- **Master 派發的是 fd，不是封包資料**：封包的 read / 解 header / 驗 CRC / 業務 / write 全部由持有該 fd 的 Worker 完成，Master 不會成為吞吐瓶頸。
- **IPC**：POSIX Shared Memory 放全域計數器與登入封鎖表；UDS `socketpair` 承擔 fd 派發、廣播路由與寫入佇列。連線級 session 狀態留在各 Worker 行程內，不進 shm。
- **心跳由 server 主動探測**（`OP_PING` S→C / `OP_PONG` C→S），超時即清理 session 與 `online_users`；client 側另設 idle 讀超時覆蓋「server 死掉」。
- **寫入路徑 write-behind**：delivery 與 persistence 解耦，Writer 湊批 `INSERT + COMMIT`，本機實測 332 → 33,340 msgs/s（`synchronous=FULL`，100 則/批）。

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
./build/chat-room            # 查詢伺服器狀態
./build/chat-room -r         # 註冊（互動式輸入帳號、密碼、顯示名稱）
./build/chat-room -l         # 登入後進入聊天畫面（/help 查看指令，/quit 離開）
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

Makefile 以 `-MMD -MP` 追蹤標頭檔依賴（`build/*.d`）：修改標頭檔中的結構（例如被 `Worker`
內嵌的 `DispatchCtx`）會自動重編所有包含它的物件。曾因缺少這項追蹤，`worker.o` 沒重編而與
新編的測試對 `Worker` 欄位位移不一致，造成 `test_worker` 的心跳測試讀到預設的 30 秒間隔而
卡住；遇到來路不明的失敗時仍可先 `make clean`。
