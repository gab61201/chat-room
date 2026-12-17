# chat-server 主程式設計（server/src/main.c）

對應：[server.md](server.md) §2.1（Master 啟動流程）、README「建置與測試」。

## 1. 定位與範圍

把已就緒的 `master_start / master_run / master_stop` 包成可執行檔
`build/chat-server`，讓 server 能真正跑起來。本單位**只做組裝**：參數解析、
日誌初始化、生命週期呼叫、 exit code；不改動任何既有模組。

**納入本單位**：
1. `server/src/main.c`：參數解析 + 生命週期 + exit code。
2. `server/include/server_main.h`：公開 `chat_server_main()` 供整合測試
   以子行程方式 exec 驗證（見 §4）。
3. Makefile：`build/chat-server` 目標（server 物件 + libchatnet + vendored
   sqlite + crypt/m/dl/pthread）。

**明確排除**：
- DB 路徑、shm 名稱等組態化（現為 master.h 常數；組態層留待後續單位）。
- daemon 化、pid file、日誌 rotate。
- Writer 行程（尚未實做）。

## 2. 命令列介面

```text
用法：build/chat-server [-h host] [-p port] [-w workers] [-c cap] [-d] [--log-level level]

  -h host            監聽位址（IPv4 點分字串，預設 0.0.0.0）
  -p port            監聽埠（1–65535，預設 8888）
  -w workers         Worker 數（>0 指定；預設 0 = CPU 核心數，server.md §2.5）
  -c cap             每 Worker 連線上限（>0 指定；預設 0 = 自動
                     min(4096, RLIMIT_NOFILE − 32)，server.md §2.5）
  -d                 開啟執行期 debug 日誌（等同 --log-level debug）
  --log-level level  執行期日誌等級：debug|info|warn|error（預設 info，
                     未指定時亦可透過環境變數 CHAT_LOG_LEVEL 設定）
```

- 未知選項、缺參值、port 非法 → 印 usage 到 stderr，**exit 2**。
- 引數解析採最簡單的手寫迴圈（ getopt 家族對少量選項無優勢，且避免
  `_GNU_SOURCE` 擴充差異）。

## 3. 生命週期與 exit code

```text
chat_server_main(argc, argv)：
  1. log_init(stderr, LOG_INFO)
  2. 解析參數（預設值見 §2）
  3. master_start(host, port, workers, cap)
     ├─ 失敗 → log_msg(ERROR, ...) → return 1
     └─ 成功 → log_msg(INFO, "listening on host:port, N workers")
  4. rc = master_run()          // SIGINT/SIGTERM → graceful 0
  5. master_stop()              // 關 UDS、waitpid 回收、shm_unlink（冪等）
  6. rc != 0 → log_msg(ERROR, ...) → return 1；否则 return 0
```

| exit code | 意義 |
|---|---|
| 0 | graceful shutdown（SIGINT/SIGTERM） |
| 1 | 啟動失败或執行期致命錯誤 |
| 2 | 參數錯誤（usage） |

注意：`master_start` 必須在任何 execution thread 建立前呼叫（Worker 在此
fork）；main 是單執行緒入口，天然滿足。

## 4. 測試大綱（tests/test_server_main.c）

**黑箱整合測試**：fork + `execv("./build/chat-server", ...)` 起真子行程，
TCP 走真封包——不 link server 物件，避免「在 multi-thread 測試 process 裡
fork」與 signal mask 污染問題。Makefile 讓 `test_server_main` 依賴
`chat-server` 二進位。

1. **參數錯誤**：`-x` 未知選項 → waitpid 收 exit code 2。
2. **端到端註冊/登入 + graceful shutdown**：
   - 先刪 `./build/chat.db*`（fresh DB）；起 `chat-server -p <測試埠> -w 1`。
   - 輪詢 TCP connect 直到就绪（上限 ~2 s）。
   - 送 `OP_REGISTER_REQ` → 收 `OP_REGISTER_RESP(status=0)`；
     送 `OP_LOGIN_REQ` → 收 `OP_LOGIN_RESP(status=0, username)`。
   - `kill(child, SIGTERM)` → waitpid → exit code 0。
   - 檢查 shm 已釋放（`shm_open(MASTER_SHM_NAME)` 失败）。

埠號用 18891（避開 test_master 的 18888）。

## 5. 取捨

- **黑箱測試可讀 DB**：`test_server_main` 只為了「SIGTERM 後讀回已落盤的歷史」才連結
  `server_db.o` 與 vendored sqlite（純讀，與 master_run 的 signalfd 無關，不破壞下一點的
  隔離）；仍不連結 master / worker 物件。
- **exec 黑箱而非 link 測試**：master_run 的 signalfd 會 process-wide 擋
  SIGINT/SIGTERM，在測試 process 內跑會污染其餘測試的信號環境；子行程隔
  離最乾淨，代價是測試稍慢（~百毫秒級）。
- **組態常數化**：shm 名稱/DB 路徑/埠預設值散在 master.h 與本檔，組態層
  （環境變數或設定檔）等 client/bench 階段需要時再統一，避免現在過度設計。

## 6. 實做狀態

`server/src/main.c` 已落地，`tests/test_server_main.c` 3 組測試全部通過
（參數錯 ×2 + 端到端註冊/登入/SIGTERM）。與設計落差／實做教訓：

1. **測試需跳過首次探測 PING**：新連線建立後 Worker 立即送 PING（空
   payload，`net_recv_packet` 回 0），收包 helper 同 worker 整合測試改
   `recv_response`。
2. **殘留狀態清理**：`master_start` 在 shm 名稱存在時拒绝啟動（設計如此），
   前次潰敗的測試可能殘留 `/chat_shm` 或port 占用；測試 main 開場
   `clear_shm()`，并用 `atexit` 在 assert 中斷時 SIGKILL 子行程、清 shm/DB，
   避免污染下輪。
3. **glibc 2.44 把 `shm_open` 宣告移到 `<sys/mman.h>`**（不再在 `<fcntl.h>`），
   測試需額外 include。