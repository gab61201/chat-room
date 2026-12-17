# 壓力測試工具設計（`bench/chat-bench`）

對應模組：`bench/include/bench_stats.h`、`bench/src/stats.c`、`bench/src/main.c`。

本工具以多執行緒（`pthread`）同時建立多條真實 TCP 連線，動態連結共用函式庫 `libchatnet.so`，用於：
1. 提供伺服器同時處理 **≥ 10（可擴充至 ≥ 100）併發客戶端** 的執行期證明（Runtime Proof）。
2. 量測訊息發送吞吐量（Throughput, req/s）與往返延遲分佈（avg / p50 / p95 / p99 ms）。

---

## 1. 命令列介面

```text
用法：./build/chat-bench [-h host] [-p port] [-n clients] [-m msgs] [-t timeout_ms] [-d]

  -h host        伺服器位址（預設 127.0.0.1）
  -p port        伺服器埠（1–65535，預設 8888）
  -n clients     併發 client 數（1–1000，預設 20）
  -m msgs        每個 client 發送的訊息數（1–10000，預設 10）
  -t timeout_ms  單次 socket 收發逾時毫秒（預設 10000）
  -d             開啟 debug 日誌
```

| exit code | 意義 |
|---|---|
| `0` | 壓測完成：所有 client 成功連線登入、`online_users >= clients` 且無失敗請求 |
| `1` | 連線失敗、有請求失敗、或 server 回報 `online_users < clients` |
| `2` | 命令列參數錯誤 |

---

## 2. 運作流程

```text
1. 準備階段（主執行緒）：
   - 建立控制連線，註冊並登入管理帳號 bench_ctrl_<pid>
   - 建立公開聊天室 bench_room_<pid>，取得 room_id，登出關閉控制連線

2. 併發建立連線（N 條 pthread）：
   - 每條執行緒各自 TCP 連線至 host:port
   - 註冊 bench_<pid>_<i> → 登入 → 加入 room_id
   - Barrier #1：等待全部 N 個 client 同時處於登入在線狀態

3. 併發在線證明（Runtime Proof）：
   - thread 0 送出 OP_SERVER_INFO_REQ，讀取 server shm 回報之 online_users
   - 記錄 online_users（驗證 >= N）
   - Barrier #2：全部 N 個 client 同步起跑並開始計時

4. 併發壓測階段：
   - 每個 client 依序送出 M 則 OP_MSG_SEND，量測至收到對應 seq 之 OP_MSG_ACK 的 RTT（ms）
   - 收包迴圈中自動回覆 OP_PING → OP_PONG，並累計收到的 OP_MSG_PUSH
   - Barrier #3：等待全部 client 完成發送，再各自 OP_LOGOUT 關閉連線

5. 統計與輸出：
   - 呼叫 bench_stats_compute() 計算 throughput 與 min/avg/p50/p95/p99/max 延遲
   - 印出摘要報表至 stdout
```

---

## 3. 統計模組規格（`bench_stats`）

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

- **輸入**：延遲樣本陣列 `samples_ms`（就地排序，單位 ms）、樣本數 `n_samples`、失敗數 `total_err`、總耗時 `elapsed_sec`、輸出結構 `out`。
- **百分位計算**：排序後取索引 `idx = (size_t)ceil(p * (double)n_samples) - 1`（夾於 `[0, n_samples - 1]`），符合 nearest-rank 定義。
- **邊界**：
  - `out == NULL` 或 `(samples_ms == NULL && n_samples > 0)` → 回傳 `-1`。
  - `n_samples == 0` → 延遲欄位全為 `0.0`，`total_ok = 0`，回傳 `0`。
  - `elapsed_sec <= 0.0` → `throughput_rps = 0.0`。
