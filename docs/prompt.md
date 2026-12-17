# 互動式欄位輸入（`client/prompt` 模組）

對應標頭檔與實做：[client/include/prompt.h](../client/include/prompt.h)、[client/src/prompt.c](../client/src/prompt.c)。

`chat-room` 的註冊、登入要逐一讀取帳號、密碼、顯示名稱等欄位。本模組把「印提示、讀一行、
密碼不回顯、長度檢查」封裝成單一函式，與 CLI 流程分開，可以用記憶體中的 `FILE *` 做
單元測試。

---

## 1. 介面

```c
#define PROMPT_LINE_CAP 512

typedef enum {
    PROMPT_OK       = 0,
    PROMPT_EOF      = -1,
    PROMPT_TOO_LONG = -2,
    PROMPT_EMPTY    = -3
} PromptResult;

int prompt_field(FILE *in, FILE *err, const char *label,
                 char *buf, size_t max, int secret);
```

| 參數 | 說明 |
|---|---|
| `in` | 輸入來源（CLI 傳 `stdin`，測試傳 `fmemopen` 的 stream） |
| `err` | 提示與錯誤訊息的輸出（CLI 傳 `stderr`） |
| `label` | 欄位名稱，例如 `Account`；提示印成 `Account: ` |
| `buf` | 輸出，**至少 `max + 1` bytes**；成功時為 NUL 結尾的欄位內容 |
| `max` | 欄位長度上限（bytes），須小於 `PROMPT_LINE_CAP` |
| `secret` | 非 0 時，若 `in` 是終端機就關閉回顯 |

回傳 `PROMPT_OK`，或下表的失敗原因；失敗時已把訊息印到 `err`，`buf` 內容未定義。

| 回傳 | 情況 | 印到 `err` 的訊息 |
|---|---|---|
| `PROMPT_EOF` | 讀到 EOF，沒有任何內容 | `Incomplete input: missing <label>` |
| `PROMPT_TOO_LONG` | 去掉行尾後超過 `max` bytes | `<label> is too long (max <max> bytes)` |
| `PROMPT_EMPTY` | 空行 | `<label> cannot be empty` |

`max >= PROMPT_LINE_CAP`、`NULL` 參數屬於呼叫端錯誤，回 `PROMPT_EOF` 並不讀取。

---

## 2. 行為

- **逐行讀取**：以 `PROMPT_LINE_CAP` bytes 的內部 buffer 讀一行，去掉行尾的 `\n` 與
  `\r`（支援 CRLF）。最後一行沒有換行也照常接受。
- **超長行**：一行超過內部 buffer 時，把該行剩餘部分讀掉丟棄，再回 `PROMPT_TOO_LONG`，
  下一次呼叫從下一行開始，不會把殘留內容誤當成下一個欄位。
- **密碼不回顯**：`secret` 且 `isatty(fileno(in))` 且 `tcgetattr` 成功時，讀取前關掉
  `ECHO`、讀完還原並補印換行。讀取期間以 `sigaction` 暫時換上 `SIGINT` handler：先還原
  終端機設定再 `_exit(130)`，避免終端機停在不回顯的狀態；讀完後還原原本的 handler。
  handler 只呼叫 async-signal-safe 的 `tcsetattr`、`write`、`_exit`。
- **`in` 不是終端機**：不動 termios，直接讀，`secret` 不影響結果。

---

## 3. 測試（`tests/test_prompt.c`）

以 `fmemopen` 提供輸入、`open_memstream` 收集 `err`：

- LF、CRLF、最後一行沒有換行都能讀出正確內容，並印出 `<label>: ` 提示
- 長度剛好 `max` 通過；`max + 1` 回 `PROMPT_TOO_LONG` 並印出上限
- 超過 `PROMPT_LINE_CAP` 的行回 `PROMPT_TOO_LONG`，下一次呼叫讀到的是下一行
- 空行回 `PROMPT_EMPTY`、EOF 回 `PROMPT_EOF`，各自印出對應訊息
- `secret` 對非終端機輸入不影響結果
- `NULL` 參數、`max >= PROMPT_LINE_CAP` 回 `PROMPT_EOF`

終端機不回顯與 `SIGINT` 還原需要真的終端機，以 Python `pty` 手動驗證（見
[client_main.md](client_main.md) §4.2）。
