# 日誌模組（`log` 模組）

對應標頭檔與實做：[common/include/log.h](../common/include/log.h)、[common/src/log.c](../common/src/log.c)。

本模組提供全專案共用的輕量日誌輸出，供 server（多行程）與 client（多執行緒）記錄運行狀態。設計原則為**不中斷主程式**：所有錯誤路徑（寫入失敗、參數非法）皆靜默忽略，日誌本身不應該讓程式掛掉。

---

## 1. 輸出格式

每筆日誌固定為單行，格式如下：

```text
YYYY-MM-DD HH:MM:SS [LEVEL] message
```

實際範例：

```text
2026-12-11 01:36:27 [INFO ] Server listening on 0.0.0.0:9000
2026-12-11 01:36:31 [WARN ] Login failed for user "alice" (attempt 3)
2026-12-11 01:36:40 [ERROR] shm_open("/chat_shm") failed: No such file or directory
```

- **時間戳**：UTC 時間（`clock_gettime(CLOCK_REALTIME)` + `gmtime_r`），固定 19 字元。
- **等級標籤**：固定 5 字元寬度（`DEBUG`、`INFO `、`WARN `、`ERROR`），便於目視對齊。
- **訊息**：printf 風格格式化字串，最長 511 字元（超出部分由 `vsnprintf` 截斷）。

---

## 2. 兩層日誌控制（Compile-time + Runtime）

本模組支援 **編譯期（Compile-time）** 與 **執行期（Runtime）** 兩層 Debug Log 控制：

### 2.1 編譯期控制（`LOG_COMPILE_DEBUG`）

由編譯巨集 `LOG_COMPILE_DEBUG` 控制（`Makefile` 透過 `DEBUG=1`／`DEBUG=0` 傳入 `-DLOG_COMPILE_DEBUG=$(DEBUG)`，預設為 `1`）：

- `LOG_COMPILE_DEBUG=1`：編譯進 `LOG_DEBUG` 程式碼，`LOG_DEBUG_MSG(...)` 展開為 `log_msg(LOG_DEBUG, ...)`，是否實際輸出由執行期門檻決定。
- `LOG_COMPILE_DEBUG=0`：`LOG_DEBUG_MSG(...)` 在前處理階段直接展開為 `((void)0)`（零執行期開銷、不求值參數），且 `log_msg()` 內部對 `LOG_DEBUG` 直接返回；**即使執行期將門檻設為 `LOG_DEBUG`，也不會輸出任何 DEBUG 訊息**。

### 2.2 執行期等級與過濾

`LogLevel` 由低至高排列，`log_msg` 僅在 `level >= min_level` 時輸出：

| 常數 | 值 | 用途 |
|---|---|---|
| `LOG_DEBUG` | `0` | 開發除錯細節（封包走向、內部狀態） |
| `LOG_INFO` | `1` | 預設等級。重要事件（啟動、連線建立、關閉） |
| `LOG_WARN` | `2` | 可恢復的異常（登入失敗、封包捨棄） |
| `LOG_ERROR` | `3` | 無法繼續的狀態（IPC 初始化失敗、DB 開啟失敗） |

未呼叫 `log_init()` 時，預設輸出至 `stderr`、最低等級為 `LOG_INFO`。

---

## 3. API 規格

### `log_init`
```c
int log_init(FILE *stream, LogLevel min_level);
```
- **輸入**：輸出串流 `stream`（`NULL` 表示預設 `stderr`）、最低列印等級 `min_level`。
- **行為**：設定全域輸出串流與過濾門檻。於程式啟動時呼叫一次即可。
- **輸出**：成功回傳 `0`；`min_level` 非法（超出 `LOG_DEBUG..LOG_ERROR`）回傳 `-1` 且不變更任何狀態。

### `log_set_level`
```c
int log_set_level(LogLevel min_level);
```
- **輸入**：新的最低列印等級。
- **行為**：執行期動態調整過濾門檻（例如除錯模式下把等級降到 `LOG_DEBUG`），不影響輸出串流。
- **輸出**：成功回傳 `0`；等級非法回傳 `-1` 且不變更狀態。

### `log_parse_level`
```c
int log_parse_level(const char *name, LogLevel *out);
```
- **輸入**：等級名稱字串 `name`（不區分大小寫，接受 `"debug"`、`"info"`、`"warn"`、`"error"`）與輸出指標 `out`。
- **輸出**：成功寫入 `*out` 並回傳 `0`；`name` 或 `out` 為 `NULL` 或非合法名稱時回傳 `-1` 且不修改 `*out`。

### `log_debug_compiled`
```c
int log_debug_compiled(void);
```
- **輸出**：回傳編譯期 `LOG_COMPILE_DEBUG` 狀態（`1` 表示已編入 debug log，`0` 表示已於編譯期關閉）。

### `LOG_DEBUG_MSG`
```c
LOG_DEBUG_MSG(fmt, ...);
```
- **行為**：編譯期 `LOG_COMPILE_DEBUG != 0` 時展開為 `log_msg(LOG_DEBUG, fmt, ...)`；`LOG_COMPILE_DEBUG == 0` 時展開為 `((void)0)`，不對參數求值。

### `log_msg`
```c
void log_msg(LogLevel level, const char *fmt, ...);
```
- **輸入**：日誌等級 `level`、printf 風格格式化字串 `fmt` 與對應參數。
- **行為**：
  1. 以下情況**直接返回、不輸出**：串流未設定、`fmt == NULL`、`level` 非法、`level < min_level`。
  2. 將時間戳、等級標籤與訊息經 `vsnprintf` 組入單一整行緩衝區。
  3. 以**單次 `fprintf`** 寫出整行。
- **輸出**：無回傳值；寫入失敗（如碟滿）靜默忽略。

---

## 4. 執行緒安全設計

client 為多執行緒架構（TUI 渲染執行緒 + 網路收發執行緒），可能同時呼叫 `log_msg`。本模組**不額外加 `pthread_mutex`**，原因如下：

- 每筆日誌以「一次 `vsnprintf` 組行 + 一次 `fprintf` 寫出」完成，而 glibc 的 stdio 對 `FILE*` 具有內部鎖，**單次 `fprintf` 已保證原子性**，不同執行緒的日誌不會交錯混行。
- server 為多行程架構，各行程持有獨立的 `FILE*`，天生無競爭。

**注意事項**：若日後實做改為分段輸出（例如分兩次寫入時間戳與訊息）或改用低階 `write()` 直寫 fd，stdio 內部鎖將不再涵蓋，屆時必須補上自己的鎖。

---

## 5. 使用範例

```c
#include "log.h"

int main(void) {
    log_init(NULL, LOG_INFO);          /* 預設 stderr、INFO 起跳 */
    log_msg(LOG_INFO, "listening on port %d", 9000);

    if (some_failure()) {
        log_msg(LOG_ERROR, "failed: %s", strerror(errno));
    }
    return 0;
}
```

測試方式見 [tests/test_log.c](../tests/test_log.c)：以 `fmemopen()` 將輸出擷取到記憶體緩衝區，驗證格式、等級過濾與非法參數防呆。