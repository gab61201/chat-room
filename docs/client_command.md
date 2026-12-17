# 聊天輸入列的指令解析（`client/command` 模組）

對應標頭檔與實做：[client/include/command.h](../client/include/command.h)、[client/src/command.c](../client/src/command.c)。

使用者在聊天畫面的輸入列打一行字：一般文字是發言，`/` 開頭是指令。本模組是純函式，
把一行文字轉成結構化的 `Command`，不做任何 I/O，讓指令格式可以獨立測試。

---

## 1. 指令

```text
/list [keyword]             List public rooms
/create <name> [password]   Create a room (providing a password makes it private)
/join <name> [password]     Join and switch to a room
/leave                      Leave the current room
/history [count]            Reload history for the current room (1-200)
/help                       Show command help
/quit                       Log out and exit
<text>                      Send message to the current room
//<text>                    Send text starting with /
```

- 參數以空白（空格、tab）分隔，所以房名、密碼、關鍵字不能含空白。
- 指令名稱區分大小寫。

---

## 2. 介面

```c
typedef enum {
    CMD_EMPTY, CMD_SAY, CMD_LIST, CMD_CREATE, CMD_JOIN,
    CMD_LEAVE, CMD_HISTORY, CMD_HELP, CMD_QUIT, CMD_ERROR
} CmdKind;

typedef struct {
    CmdKind  kind;
    char     text[CLI_CONTENT_MAX + 1];     /* SAY：內容；LIST：關鍵字；CREATE / JOIN：房名 */
    char     password[CLI_ROOM_PASS_MAX + 1]; /* CREATE / JOIN：密碼，沒給為 "" */
    uint32_t number;                        /* HISTORY：筆數（0 = 預設） */
    char     error[160];                    /* CMD_ERROR：給使用者看的說明 */
} Command;

void        cmd_parse(const char *line, Command *out);
const char *cmd_help_text(void);
```

`cmd_parse` 一定會填好 `out`（沒有用到的欄位為空字串或 0）：

| 輸入 | 結果 |
|---|---|
| `NULL`、空字串、只有空白 | `CMD_EMPTY` |
| 行尾的 `\n`、`\r` | 先去掉再解析 |
| 不以 `/` 開頭 | `CMD_SAY`，`text` 為整行原樣內容（不裁切空白） |
| `//...` | `CMD_SAY`，`text` 去掉開頭一個 `/` |
| 發言超過 4096 bytes | `CMD_ERROR`：`Message is too long (max 4096 bytes)` |
| 未知指令 | `CMD_ERROR`：`Unknown command: /xxx (type /help for commands)` |
| 參數個數或格式不對 | `CMD_ERROR`：`Usage: <該指令的用法>` |
| 參數超過長度上限 | `CMD_ERROR`：`<Field> is too long (max N bytes)` |

參數規則：

| 指令 | 規則 |
|---|---|
| `/list` | 0 或 1 個參數；關鍵字 ≤ 64 bytes |
| `/create` | 1 或 2 個參數；房名 ≤ 64、密碼 ≤ 128 bytes |
| `/join` | 1 或 2 個參數；房名 ≤ 64、密碼 ≤ 128 bytes |
| `/history` | 0 或 1 個參數；1–200 的十進位整數 |
| `/leave`、`/help`、`/quit` | 沒有參數 |

發言內容的空白不做裁切：使用者打什麼就送什麼（只去掉行尾換行）。整行只有空白則視為
`CMD_EMPTY`，不送出。

---

## 3. 實做備註

- **指令表**：每個指令一列 `{名稱, kind, 最少參數, 最多參數, 用法}`。參數個數檢查與
  「用法：」錯誤訊息都由這張表產生，新增指令只要加一列再補對應的欄位處理。
- **切 token**：去掉行尾換行後複製到區域 buffer，以 `strtok_r` 依空格與 tab 切開，最多
  取 3 個參數（比任何指令需要的多一個，用來判斷參數過多）。
- **數字**：只接受純十進位數字（不接受正負號、空白或其他字元），長度超過 10 位直接拒絕，
  再檢查範圍，避免 `strtoull` 對 `-1`、`7x` 之類的輸入寬鬆解析。
- **以空白開頭的行**（例如 ` /list`）視為發言，不是指令。
- **單一指令超過 4096 bytes** 回 `CMD_ERROR`：`Command is too long`。

## 4. 測試（`tests/test_command.c`）

純函式單元測試，逐一驗證 §2 的表格：

- 發言、`//` 跳脫、行尾 `\r\n`、只有空白、`NULL`
- 每個指令的正常形式（含可省略參數）與解析出的欄位
- 參數過多 / 過少、非數字或超出範圍的 `room_id` 與筆數、超長參數
- 未知指令、單獨一個 `/`
- 發言長度 4096 通過、4097 被拒
- `cmd_help_text` 列出所有指令
