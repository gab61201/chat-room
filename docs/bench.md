# 壓力測試工具設計（`bench/chat-bench`）

本工具以多執行緒（`pthread`）同時建立 **≥ 100 條真實 TCP 連線**，連結共用函式庫 `libchatnet.a`（自訂 14-byte 二進位協定 + CRC32 + Socket 封裝），用於驗證 `chat-server` 高併發承載能力與量測吞吐量、延遲分佈。

---

## 1. 模組切分

| 模組 | 檔案 | 職責 |
|---|---|---|
| `bench_stats` | `bench/include/bench_stats.h`, `bench/src/stats.c` | 延遲百分位（min/avg/p50/p95/p99/max）與吞吐量計算 |
| `bench_config` | `bench/include/bench_config.h`, `bench/src/config.c` | CLI 參數解析與範圍驗證（預設 `-n 100 -m 10`） |
| `bench_worker` | `bench/include/bench_worker.h`, `bench/src/worker.c` | 單一壓測 client 執行緒（連線、登入、入房、Barrier 同步、送訊息量測 RTT、登出） |
| `chat-bench` | `bench/src/main.c` | 測試房間初始化、建立 N 條執行緒、查詢 SHM 併發證明、彙總與輸出報表 |

---

## 2. 統計模組（`bench_stats`）

```c
typedef struct {
    size_t total_ok;
    size_t total_err;
    double elapsed_sec;
    double throughput_rps;
    double min_ms;
    double avg_ms;
    double p50_ms;
    double p95_ms;
    double p99_ms;
    double max_ms;
} BenchSummary;

int bench_stats_compute(double *samples_ms, size_t n_samples,
                        size_t total_err, double elapsed_sec,
                        BenchSummary *out);
```

- **輸入**：
  - `samples_ms`：延遲樣本陣列（單位 ms，函式內就地升冪排序）
  - `n_samples`：成功樣本數
  - `total_err`：失敗請求數
  - `elapsed_sec`：壓測總耗時（秒）
  - `out`：輸出摘要結構
- **百分位規則**：排序後採 nearest-rank 索引 `idx = (size_t)ceil(p * (double)n_samples) - 1`（夾於 `[0, n_samples - 1]`）。
- **邊界條件**：
  - `out == NULL` 或 `(samples_ms == NULL && n_samples > 0)` → 回傳 `-1`。
  - `n_samples == 0` → 所有延遲欄位皆為 `0.0`，`total_ok = 0`，回傳 `0`。
  - `elapsed_sec <= 0.0` → `throughput_rps = 0.0`。

---

## 3. 參數解析模組（`bench_config`）

```c
typedef struct {
    const char *host;     /* 預設 "127.0.0.1" */
    uint16_t port;        /* 1–65535，預設 8888 */
    int n_clients;        /* 1–1000，預設 100 */
    int msgs_per_client;  /* 1–10000，預設 10 */
    int timeout_ms;       /* 100–60000，預設 10000 */
} BenchConfig;

/* 回傳 0=成功，1=要求顯示說明（--help），-1=參數錯誤 */
int bench_parse_args(int argc, char **argv, BenchConfig *out);
void bench_print_usage(FILE *fp, const char *prog);
```

- 旗標與 `chat-server` / `chat-room` 維持一致：`-h host`、`-p port`、`-n clients`、`-m msgs`、`-t timeout_ms`、`--help`。
- 任何缺值、非純數字或超出範圍之參數回傳 `-1`。

---

## 4. 壓測工作執行緒模組（`bench_worker`）

本模組**直接複用既有 `client/` 程式碼**（`cli_connect`、`cli_register`、`cli_login`、`cli_server_info`、`cli_link_start`、`cli_room_create`、`cli_room_join`、`cli_msg_send`、`cli_link_stop`、`cli_logout`、`cli_close`）與共用函式庫 `libchatnet.a`，不重複實做協定編解碼。

```c
int bench_setup_room(const char *host, uint16_t port, int timeout_ms,
                     const char *room_name, uint32_t *out_room_id);

void *bench_worker_run(void *arg);
```

- **單一執行緒流程**：
  1. `cli_connect` → `cli_register("bench_u_<id>", ...)`（`status == 0` 或 `ACCOUNT_EXISTS (2)` 皆視為成功）→ `cli_login` → `cli_link_start`（背景接收執行緒自動處理 `OP_PING` 與累計 `OP_MSG_PUSH`）→ `cli_room_join`。
  2. `Barrier #1 (barrier_online)`：確保所有執行緒同時在線後，主執行緒以 `cli_server_info` 驗證 `online_users >= N`。
  3. `Barrier #2 (barrier_start)`：全部執行緒同步起跑。
  4. 迴圈發送 `msgs_per_client` 筆 `cli_msg_send`，以 `CLOCK_MONOTONIC` 量測每筆 RTT（ms）寫入 `samples_ms[]`；失敗計入 `err_count`。
  5. `Barrier #3 (barrier_done)`：等待全體發送完成後 `cli_link_stop` + `cli_logout`。
- **防死鎖保證**：即使前置連線/登入失敗（`setup_err != 0`），該執行緒仍會通過全部三個 Barrier，避免其他執行緒永久卡死。

---

## 5. 執行方式與自動化腳本

### 一鍵自動化腳本（自動啟動既有 `chat-server` → 執行壓測 → 優雅關閉）

```bash
# 預設：4 Worker、100 併發執行緒 × 每連線 10 則訊息
make stress
# 或直接執行腳本並以環境變數調整參數
CLIENTS=200 MSGS=20 WORKERS=4 ./scripts/stress_test.sh
```

### 手動對既有 `chat-server` 執行壓測

```bash
./build/chat-server -p 8888 -w 4
./build/chat-bench -h 127.0.0.1 -p 8888 -n 100 -m 10
```

| exit code | 意義 |
|---|---|
| `0` | 壓測通過：全體連線成功、`online_users >= n_clients` 且無失敗請求 |
| `1` | 連線/登入失敗、有請求失敗、或 `online_users < n_clients` |
| `2` | 命令列參數錯誤 |

### 實測輸出範例（100 併發連線）

```text
=== Chat-Room Stress Test Report ===
Target            : 127.0.0.1:18888 (room_id=3)
Concurrency       : 100 threads x 10 msgs/thread
Peak Online Users : 100 (server SHM, expected >= 100)
Server Req Delta  : 1408 (server SHM total_requests)
Setup Failures    : 0
Messages OK / Err : 1000 / 0 (pushes received: 51572)
Elapsed Time      : 0.046 s
Throughput        : 21831.45 req/s
Latency (ms)      : min=0.276  avg=3.842  p50=3.493  p95=6.625  p99=7.377  max=9.358
```
