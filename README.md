# TUI Chat Room — 高併發 Client-Server 網路服務系統

基於原生 TCP Socket 與自訂二進位應用層協定的多行程聊天室系統，包含：
- **Master-Worker 多行程伺服器**（`epoll` + POSIX Shared Memory + Unix Domain Socket IPC + SQLite WAL）
- **多執行緒 TUI 客戶端**（註冊、登入防暴力破解、公開/私人聊天室、私訊、歷史訊息重載）
- **多執行緒壓力測試工具**（模擬 ≥ 100 併發連線，統計 Throughput 與 Latency）
- **共用函式庫 `libchatnet.a`**（封裝 Socket 收發、自訂協定編解碼、CRC32、Log）

> 本專案禁用 HTTP / WebSocket，所有通訊皆透過自訂 14-byte 二進位協定於 TCP 上傳輸。

---

## 系統架構圖

```text
                    ┌──────────────────────────────────────────┐
                    │              Server (Linux)              │
                    │                                          │
  TUI Client ──────▶│  ┌────────────────────────────────────┐  │
  (Multi-thread)    │  │  Master Process (Accept / 廣播路由) │  │
                    │  └───────┬────────────────────┬───────┘  │
                    │     UDS (socketpair)     UDS (socketpair)│
  Stress Client ───▶│          │                    │          │
  (≥100 threads)    │  ┌───────▼──────┐     ┌───────▼──────┐   │
                    │  │ Worker #1    │ ... │ Worker #N    │   │
                    │  │ (epoll loop) │     │ (epoll loop) │   │
                    │  └───────┬──────┘     └───────┬──────┘   │
                    │          └─────────┬──────────┘          │
                    │     ┌──────────────▼──────────────┐      │
                    │     │  POSIX Shared Memory (IPC)  │      │
                    │     │  線上人數 / 請求數 / 封鎖表  │      │
                    │     └──────────────┬──────────────┘      │
                    │     ┌──────────────▼──────────────┐      │
                    │     │   Storage (SQLite WAL 模式)  │      │
                    │     │   帳號 / 聊天室 / 歷史訊息   │      │
                    │     └─────────────────────────────┘      │
                    └──────────────────────────────────────────┘
```

---

## 模組與目錄規劃

| 目錄 / 檔案 | 產出 | 狀態 | 職責 |
|---|---|---|---|
| `common/` | `build/libchatnet.a` | 已完成 | 共用函式庫：自訂協定編解碼、CRC32 校驗、TCP Socket 封裝（`send_all`/`recv_exact`/timeout）、Logger |
| `tests/` | `build/test_protocol`, `build/test_net` | 開發中 | TDD 單元測試 |
| `docs/` | `packet.md`, `net.md`, `log.md` | 已建立 | 協定格式、Socket 封裝與日誌模組文件 |
| `server/` | `chat-server` | 規劃中 | Master-Worker 多行程架構、IPC 同步、業務邏輯與 SQLite 存取 |
| `client/` | `chat-room` | 規劃中 | CLI 入口（狀態查詢、`-r` 註冊、`-l` 登入）與多執行緒 TUI 聊天介面 |
| `bench/` | `chat-bench` | 規劃中 | 多執行緒壓測工具（≥ 100 連線，統計 req/s 與 avg/p50/p95/p99 延遲） |

---

## 通訊協定設計

詳細欄位與位元組範例請見 [docs/packet.md](docs/packet.md)。

- **Header（固定 14 bytes，Big-Endian）**：`Magic (2B, 0x4352)` + `OpCode (2B)` + `Seq (2B)` + `Payload Length (4B)` + `CRC32 (4B)`
- **Payload**：`0 ~ 64 KB`，依 `OpCode` 承載註冊、登入、房間管理、聊天訊息與錯誤回應。
- **Framing**：接收端先讀滿 14-byte Header，檢查 `Magic` 與 `Length` 上限，再依 `Length` 讀滿 Payload 並驗證 `CRC32`，解決 TCP 黏包與拆包問題。

---

## Server 多行程與 IPC 設計

1. **Preforking Master-Worker**
   - Master 啟動時建立 `listen_fd`、初始化 Shared Memory，並為每個 Worker 建立一對 `socketpair(AF_UNIX, SOCK_STREAM)` 後 `fork()` 出多個 Worker。
   - Master 負責 `accept()` 新連線，透過 `SCM_RIGHTS` 將 client `fd` 輪詢派發給 Worker，避免驚群效應。
   - 每個 Worker 內部以 `epoll` 同時監聽多個 client `fd` 與連往 Master 的 UDS `fd`。

2. **兩種 IPC 機制**
   - **POSIX Shared Memory（`shm_open` + `mmap` + `PTHREAD_PROCESS_SHARED` Mutex）**：
     - 同步全域狀態：`online_users`、`total_rooms`、`total_requests`。
     - 防暴力破解封鎖表：記錄登入失敗次數（錯誤 5 次即跨所有 Worker 同步封鎖）。
   - **Unix Domain Socket（`socketpair`）**：
     - 跨 Worker 聊天訊息廣播：Worker A 收到發言 → 寫入 SQLite → 透過 UDS 通知 Master → Master 轉發給所有 Worker → 各自推播 `OP_MSG_PUSH` 給同聊天室的 Client。

---

## 安全性與可靠性設計

- **安全性**
  - **完整性驗證（Integrity）**：每個封包強制附帶 IEEE 802.3 CRC32，驗證失敗直接丟棄。
  - **身份驗證與防暴力破解（Authentication）**：登入握手驗證、連續失敗 5 次透過 Shared Memory 全域鎖定。
- **可靠性**
  - **Graceful Shutdown**：Master 攔截 `SIGINT` / `SIGTERM`，停止接收新連線、通知 Worker 關閉退出、`waitpid()` 回收子行程並 `shm_unlink()` 釋放 IPC 資源。
  - **Keep-Alive / Heartbeat**：透過 `OP_PING` / `OP_PONG` 定期偵測斷線，超時自動清理並支援重連。
  - **Timeout Handling**：設定 Socket 收發逾時（`SO_RCVTIMEO` / `SO_SNDTIMEO`）避免慢速或卡死連線耗盡資源。

---

## 建置與測試

```bash
# 編譯共用函式庫 (build/libchatnet.a)
make

# 編譯並執行單元測試
make test

# 清除建置產物
make clean
```
