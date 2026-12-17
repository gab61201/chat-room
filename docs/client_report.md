# Client 實作講解報告（`chat-room`）

> 本報告把 client 端的程式碼由下往上串起來講解：先看分層架構，再逐層說明每個模組「解決什麼問題、怎麼解決、為什麼這樣設計」，最後走過一次完整的使用流程與測試策略。各模組的完整規格請見文末「延伸閱讀」所列的設計文件。

---

## 1. 一句話總覽

`build/chat-room` 是一個用 C 寫的**多執行緒 TUI 聊天客戶端**：用原生 TCP 和自訂的 14-byte 二進位協定與 server 溝通，登入前採「一問一答」的同步模式，登入後改由**一條收訊執行緒獨佔 socket**，UI 執行緒透過它發請求，同時接收 server 的推播與心跳，畫面用 ncurses 顯示。

| 項目 | 內容 |
|---|---|
| 語言 / 標準 | C11（`_Atomic`、POSIX threads） |
| 外部依賴 | `ncursesw`、`pthread`；共用函式庫 `build/libchatnet.a`（協定、Socket、Payload 編解碼） |
| 原始碼規模 | `client/src` 約 2,260 行、`client/include` 約 410 行 |
| 測試 | 9 個測試執行檔（單元 7 個 + 黑箱 2 個），目前全部通過 |

---

## 2. 分層架構

```mermaid
flowchart TB
    subgraph L5["入口層"]
        MAIN["main.c<br/>參數解析、模式分派、exit code"]
        PROMPT["prompt.c<br/>互動式欄位輸入（密碼不回顯）"]
    end
    subgraph L4["畫面層"]
        TUI["tui.c<br/>ncurses 事件迴圈"]
        TUITEXT["tui_text.c<br/>UTF-8 輸入列、顯示寬度、換行"]
    end
    subgraph L3["應用層"]
        APP["app.c<br/>AppLog、指令執行、推播處理"]
        CMD["command.c<br/>輸入列 → Command（純函式）"]
    end
    subgraph L2["請求層"]
        CHAT["chat.c<br/>房間/訊息/歷史的具型別請求"]
        LINK["link.c<br/>收訊執行緒 + 請求轉交"]
        CONN["conn.c<br/>TCP 連線 + 同步請求"]
    end
    subgraph L1["共用層 libchatnet.a"]
        NET["net.c<br/>send_all / recv_exact / 收發封包"]
        PROTO["protocol.c<br/>Header 編解碼 + CRC32"]
        PL["payload.c<br/>欄位編解碼 PlWriter/PlReader"]
    end

    MAIN --> PROMPT
    MAIN --> CONN
    MAIN --> TUI
    TUI --> TUITEXT
    TUI --> APP
    APP --> CMD
    APP --> CHAT
    CHAT --> LINK
    LINK --> CONN
    CONN --> NET
    CHAT --> PL
    CONN --> PL
    NET --> PROTO
```

**分層原則**：每一層只依賴下一層，且越往下越「不知道使用者的存在」。

- `conn` / `link` / `chat` 只認得位元組與錯誤碼，不印任何文字。
- `command` 是純函式，不做 I/O。
- `app` 決定要顯示什麼文字，但**完全不碰終端機**，所以能用假 server 自動測試。
- `tui` 只負責「把 `AppLog` 畫出來、把按鍵收進輸入列」。

這個切法讓最難測的部分（ncurses、真終端機）縮到最薄，其餘邏輯全部可以單元測試。

---

## 3. 兩個階段：登入前與登入後

client 的生命週期分成兩個截然不同的 I/O 模式，這是理解整個設計的關鍵。

| | 登入前（`conn`） | 登入後（`link`） |
|---|---|---|
| 誰讀 socket | 發請求的執行緒自己讀 | **只有收訊執行緒**讀 |
| 執行緒數 | 1 | 2（UI + 收訊） |
| server 主動送的封包 | 只有 `OP_PING`，在等回應時順便回 PONG | `OP_PING`、`OP_MSG_PUSH`、seq 0 錯誤，隨時可能到 |
| 逾時後 | 連線作廢（位元組流可能對不齊） | 連線仍可用（收訊執行緒總是讀完整包） |
| 用途 | 狀態查詢、註冊、登入 | 聊天室操作、訊息、歷史 |

為什麼要切換？登入前一次只做一件事，同步模型最簡單；登入後 server 會**隨時推播訊息**，而使用者也同時在打字——如果還讓 UI 執行緒自己讀 socket，就沒有人能在使用者發呆時收推播、回心跳。

---

## 4. 逐模組講解

### 4.1 `conn`：連線與同步請求

**問題**：送一個請求、等「屬於它的」回應，中間還可能夾著 server 的 PING。

**做法**：`cli_request` 用 seq 配對回應。

```text
seq = next_seq++（繞回時跳過 0）
送出請求
deadline = now + timeout
loop:
  以剩餘時間設定 SO_RCVTIMEO
  收一個完整封包
    OP_PING              → 回 OP_PONG，繼續等
    OP_ERROR_RESP(seq 相符或 0) → CLI_ERR_SERVER
    seq 相符且 opcode 正確 → 成功
    seq 相符但 opcode 錯  → CLI_ERR_PROTO
    其他                  → 丟棄，繼續等
```

**值得講的設計點**：

1. **seq 跳過 0**：協定規定 server 主動送出的封包 seq 為 0，client 避開 0，就不會把 PING 或推播誤認成回應。
2. **期限涵蓋整個請求**：`deadline` 只算一次，每輪用「剩餘時間」重設 `SO_RCVTIMEO`。否則 server 每秒丟一個無關封包，請求就永遠不會逾時。
3. **整包讀完再判斷**：即使要丟棄的封包也完整讀出，位元組流才不會錯位。
4. **錯誤碼分段**：包裝函式回傳 `>= 0` 是 server 的業務 `status`、`< 0` 是本地 `CliError`（`-300` 起，不與 `ProtoError`、`NetError` 等重疊）。呼叫端一個 `int` 就能分辨「server 說不行」與「網路壞了」。
5. **送出前先檢查欄位**：帳號 1–64、密碼 1–128 bytes 等，不合規格直接回 `CLI_ERR_INVALID_ARG`，不送出、也不消耗 seq。

包裝函式：`cli_register`、`cli_login`、`cli_server_info`、`cli_logout`。

### 4.2 `prompt`：互動式欄位輸入

**問題**：讀帳號密碼要處理 CRLF、超長行、空行、EOF，密碼要不回顯，而且使用者在輸入密碼時按 Ctrl-C 不能讓終端機卡在「不回顯」的狀態。

**做法**：`prompt_field(in, err, label, buf, max, secret)`

- 讀一行、去掉 `\r\n`；超長行把剩餘部分讀掉，**下一個欄位不會吃到殘留內容**。
- `secret` 且輸入是終端機時：關 `ECHO` → 讀 → 還原。期間暫時換上 `SIGINT` handler，handler 內只用 async-signal-safe 的 `tcsetattr`、`write`、`_exit(130)`。
- 先關回顯、**再印標籤**：避免使用者看到「密碼：」立刻打字時，前幾個字元被回顯（這是 commit `0e7771a` 修的 bug）。
- 參數吃 `FILE *`，測試用 `fmemopen` / `open_memstream` 就能驗證，不需要真終端機。

### 4.3 `main`：CLI 入口

```text
用法：chat-room [-h host] [-p port] [-r | -l]
```

```mermaid
flowchart TD
    A[parse_args] -->|失敗| X2[exit 2 usage]
    A --> B{模式}
    B -->|-r / -l| C[prompt 讀欄位 + 本地檢查]
    C -->|失敗| X1[exit 1]
    B -->|無| D
    C --> D[cli_connect]
    D -->|失敗| X3[exit 3]
    D --> E{模式}
    E -->|無| F[cli_server_info → 印三行數字]
    E -->|-r| G[cli_register → 印 user_id]
    E -->|-l| H[cli_login]
    H -->|stdin/stdout 不是終端機| I[印登入成功 → cli_logout]
    H -->|都是終端機| J[run_chat：進入聊天畫面]
```

**設計點**：

- **先檢查、後連線**：所有本地檢查在連線前完成。黑箱測試把 `-p` 指向「有 bind 但沒 listen」的 port，若程式誤在檢查前連線就會得到 exit 3 而非 1，藉此驗證順序。
- **提示印到 stderr、結果印到 stdout**：方便 pipe 與測試。
- **終端機判斷**：stdin 或 stdout 不是終端機時，登入成功只印結果就登出——腳本與既有測試走這條路，不會被卡在全螢幕畫面。
- **exit code 有意義**：0 成功、1 被拒、2 參數錯、3 連線/協定錯、130 Ctrl-C。

### 4.4 `link`：收訊執行緒與請求轉交（核心）

**問題**：登入後要同時做到「隨時收推播」、「自動回心跳」、「UI 能發請求並等到自己的回應」、「偵測斷線」。

**執行緒模型**：

```mermaid
sequenceDiagram
    participant UI as UI 執行緒
    participant L as CliLink（共享狀態）
    participant RX as 收訊執行緒
    participant S as Server

    UI->>L: cli_link_request（登記 pending seq）
    UI->>S: 送出請求（持 send_mu）
    UI->>L: pthread_cond_timedwait
    S-->>RX: OP_PING
    RX->>S: OP_PONG（持 send_mu）
    S-->>RX: OP_MSG_PUSH
    RX->>UI: on_push 回呼（不持鎖）
    S-->>RX: 回應（seq 相符）
    RX->>L: 填入 resp，p_done = 1，broadcast
    L-->>UI: 喚醒，回傳結果
```

**三把鎖各司其職**：

| 鎖 | 保護 | 為什麼需要 |
|---|---|---|
| `req_mu` | 一次只有一個請求在等回應 | TUI 只有一個輸入執行緒，一次一個請求已足夠；換來的是**不需要 pending 表**，配對只比對一個 seq |
| `mu` | 斷線狀態、pending 資訊、seq 配發 | 收訊執行緒與請求執行緒的共享狀態 |
| `send_mu` | socket 寫入 | 寫入有兩個來源（請求、PONG），必須一次寫完整包，不可交錯 |

鎖順序固定為 `req_mu → mu`，`send_mu` 從不與 `mu` 同時持有，回呼在**不持有任何鎖**時呼叫——這三條規則排除了死結。

**關鍵實作細節**（`client/src/link.c`）：

- **逾時後不會寫入失效 buffer**：請求返回前在 `mu` 內清掉 `has_pending`；收訊執行緒只在持 `mu` 且 `has_pending` 時寫入 `resp`。遲到的回應會被當成過期封包丟棄。
- **條件變數用 `CLOCK_MONOTONIC`**：系統時間被調整也不影響逾時判斷。
- **斷線偵測**：`SO_RCVTIMEO = 75 秒`。server 每 30 秒 PING 一次，75 秒容許連續錯過兩次探測再加網路延遲，才判定 server 已死。
- **停止**：`cli_link_stop` 用 `shutdown(fd, SHUT_RDWR)` 讓阻塞中的 `recv` 返回 EOF，再 `join`；**不關 fd**（fd 屬於 `CliConn`），也**不呼叫 `on_disconnect`**（主動停止不算斷線）。
- **驗證**：`test_link` 連跑 30 次通過，ThreadSanitizer 無警告。

### 4.5 `chat`：具型別的聊天請求

把協定 §4.4–4.6 的房間、訊息、歷史封包包成函式，上層不必碰位元組：

| 函式 | 封包 |
|---|---|
| `cli_room_list` | `OP_ROOM_LIST_REQ/RESP` |
| `cli_room_create` | `OP_ROOM_CREATE_REQ/RESP` |
| `cli_room_join` | `OP_ROOM_JOIN_REQ/RESP` |
| `cli_room_leave` | `OP_ROOM_LEAVE`（無回應，走 `cli_link_send`） |
| `cli_msg_send` | `OP_MSG_SEND` / `OP_MSG_ACK` |
| `cli_history` | `OP_HISTORY_REQ/RESP` |
| `cli_parse_push` / `cli_parse_error` | 解析推播與連線層錯誤 |

每個函式的流程都一樣：**檢查欄位 → `PlWriter` 組 payload → `cli_link_request` → `PlReader` 讀 status → status 為 0 才解析其餘欄位**。回應長度不足、字串超長或含 NUL 都回 `CLI_ERR_PROTO`，不信任 server 送來的資料。回應 buffer（最大 64 KiB）配置在 heap 上。

### 4.6 `command`：指令解析（純函式）

```text
/list [關鍵字]   /create <房名> [密碼]   /join <room_id> [密碼]
/leave          /history [筆數]          /help   /quit
其他文字 → 發言；//文字 → 發送以 / 開頭的文字
```

- **表格驅動**：每個指令一列 `{名稱, kind, 最少參數, 最多參數, 用法}`，參數個數檢查與「用法：」錯誤訊息都由表產生，新增指令只要加一列。
- **嚴格的數字解析**：只接受純十進位數字、超過 10 位直接拒絕再檢查範圍，避免 `strtoull` 對 `-1`、`7x` 寬鬆解析。
- **切 token 最多取 3 個參數**：比任何指令需要的多一個，用來判斷「參數過多」。

### 4.7 `app`：應用層（UI 與網路之間的橋）

```mermaid
flowchart LR
    subgraph UIT["UI 執行緒"]
        IN["輸入一行"] --> SUB["app_submit<br/>cmd_parse → do_join / do_say …"]
    end
    subgraph RXT["收訊執行緒"]
        PUSH["on_push / on_disconnect"]
    end
    SUB --> LOG[("AppLog<br/>環狀 1000 行 + mutex")]
    PUSH --> LOG
    LOG -->|每次 append 寫 1 byte| WAKE["wake pipe"]
    WAKE --> POLL["UI: poll(stdin, wake_fd) → 重畫"]
```

**`AppLog` 是兩條執行緒之間唯一的交會點**：

- 兩邊都只「寫入文字行」，UI 再從 `AppLog` 讀出來畫。收訊執行緒**從不呼叫 ncurses**（ncurses 不是 thread-safe）。
- 每次 append 寫 1 byte 到**非阻塞** pipe 喚醒 UI；pipe 滿了就略過（代表 UI 已經會被喚醒）。這是經典的 self-pipe trick，讓 UI 能用一個 `poll` 同時等鍵盤與網路事件。
- `vsnprintf` 在鎖外做，持鎖時只做拆行與指標操作，縮短臨界區。

**指令行為中值得講的取捨**：

- **`/join` 先加入、後離開**：成功加入新房間後才 `OP_ROOM_LEAVE` 舊房間；加入失敗時仍留在原房間，不會落到「沒有房間」的狀態。房間切換以 `atomic_exchange` 一步換上新值並取得舊值。
- **自己的發言由 ACK 寫入**：用 `OP_MSG_ACK` 帶回的 `server_ts_ms` 當時間，假設 server 不會把訊息推回給發言者本人（已在文件標註需與 server 確認）。
- **跨執行緒狀態用 C11 atomic**：`room_id`、`quit`、`disconnected`。推播判斷「是否為目前房間」直接讀 atomic，不用加鎖。
- **大物件不放 stack**：歷史 200 則約 840 KiB 放 heap；`Command` 用 `static`（只有 UI 執行緒呼叫 `app_submit`）。

### 4.8 `tui` / `tui_text`：ncurses 畫面

```text
┌──────────────────────────────────────────────┐
│ chat-room │ Alice │ #7                        │  ← 狀態列（反白）
│ 已加入 #7（2 人）                              │
│ [00:01] Bob: early                            │  ← 訊息紀錄（自動換行）
│ [00:02] Alice: hi all                         │
│ > 輸入中的文字_                                │  ← 輸入列
└──────────────────────────────────────────────┘
```

**事件迴圈**：

```text
initscr、raw、noecho、nonl、keypad、nodelay
loop:
  重畫 → poll({stdin, wake_fd}, ∞)
    wake 可讀  → drain，下一輪重畫
    stdin 可讀 → 反覆 get_wch 直到 ERR
    stdin HUP  → 視同 /quit
  should_quit → 結束；disconnected → 提示、等任一鍵
endwin
```

**設計點**：

- **`raw()` 模式**：Ctrl-C 以字元 3 送進來而不是訊號，所以不會留下壞掉的終端機；Ctrl-C / Ctrl-D（輸入列為空）等同 `/quit`。
- **`nodelay()` + `poll`**：`get_wch` 不阻塞，等待統一交給 `poll`，才能同時等鍵盤與 wake pipe。
- **視窗縮放**：`SIGWINCH` 讓 `poll` 以 `EINTR` 返回，接著 `get_wch` 取得 `KEY_RESIZE` 重畫。
- **中文處理拆到 `tui_text`**（不依賴 ncurses，可單元測試）：
  - `tui_text_width` 用 `wcwidth` 算顯示寬度（中文佔 2 格）。
  - `tui_wrap` 依寬度換行，**不會把 UTF-8 字元切半**。
  - `tui_input_backspace` 刪除整個 UTF-8 字元而非一個 byte。
  - 無效 UTF-8 當寬度 1、控制字元當寬度 0，不會卡住。

---

## 5. 完整流程走一次：登入 → 加入房間 → 發言 → 離開

```mermaid
sequenceDiagram
    actor U as 使用者
    participant M as main / prompt
    participant T as tui（UI 執行緒）
    participant A as app
    participant L as link（收訊執行緒）
    participant S as Server

    U->>M: chat-room -l，輸入帳密
    M->>S: OP_LOGIN_REQ（cli_request，同步）
    S-->>M: OP_LOGIN_RESP（status 0, user_id, 名稱）
    M->>L: app_init + cli_link_start（啟動收訊執行緒）
    M->>T: tui_run(app)
    U->>T: /join 7 ⏎
    T->>A: app_submit("/join 7")
    A->>S: OP_ROOM_JOIN_REQ（經 link）
    S-->>L: OP_ROOM_JOIN_RESP → 喚醒 UI
    A->>S: OP_HISTORY_REQ（limit 50）
    S-->>L: OP_HISTORY_RESP
    A->>A: 寫入「已加入 #7」與歷史 → wake pipe
    U->>T: hello ⏎
    A->>S: OP_MSG_SEND
    S-->>L: OP_MSG_ACK（server_ts）
    A->>A: 寫入「[HH:MM] 自己: hello」
    S-->>L: OP_MSG_PUSH（Bob 的訊息）
    L->>A: on_push → AppLog → wake → 重畫
    U->>T: /quit ⏎
    T-->>M: tui_run 回 0（已 endwin）
    M->>S: OP_LOGOUT（cli_link_send）
    M->>L: cli_link_stop（shutdown + join）
    M->>M: app_destroy → cli_close → exit 0
```

**離開順序很重要**：必須先 `cli_link_stop`（保證之後不會再有回呼）才能 `app_destroy`，否則收訊執行緒可能寫入已釋放的 `AppLog`。

---

## 6. 錯誤處理一覽

| 層級 | 錯誤 | 使用者看到 | exit code |
|---|---|---|---|
| 參數 | 未知選項、port 非法、`-r -l` 同時 | usage | 2 |
| 本地檢查 | 空欄位、過長、兩次密碼不一致、EOF | `帳號不能為空` 等 | 1 |
| 業務失敗 | server 回 `status != 0` | `帳號或密碼錯誤` 等（`cli_status_text`） | 1 |
| 連線 / 協定 | 連不上、逾時、server 關線、CRC 錯 | `無法連線到 host:port` 等（`cli_error_text`） | 3 |
| server 錯誤 | `OP_ERROR_RESP` | `伺服器錯誤 5：not implemented` | 3 |
| 聊天中斷線 | 收訊執行緒偵測到 EOF / 逾時 | 狀態列「連線中斷，按任意鍵離開」 | 3 |
| 密碼輸入時 Ctrl-C | — | 終端機回顯已還原 | 130 |

`cli_status_text` / `cli_error_text` 由 CLI 與聊天畫面共用，同一個錯誤在兩處的文字一致。

---

## 7. 測試策略

開發遵循 AGENTS.md 的六步驟流程（文檔 → 紅燈 → 實做 → 綠燈 → 文檔 → commit），每個模組都先有測試再有實作，從 git log 可看到 `feat` / `test` / `docs` 三個 commit 一組的節奏。

| 測試檔 | 類型 | 假扮 server 的方式 | 重點 |
|---|---|---|---|
| `test_conn` | 單元 | `socketpair` | seq 配對、夾 PING、逾時、payload 位元組與協定文件一致 |
| `test_prompt` | 單元 | `fmemopen` | CRLF、超長行、空行、EOF |
| `test_link` | 單元（多執行緒） | `socketpair` + 輔助執行緒 | 回應配對、逾時後遲到回應被丟、斷線回呼恰好一次、兩執行緒同時請求 |
| `test_chat` | 單元 | `socketpair` + 腳本 server | 各請求的位元組、截斷回應、`cap` 截斷 |
| `test_command` | 單元（純函式） | — | 每個指令的正常/錯誤形式、邊界長度 4096/4097 |
| `test_app` | 單元 | `socketpair` + 腳本 server | `/join` 切房的封包順序、失敗時留在原房、推播格式 |
| `test_tui_text` | 單元 | — | 中英混合 backspace、寬字元換行切點 |
| `test_client_main` | 黑箱 | fork 的假 server 與**真的 `chat-server`** | 參數、exit code、註冊/登入全流程 |
| `test_client_tui` | 黑箱 | `forkpty` 80×24 虛擬終端機 + 假 server | 完整登入 → join → 發言 → 收推播 → quit；Ctrl-C；server 斷線 |

**幾個測試技巧值得一提**：

- **`socketpair` 假扮 server**：不需要網路、不需要真 server，測試快且穩定。
- **`test_link` 的時序問題**：回應不能預先塞進 socket，否則收訊執行緒會在請求登記前讀走它、當成過期封包丟棄。所以請求在輔助執行緒發出，主執行緒讀到請求後才回應。
- **`forkpty` 黑箱測試 TUI**：讓 ncurses 以為自己在真終端機上，從外部輸入按鍵、讀取畫面。
- **假 server 用 `shutdown(SHUT_WR)` 關線**：直接 `close()` 而 client 的 PONG 還沒被讀走時會送出 RST，client 會回報「網路錯誤」而非「伺服器關閉了連線」——這個細節是測試中發現並記錄下來的。
- **穩定性驗證**：`test_link` 連跑 30 次、`test_app` 20 次、`test_client_tui` 10 次皆通過；`link` 與 `app` 以 `-fsanitize=thread` 執行無警告。

---

## 8. 設計取捨與已知限制

| 取捨 | 選擇 | 代價 |
|---|---|---|
| 同時進行的請求數 | 一次一個（`req_mu` 排隊） | 無法並行請求；但 TUI 只有一個輸入來源，足夠且省去 pending 表 |
| `app_submit` 同步執行 | 等回應期間畫面不更新 | 最多卡 `timeout_ms`（5 秒）；按鍵留在終端機緩衝區，回應後繼續處理 |
| 同時所在房間 | 一個 | 切換房間會離開原房間；其他房間的推播仍會以 `#id` 前綴顯示 |
| 自己的發言 | 由 ACK 寫入 | 若 server 也推給本人，畫面會重複一次（待與 server 確認） |
| 斷線 | 只回報、不重連 | 使用者需重新執行並登入（server 端 session 不保留） |
| 參數分隔 | 以空白切 token | 房名、密碼、關鍵字不能含空白 |

**與真實 server 整合狀態**：`OP_SERVER_INFO_REQ`、房間管理、即時推播與歷史紀錄等所有 opcode 的 server 端實作均已完成，client 可直接與 `build/chat-server` 完整互動並通過黑箱測試與 100 併發壓測。

---

## 9. 延伸閱讀

| 主題 | 文件 |
|---|---|
| 封包格式、opcode、payload 欄位 | [packet.md](packet.md)、[payload.md](payload.md) |
| 連線與同步請求 | [client_conn.md](client_conn.md) |
| 收訊執行緒與鎖 | [client_link.md](client_link.md) |
| 聊天請求函式 | [client_chat.md](client_chat.md) |
| 指令語法 | [client_command.md](client_command.md) |
| 應用層 | [client_app.md](client_app.md) |
| 聊天畫面 | [client_tui.md](client_tui.md) |
| 欄位輸入 | [prompt.md](prompt.md) |
| CLI 入口與 exit code | [client_main.md](client_main.md) |
| 心跳機制 | [heartbeat.md](heartbeat.md) |
