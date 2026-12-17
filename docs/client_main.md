# chat-room 主程式設計（client/src/main.c）

對應：[client_conn.md](client_conn.md)（連線與請求）、[prompt.md](prompt.md)（欄位輸入）、README「模組與目錄規劃」。

## 1. 定位與範圍

把 `client/conn` 與 `client/prompt` 模組包成可執行檔 `build/chat-room`，讓使用者能從命令列查詢 server
狀態、註冊與登入。本單位**只做組裝**：參數解析、互動式輸入、呼叫 `cli_*`、把結果轉成
文字輸出與 exit code；不新增協定邏輯。

**納入本單位**：

1. `client/src/main.c`：參數解析、依模式決定要讀哪些欄位、生命週期、exit code。
   讀取單一欄位（提示、不回顯、長度檢查）交給 `prompt_field`。
2. `client/include/client_main.h`：公開 `chat_room_main()`（同 server 端
   `chat_server_main()` 的做法），`main()` 只呼叫它。
3. Makefile：`build/chat-room` 目標、`test_client_main` 黑箱測試。

**明確排除**：

- 登入後的聊天介面：見 [client_tui.md](client_tui.md)。在終端機上登入成功會進入聊天畫面；
  stdin 或 stdout 不是終端機時（腳本、本文件的測試）維持「印出結果、送 `OP_LOGOUT` 後結束」。
- 斷線重連、設定檔。

## 2. 命令列介面

```text
Usage: build/chat-room [-h host] [-p port] [-r | -l]

  (no -r/-l)  Query server status (online users, total rooms, total requests)
  -r          Register a new account
  -l          Log in
  -h host     Server address (IPv4/IPv6/hostname, default 127.0.0.1)
  -p port     Server port (1-65535, default 8888)
```

- 未知選項、缺參值、port 非法、`-r` 與 `-l` 同時出現 → usage 印到 stderr，**exit 2**。
- 參數解析採手寫迴圈，與 server 端一致。

## 3. 輸入

互動式輸入，提示文字印到 **stderr**，讓 stdout 只放結果，方便測試與 pipe 使用。

| 模式 | 依序讀取 |
|---|---|
| `-r` | 帳號、密碼、確認密碼、顯示名稱 |
| `-l` | 帳號、密碼 |

- 每個欄位以 `prompt_field(stdin, stderr, ...)` 讀取：逐行讀、接受 CRLF、密碼欄位在
  終端機上不回顯、讀密碼時 `SIGINT` 會先還原終端機再 exit 130。細節見
  [prompt.md](prompt.md)。
- stdin 不是終端機（pipe、重導向）時直接逐行讀，黑箱測試靠這條路徑餵資料。
- `-r` 先讀與 `-l` 相同的帳號、密碼，再讀確認密碼與顯示名稱。
- **本地檢查**（送出前）：
  - 欄位為空、超過上限（帳號 64、密碼 128、顯示名稱 64 bytes）
  - 兩次密碼不一致（`-r`）
  - 讀到 EOF 前欄位不齊

  以上皆印錯誤訊息到 stderr，**exit 1**，不連線。

## 4. 流程與輸出

```text
chat_room_main(argc, argv)：
  1. 解析參數；失敗 → usage，exit 2
  2. -r / -l：讀取輸入並做本地檢查；失敗 → exit 1
  3. cli_connect(host, port, CLI_DEFAULT_TIMEOUT_MS)；失敗 → exit 3
  4. 依模式呼叫：
       無   → cli_server_info
       -r   → cli_register
       -l   → cli_login；成功後在終端機上進入聊天畫面（client_tui.md §5），
              否則印出結果並 cli_logout
  5. 依結果輸出並回傳 exit code（§5）
  6. cli_close
```

成功時的 stdout：

```text
（狀態查詢）
Online users: 3
Total rooms: 2
Total requests: 12345

（註冊）
Registration succeeded: user_id = 7

（登入，stdin 或 stdout 不是終端機時）
Login succeeded: Alice (user_id = 7)
```

業務失敗時，stderr 印出對應 packet.md §4.8 的說明：

| status | 訊息 |
|---|---|
| 1 `INVALID_CREDENTIALS` | Invalid account or password |
| 2 `ACCOUNT_EXISTS` | Account already exists |
| 3 `ACCOUNT_BLOCKED` | Account temporarily locked due to too many failed logins; please try again later |
| 9 `INVALID_INPUT` | Invalid input format |
| 10 `INTERNAL_ERROR` | Internal server error |
| 其他 | Failed (status = N) |

連線或協定錯誤時，stderr 印出原因；`CLI_ERR_SERVER` 另外附上 server 給的
`last_err_code` 與 `last_err_msg`，例如 `Server error 5: not implemented`。

### 4.1 錯誤訊息

本地檢查（stderr，exit 1；前三列由 `prompt_field` 印出）：

| 情況 | 訊息 |
|---|---|
| 讀到 EOF | `Incomplete input: missing <field>` |
| 超過上限 | `<field> is too long (max N bytes)` |
| 空白 | `<field> cannot be empty` |
| 兩次密碼不同 | `Passwords do not match` |

連線與協定錯誤（stderr，exit 3）：

| `CliError` | 訊息 |
|---|---|
| `CLI_ERR_CONNECT` | `Unable to connect to host:port` |
| `CLI_ERR_TIMEOUT` | `Timed out waiting for server response` |
| `CLI_ERR_CLOSED` | `Server closed the connection` |
| `CLI_ERR_PROTO` | `Received malformed server response` |
| `CLI_ERR_SERVER` | `Server error <code>: <message>` |
| `CLI_ERR_IO`、其他 | `Network error` |

業務失敗與上表（`CLI_ERR_CONNECT`、`CLI_ERR_SERVER` 以外）的文字來自 `cli_status_text` /
`cli_error_text`（[client_conn.md](client_conn.md) §5.1），與聊天畫面共用。

### 4.2 實做備註

- **欄位 buffer**：`Credentials` 依各欄位上限配置（`CLI_*_MAX + 1`），讀行用的大 buffer
  在 `prompt_field` 內部。
- **結果對應**：`report_result` 把包裝函式的回傳值統一轉成 exit code：`< 0` 交給
  `report_cli_error`（exit 3）、`> 0` 交給 `report_status`（exit 1）、`0` 為成功，
  註冊與登入只各自處理成功時的輸出。
- **登入之後**：在終端機上交給 `run_chat`（聊天畫面，見 client_tui.md §5）；否則
  `run_login` 呼叫 `cli_logout`，之後 `chat_room_main` 的 `cli_close` 遇到 `fd = -1`
  不做事。
- **提示與回顯**：`prompt_field` 先關閉回顯再印出標籤，看到「密碼：」後立刻輸入的內容
  也不會被回顯。
- **手動驗證**（以 Python `pty` 模擬終端機）：帳號會回顯、密碼不會；讀密碼時送 `^C`，
  程式 exit 130 且終端機 `ECHO` 已還原。

## 5. exit code

| exit code | 意義 |
|---|---|
| 0 | 成功 |
| 1 | 請求被拒：本地輸入檢查失敗，或 server 回業務失敗 `status` |
| 2 | 參數錯誤（usage），與 `chat-server` 一致 |
| 3 | 連線、逾時、協定錯誤，或 server 回 `OP_ERROR_RESP` |
| 130 | 讀密碼時被 `SIGINT` 中斷 |

## 6. 測試（`tests/test_client_main.c`）

黑箱測試：fork + exec `build/chat-room`，stdin 用 pipe 餵輸入，收集 stdout、stderr 與
exit code。

| 情境 | 對手 | 預期 |
|---|---|---|
| 參數錯誤（未知選項、`-p 0`、`-r -l`） | 不需要 server | exit 2，stderr 有 usage |
| 連不上（沒人聽的 port） | 不需要 server | exit 3 |
| 狀態查詢 | 測試行程內 fork 的假 server，回固定的 `OP_SERVER_INFO_RESP` | exit 0，stdout 三行數字正確 |
| 註冊成功、重複註冊 | 真的 `chat-server` | exit 0 並印 user_id；第二次 exit 1、印「帳號已被使用」 |
| 登入成功、密碼錯誤 | 真的 `chat-server` | exit 0 並印顯示名稱；錯誤 exit 1、印「帳號或密碼錯誤」 |
| 本地檢查（空欄位、兩次密碼不一致、EOF） | 不需要 server | exit 1 |

- 狀態查詢用假 server，因為真的 server 尚未實做 `OP_SERVER_INFO_REQ`。
- 真的 server 以 `-h 127.0.0.1 -p 18892 -w 1` 啟動。與 `test_server_main` 相同，啟動前與
  結束後刪除 `build/chat.db*` 並 `shm_unlink("/chat_shm")`，每次從乾淨狀態開始。
- 本地檢查的情境把 `-p` 指向「有 bind 但沒有 listen」的 port：若程式誤在檢查前連線，
  會得到 exit 3 而不是 1，測試即可分辨。
- 另驗證：輸入行尾為 `\r\n` 也能正確處理；登入成功時 stdout 不含提示文字。
- 密碼不回顯需要真的終端機，自動測試只走 pipe 路徑；不回顯行為以手動驗證。
