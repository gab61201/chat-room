# 聊天畫面（`client/tui` 與 `client/tui_text` 模組）

對應：[client/include/tui.h](../client/include/tui.h)、[client/src/tui.c](../client/src/tui.c)、
[client/include/tui_text.h](../client/include/tui_text.h)、[client/src/tui_text.c](../client/src/tui_text.c)。

登入成功後的全螢幕聊天介面。邏輯都在應用層（[client_app.md](client_app.md)），本單元只負責
畫面與鍵盤：把 `AppLog` 畫出來、收集輸入列、按 Enter 交給 `app_submit`。

---

## 1. 畫面

```text
┌──────────────────────────────────────────────┐
│ chat-room │ Alice │ lobby                     │  ← 第 0 行：狀態列（反白）
│ Joined lobby (2 members)                      │
│ ── lobby last 1 messages ──                   │  ← 第 1 ~ LINES-2 行：訊息紀錄
│ [00:01] Bob: early                            │     （最新的在最下面，過長自動換行）
│ [00:02] Alice: hi all                         │
│ > typing text_                                │  ← 最後一行：輸入列
└──────────────────────────────────────────────┘
```

- 狀態列：`chat-room │ <使用者> │ <房名>`，不在房間時顯示 `No room joined`；斷線後顯示
  `Disconnected, press any key to exit`。
- 訊息紀錄依終端機寬度換行，寬度以 `wcwidth` 計算（中文佔 2 格）。
- 輸入列太長時只顯示最後能放下的部分。

## 2. 按鍵

| 按鍵 | 動作 |
|---|---|
| 一般字元（含中文） | 加到輸入列，上限 `TUI_INPUT_MAX = 4096` bytes，超過的字元忽略 |
| Backspace（`KEY_BACKSPACE`、127、8） | 刪除最後一個字元（整個 UTF-8 字元） |
| Enter（`\n`、`\r`、`KEY_ENTER`） | 把輸入列交給 `app_submit`，清空輸入列 |
| Ctrl-C、Ctrl-D（輸入列為空時） | 等同 `/quit` |
| 視窗大小改變（`KEY_RESIZE`） | 重畫 |

終端機使用 `raw()` 模式，所以 Ctrl-C 以字元 3 送進來，不會直接中止程式而留下壞掉的終端機。

## 3. 執行緒與事件迴圈

```text
tui_run(app):
  setlocale、initscr、raw、noecho、keypad、nodelay
  loop:
    畫面重畫（狀態列、訊息紀錄、輸入列）
    poll({stdin, applog_wake_fd}, ∞)
      wake 可讀  → applog_drain_wake，下一輪重畫
      stdin 可讀 → 反覆 get_wch 直到 ERR，處理按鍵
    app_should_quit → 結束，回 0
    app_disconnected → 狀態列提示，等任一鍵，回斷線原因
  endwin
```

- **只有 UI 執行緒呼叫 ncurses**（ncurses 不是 thread-safe）。收訊執行緒只寫 `AppLog`，
  再透過 wake pipe 叫醒 UI。
- `app_submit` 是同步的：請求等待回應期間（最多 `timeout_ms`）畫面不更新，按鍵會留在
  終端機緩衝區，回應後繼續處理。

## 4. 純文字輔助（`tui_text`，不依賴 ncurses）

```c
#define TUI_INPUT_MAX 4096

typedef struct { char buf[TUI_INPUT_MAX + 1]; size_t len; } TuiInput;

void   tui_input_clear(TuiInput *in);
int    tui_input_add(TuiInput *in, const char *utf8, size_t n); /* 0 或 -1（放不下） */
void   tui_input_backspace(TuiInput *in);                       /* 刪最後一個 UTF-8 字元 */

int    tui_text_width(const char *s, size_t n);   /* 顯示寬度 */
size_t tui_wrap(const char *s, int width,
                size_t *starts, size_t *lens, size_t max_rows); /* 回傳行數 */
size_t tui_tail_fit(const char *s, int width);    /* 從哪個位元組開始，尾端剛好放得下 */
```

- `tui_wrap` 依顯示寬度把一行切成多列，不會把 UTF-8 字元切成兩半；空字串為 1 列。
- 無效的 UTF-8 位元組當成寬度 1 的單一字元處理，不會卡住。
- 控制字元（寬度 < 0）當成寬度 0。

## 5. 接上 `chat-room -l`

```text
run_login 成功後：
  stdin 或 stdout 不是終端機 → 維持原本行為：印「登入成功」並登出（腳本與既有測試使用）
  兩者都是終端機             →
    app_init → cli_link_start(app_handlers) → applog_append("Welcome, <name>! Type /help for commands, /quit to exit")
    rc = tui_run(app)
    rc == 0（/quit）：cli_link_send(OP_LOGOUT)
    cli_link_stop → app_destroy
    斷線：endwin 之後 stderr 印 "Disconnected from server: <reason>"，exit 3
```

| 結果 | exit code |
|---|---|
| `/quit`、Ctrl-C、Ctrl-D | 0 |
| 連線中斷 | 3 |

## 6. 實做備註

- **終端機模式**：`raw()` 讓 Ctrl-C / Ctrl-D 以字元送進來；`nonl()` 讓 Enter 保持為
  `\r`；`nodelay()` 讓 `get_wch` 不阻塞，等待統一交給 `poll`。
- **畫訊息紀錄**：每次重畫在鎖內用 `applog_tail` 複製最新的 `LINES - 2` 行（每行至少占
  一列，所以一定夠），放開鎖後由下往上依 `tui_wrap` 排列；一行若比可用列數還多，只畫
  它的尾端。
- **重畫時機**：每次 `poll` 返回都整個重畫（`erase` 後重畫，ncurses 只送出有變化的
  部分）。`SIGWINCH` 讓 `poll` 以 `EINTR` 返回，接著 `get_wch` 取得 `KEY_RESIZE`。
- **終端機消失**：stdin 出現 `POLLHUP` / `POLLERR` 時視同 `/quit`，不會空轉。
- **離開順序**（`run_chat`）：`tui_run` 返回（已 `endwin`）→ 正常離開時以
  `cli_link_send` 送 `OP_LOGOUT` → `cli_link_stop` → `app_destroy` → 回到
  `chat_room_main` 關閉 socket。`cli_link_stop` 之後不會再有回呼，`App` 才能安全釋放。
- **手動驗證**（Python `pty` 對真的 `chat-server`）：中文顯示名稱出現在狀態列；輸入
  「你好x」後按兩次 Backspace 刪掉 `x` 與整個「好」；縮成 40×10 後依新尺寸重畫；
  `/list` 顯示 server 的 `not implemented`；Ctrl-C exit 0。

## 7. 測試

- `tests/test_tui_text.c`（單元測試）：輸入列加字、上限、中英文混合的 backspace；
  中文寬度；換行切點（含寬字元跨界、空字串、寬度 1）；尾端裁切。
- `tests/test_client_tui.c`（黑箱）：以 `forkpty` 在 80×24 的虛擬終端機執行
  `chat-room -l`，假 server（fork 的子行程）依序驗證並回應 LOGIN、JOIN、HISTORY、
  MSG_SEND，再推播一則 Bob 的訊息，最後收到 `OP_LOGOUT`。測試端依序輸入帳密、
  `/join 7`、`hello`，等畫面出現 Bob 的訊息後輸入 `/quit`；驗證假 server 收到的封包順序
  與內容、`chat-room` exit 0。
- 同檔另驗證：聊天畫面按 Ctrl-C 送出 `OP_LOGOUT` 並 exit 0；server 在登入後關閉連線時，
  畫面提示「按任意鍵離開」，按鍵後 exit 3，stderr 有「與伺服器的連線中斷：伺服器關閉了
  連線」。假 server 以 `shutdown(SHUT_WR)` 關閉：直接 `close()` 而 client 的 `PONG` 還沒
  讀走時會送出 RST，client 會回報成「網路錯誤」。
- `test_client_tui` 連續 10 次通過。
