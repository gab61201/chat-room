# DB 模組設計（server/include/db.h）

對應設計：[server.md](server.md) §5.5（讀路徑：Worker 各自持有 SQLite connection
直讀）、§1（Writer 獨佔寫入連線）。

## 1. 定位與範圍

封裝 SQLite 存取。最初單位做 **accounts 表**（註冊與帳密驗證）；
feat/server 的單位 3 追加 **rooms 表**（建房、列房、查房、驗房間密碼，見 §8）。
歷史訊息、messages 表是後續單位（Writer）。

職責界線（server.md §1）：

- **Worker**：開唯讀用途的 connection，只做 `db_register_user`（低频）與
  `db_verify_user` / `db_get_username`（登入時）；歷史查詢同connection。
- **Writer**：唯一的寫入者（訊息落盤），但 accounts 表的 INSERT 由 Worker
  執行（註冊是低频操作，WAL 模式下與 Writer 的寫入不互相阻塞）。
- **Master**：永不碰 DB。

## 2. 決策點

### 2.1 SQLite 相依方式（待使用者定案）

| 方案 | 做法 | 優 | 劣 |
|---|---|---|---|
| A | `sudo dnf install sqlite-devel`，連結系統 `libsqlite3` | repo 輕 | 依賴系統套件、需 sudo |
| B | vendor [SQLite amalgamation](https://sqlite.org/download.html)（`sqlite3.c` 單檔）進 `third_party/`，編進測試/程式 | 零系統依賴、可重現建置 | repo 多 ~9 MB 原始碼 |

**已定案：採 B**。`third_party/sqlite/` 內為 sqlite 3.50.4 amalgamation。
Makefile 以獨立 `TP_CFLAGS`（無 `-Wall -Wextra -Werror`）編譯 vendored 原始碼；
測試與程式連結 `build/third_party_sqlite.o` 並額外加 `-lcrypt -lm -ldl`。

### 2.2 密碼雜湊（已定案：libc crypt `$6$` SHA-512）

- 不使用明文入庫。註冊時以 `/dev/urandom` 產生 16 字元 salt（`$6$` 標準
  Base64 字表），呼叫 `crypt_r(password, "$6$<salt>")`，產出整串雜湆
  `$6$<salt>$<hash>` 存入 `password_hash` 欄位；salt 內嵌，不需另欄。
- 注意：glibc 的 `crypt_r(key, NULL, ...)` **不會**自動產生 salt（回 NULL），
  故 salt 由本模組自行產生。
- 驗證時 `crypt_r(password, StoredHash)` 後採定時長逐位元比對（不提前
  退出）。
- 取捨：sha512-crypt 非 memory-hard（對比 bcrypt/argon2），對課程壓測情境
  足夠；防暴力破解主要靠 shm 封鎖表（5 次失敗鎖 60 s），非雜湊延遲。

## 3. Schema（本單位建立）

```sql
CREATE TABLE IF NOT EXISTS accounts (
    id            INTEGER PRIMARY KEY AUTOINCREMENT, -- 即 user_id
    account       TEXT    NOT NULL UNIQUE,           -- 登入帳號 ≤ 64 B
    password_hash TEXT    NOT NULL,                  -- crypt $6$ 整串
    username      TEXT    NOT NULL,                  -- 顯示名稱 ≤ 64 B
    created_ms    INTEGER NOT NULL                   -- Unix epoch ms
);
```

- DB 檔路徑由呼叫端傳入（如 `build/chat.db`），程式不假設固定位置。
- 連線參數（open 時設定）：`PRAGMA busy_timeout=5000`、
  `PRAGMA journal_mode=WAL`、`PRAGMA synchronous=NORMAL`
  （server.md §5.4 待決事項 #8 的預設，bench 後可調）。
  **順序不可顛倒**：`busy_timeout` 必須在 `journal_mode=WAL` 之前——
  WAL 切換需獨佔鎖，未設 timeout 時多 Worker 併發 open 同一檔，
  落敗者會直接 SQLITE_BUSY 失敗（實做時實測教訓，見
  docs/worker_integration.md §6）。

## 4. 介面規格

```c
typedef enum {
    DB_OK            = 0,
    DB_ERR_ARG       = -400, /* NULL 指標、空字串、超過上限長度、
                              * id 不存在（get_username） */
    DB_ERR_IO        = -401, /* open/schema/sqlite 操作失敗 */
    DB_ERR_EXISTS    = -402, /* 註冊：帳號已被使用 */
    DB_ERR_NOT_FOUND = -403  /* 驗證：帳號不存在（與密碼錯誤不可區分） */
} DbError;

typedef struct Db Db; /* opaque：sqlite3* 包在裡面 */

/* 開啟（或建立）DB 檔並套用 §3 pragma。成功回 DB_OK 並經 *out 交出；
 * 失敗回 DB_ERR_IO / DB_ERR_ARG，*out 不寫入。 */
int db_open(const char *path, Db **out);

/* 關閉並釋放。NULL 安全。 */
void db_close(Db *db);

/* 建立 §3 schema（IF NOT EXISTS，冪等）。 */
int db_init_schema(Db *db);

/* 註冊新用户。account/password/username 上限分別 64/128/64 B（packet.md
 * §4.3），且不可為空、不可含 NUL 前綴以外字節。成功回 DB_OK，*out_id
 * 帶回 AUTOINCREMENT id（即 user_id）。帳號重複回 DB_ERR_EXISTS；
 * 參數不合回 DB_ERR_ARG；sqlite 錯誤回 DB_ERR_IO。 */
int db_register_user(Db *db, const char *account, const char *password,
                     const char *username, uint32_t *out_id);

/* 帳密驗證。帳密欄位無效（NULL / 空 / 超長）回 DB_ERR_ARG。帳號不存在
 * 回 DB_ERR_NOT_FOUND；密碼錯誤也回 DB_ERR_NOT_FOUND（呼叫端一律
 * 映射為 INVALID_CREDENTIALS，不對外區分「帳號存在但密碼錯」，避免
 * 帳號列舉）。成功回 DB_OK，*out_user_id 帶回 id。 */
int db_verify_user(Db *db, const char *account, const char *password,
                   uint32_t *out_user_id);

/* 取顯示名稱。成功回 DB_OK，結果寫入 out（NUL 結尾，容量 out_cap）；
 * out_cap 不足回 DB_ERR_ARG。user_id 不存在回 DB_ERR_NOT_FOUND。
 * 供 OP_LOGIN_RESP 帶 username（packet.md §4.3）。 */
int db_get_username(Db *db, uint32_t user_id, char *out, size_t out_cap);

/* 以 account 查 user_id，不碰密碼（docs/dispatch.md §3.4 方案 A）。
 * 登入路徑需要它：shm 封鎖表以 user_id 為 key，但登入當下只有 account，
 * 且失敗計數只能記在「存在」的帳號上。成功回 DB_OK + id；無此人回
 * DB_ERR_NOT_FOUND；參數錯回 DB_ERR_ARG。 */
int db_lookup_user_id(Db *db, const char *account, uint32_t *out_user_id);
```

## 5. 不在本單位的範圍（明確排除）

- messages 表與歷史查詢（後續 Writer、業務單位）。房間成員（room_members）
  不入 DB：成員是連線期的暫態，存在 Worker session 與（之後）Master 的路由表。
- Writer 的批次落盤（write-behind，server.md §5）。
- 連線池、交易包裝：一個 Db = 一個 sqlite3 connection，呼叫端自行
  序向使用，模組內部不開執行緒。
- 加密／金鑰管理（REQUIREMENTS 安全性選項，之後單位）。

## 6. 測試大綱（tests/test_db.c，用暫時 DB 檔，每個測試前刪除重建）

1. db_open 建立檔案、schema 冪等（呼叫兩次不報錯）。
2. 註冊成功：帶回遞增 id；同帳號再註冊回 DB_ERR_EXISTS。
3. 參數檢查：NULL / 空字串 / 超長（account 65 B、password 129 B、
   username 65 B）回 DB_ERR_ARG。
4. 驗證成功：帳密正確回 DB_OK + 正確 id。
5. 驗證失敗：帳號不存在、密碼錯誤，都回 DB_ERR_NOT_FOUND（不可區分）。
6. 密碼不明文入庫：直接讀 DB 檔，password_hash 欄位不含原文。
7. db_get_username：正確名稱；id 不存在回 DB_ERR_NOT_FOUND；
   out_cap 不足回 DB_ERR_ARG。
8. db_close(NULL) 與未 open 的指標安全。

測試環境注意：WAL 模式下剛 commit 的內容可能只在 `-wal` 檔，明文外洩
檢查需同時掃描主檔與 `-wal`，且需串流讀整檔（目標頁面可能在 8 KB 之後）。

## 7. 實做狀態

`server/src/db.c` 已落地，`tests/test_db.c` 5 組測試全部通過（覆蓋 §6 大綱）。
與原設計落差：

1. §2.1 定案採方案 B，vendored sqlite 3.50.4 於 `third_party/sqlite/`。
2. salt 由本模組經 `/dev/urandom` 產生（glibc `crypt_r(key, NULL)` 不可用）。
3. 驗證比對採定時長逐位元 OR 比較，不依賴 `strcmp` 提前退出行為。
4. 錯誤碼編號 -400 系列（DB_ERR_ARG / IO / EXISTS / NOT_FOUND），與
   shm（-200）、session（-300）不重疊。
5. 後補 `db_lookup_user_id()`（dispatch 單位連動，見 §4 註解與
   docs/dispatch.md §3.4）。
## 8. rooms 表與房間 API（feat/server 單位 3）

### 8.1 Schema

```sql
CREATE TABLE IF NOT EXISTS rooms (
    id            INTEGER PRIMARY KEY AUTOINCREMENT, -- 即 room_id
    name          TEXT    NOT NULL UNIQUE,           -- 房名 ≤ 64 B，全伺服器唯一
    is_private    INTEGER NOT NULL,                  -- 0 公開 / 1 私人（需密碼）
    password_hash TEXT,                              -- 私人：crypt $6$；公開：NULL
    created_ms    INTEGER NOT NULL                   -- Unix epoch ms
);
```

由 `db_init_schema()` 一併建立（`IF NOT EXISTS`，冪等）。`member_count`
**不存 DB**：它是連線期暫態，由後續房間成員單位補上。

### 8.2 介面

```c
#define DB_ROOM_NAME_MAX      64U
#define DB_ROOM_PASSWORD_MAX  128U

DB_ERR_BAD_PASSWORD = -404  /* 房間密碼不符（私人房間） */

typedef struct {
    uint32_t id;
    char     name[DB_ROOM_NAME_MAX + 1]; /* NUL 結尾 */
    uint8_t  is_private;
} DbRoom;

/* 建房。name 非空且 ≤ 64 B。is_private = 1 時 password 必須非空且 ≤ 128 B，
 * 以 §2.2 同一套 crypt $6$ 雜湊入庫；is_private = 0 時 password 被忽略
 * （可為 NULL 或 ""），password_hash 存 NULL。成功回 DB_OK，*out_id 帶回
 * room_id。房名重複回 DB_ERR_EXISTS；參數不合回 DB_ERR_ARG；sqlite 錯誤回
 * DB_ERR_IO。 */
int db_create_room(Db *db, const char *name, int is_private,
                   const char *password, uint32_t *out_id);

/* 以 id 取房間。不存在回 DB_ERR_NOT_FOUND。 */
int db_get_room(Db *db, uint32_t room_id, DbRoom *out);

/* 列房間，依 id 遞增。keyword 為子字串比對房名（區分大小寫、不解釋萬用字元；
 * NULL 或 "" = 全部；> 64 B 回 DB_ERR_ARG）。結果最多 cap 筆寫入 out，
 * 實際筆數經 *out_count 帶回。**含私人房間**（以 is_private 標示，client 顯示
 * 「[私人]」）。回應封包大小上限（packet.md §4.1）由呼叫端控制 cap。 */
int db_list_rooms(Db *db, const char *keyword, DbRoom *out, size_t cap,
                  size_t *out_count);

/* 房間總數（供啟動時播種 shm total_rooms，docs/server.md §2.1）。成功回
 * DB_OK，*out_count 帶回筆數；NULL 參數回 DB_ERR_ARG；sqlite 錯誤回 DB_ERR_IO。 */
int db_count_rooms(Db *db, uint32_t *out_count);

/* 驗證加入密碼。公開房間一律回 DB_OK（忽略 password）。私人房間：password
 * 為 NULL / "" 或不符回 DB_ERR_BAD_PASSWORD；符合回 DB_OK。房間不存在回
 * DB_ERR_NOT_FOUND；password > 128 B 回 DB_ERR_ARG。「未提供密碼」與「密碼錯」
 * 的區分（ROOM_PASSWORD_REQUIRED vs WRONG）由呼叫端以 db_get_room 的
 * is_private + 是否為空字串決定。 */
int db_verify_room_password(Db *db, uint32_t room_id, const char *password);
```

### 8.3 取捨

- **列表含私人房間**：與 `feat/client` 已實做的「[私人]」顯示一致；packet.md
  §4.4「列出全部公開聊天室」的「公開」解讀為「可被搜尋到」。加入仍需密碼。
- **`instr()` 而非 `LIKE`**：避免使用者關鍵字中的 `%` / `_` 被當萬用字元。
- **雜湊重用**：抽出 `hash_new_password()` 供註冊與建房共用，行為不變。
- **不在本單位**：`total_rooms` 的 shm 同步與 dispatch handler（單位 4）。

### 8.4 測試大綱（tests/test_db.c）

1. 建公開房：id 遞增；同名再建回 DB_ERR_EXISTS。
2. 建私人房：密碼不明文入庫（掃主檔與 `-wal`）；私人房缺密碼 / 空密碼回
   DB_ERR_ARG；公開房帶密碼被忽略。
3. 參數：NULL / 空房名 / 65 B 房名 / 129 B 密碼回 DB_ERR_ARG。
4. `db_get_room`：欄位正確；不存在回 DB_ERR_NOT_FOUND。
5. `db_list_rooms`：空表回 0 筆；全部依 id 排序；keyword 子字串比對；
   `%` 不當萬用字元；cap 截斷；私人房間在列。
6. `db_verify_room_password`：公開房任何密碼 OK；私人房正確 OK、錯誤 /
   空 / NULL 回 BAD_PASSWORD；不存在回 NOT_FOUND。
7. `db_count_rooms`：空表 0；建房後遞增（重名失敗不增）；NULL 參數回 DB_ERR_ARG。

### 8.5 實做狀態

`server/src/db.c` 已落地，`tests/test_db.c` 新增 `test_rooms`（5 組，覆蓋 §8.4
大綱）全部通過；`test_dispatch`、`test_session`、`test_server_main` 無回歸。
與設計落差：

1. `hash_new_password()` 輸出緩衝為 128 B（SHA-512 crypt 整串約 106 字元），
   註冊與建房共用；註冊行為不變。
2. rooms 表與 accounts 表同在 `db_init_schema()` 一次建立。
3. `db_verify_room_password` 對公開房間仍先查房（不存在回 NOT_FOUND），
   不是無條件 OK。
4. 尚未接進 dispatch / 啟動流程（單位 4：`total_rooms` 同步與 `OP_ROOM_*`）。

### 8.6 房間計數與啟動播種（feat/server 4c）

新增 `db_count_rooms()`（`SELECT COUNT(*) FROM rooms`），`tests/test_db.c` 新增
`t_room_count`。`master_start()` 於 fork 前以它播種 shm `total_rooms`（見
server.md §2.1），`tests/test_master.c` 新增 `test_total_rooms_seeded_from_db`
（預建 2 房 → `master_start` 後 Master 與獨立 attach 的映射皆為 2）。

## 9. messages 表與批次寫入／歷史讀取（feat/server 單位 6a）

供 Writer 批次落盤（server.md §5）與歷史查詢（`OP_HISTORY_REQ`，單位 8）使用。
本節只做 DB 層，不含 Writer 行程與 IPC。

### 9.1 Schema

```sql
CREATE TABLE IF NOT EXISTS messages (
    id           INTEGER PRIMARY KEY AUTOINCREMENT,
    room_id      INTEGER NOT NULL,
    sender_id    INTEGER NOT NULL,   -- accounts.id
    server_ts_ms INTEGER NOT NULL,   -- Unix epoch ms（OP_MSG_ACK 回的那個值）
    content      TEXT    NOT NULL    -- UTF-8，1..4096 B
);
CREATE INDEX IF NOT EXISTS idx_messages_room_ts
    ON messages(room_id, server_ts_ms, id);
```

由 `db_init_schema()` 一併建立（冪等）。**不存 `sender_name`**：顯示名稱在讀歷史時
以 `LEFT JOIN accounts` 取得（帳號不可改名也不可刪除，無一致性問題）；索引涵蓋
「某房最新 N 則」的查詢。不設外鍵：Writer 是 write-behind，不應因參照檢查拖慢批次。

### 9.2 介面

```c
#define DB_MSG_CONTENT_MAX  4096U
#define DB_HISTORY_MAX      200U   /* 單次歷史查詢筆數上限（packet.md §4.6） */

typedef struct {
    uint32_t    room_id;       /* 非 0 */
    uint32_t    sender_id;     /* 非 0 */
    uint64_t    server_ts_ms;
    const char *content;       /* 不要求 NUL 結尾；長度由 content_len 決定 */
    uint32_t    content_len;   /* 1..DB_MSG_CONTENT_MAX */
} DbMessage;

typedef struct {
    char     sender_name[DB_USERNAME_MAX + 1];
    uint64_t server_ts_ms;
    uint32_t content_len;
    char     content[DB_MSG_CONTENT_MAX + 1];   /* NUL 結尾（便利用，長度以 content_len 為準） */
} DbHistoryMsg;                                  /* 約 4.2 KB：呼叫端以 static / heap 配置陣列 */

/* 在**單一交易**內寫入 n 則訊息（BEGIN; INSERT × n; COMMIT）。n == 0 為 no-op 回
 * DB_OK。先檢查全部參數：任何一則不合（NULL content、長度 0 或超限、room_id /
 * sender_id 為 0）即回 DB_ERR_ARG 且**一則都不寫**。寫入途中 sqlite 失敗則
 * ROLLBACK 並回 DB_ERR_IO（整批不留痕，呼叫端可整批重試或丟棄）。 */
int db_insert_messages(Db *db, const DbMessage *msgs, size_t n);

/* 取房間最新 limit 則（1..DB_HISTORY_MAX，否則 DB_ERR_ARG），**依時間順序
 * 舊 → 新** 寫入 out（容量 ≥ limit），實際筆數經 *out_count 帶回（房間沒有訊息
 * 為 0）。同時間戳以 id（寫入順序）判先後。不檢查房間是否存在。 */
int db_load_history(Db *db, uint32_t room_id, uint32_t limit,
                    DbHistoryMsg *out, size_t *out_count);
```

### 9.3 取捨

- **整批先驗證再寫**：Writer 湊批後若混入一則壞資料，不會讓同批好訊息一起被
  拖下水；上游（dispatch）本就保證內容合法，這裡是縱深防禦。
- **以 `content_len` 而非 `strlen`**：Writer 的佇列是二進位緩衝，不必先複製成
  C 字串。
- **`DbHistoryMsg` 內嵌 4 KB 內容**：歷史 handler 最多 200 筆約 840 KB，由
  handler 以 static 緩衝承接；整包仍受 64 KB 回應上限截斷（單位 8 處理）。
- **不在本單位**：Writer 行程、UDS 佇列、背壓、`OP_HISTORY_REQ` handler。

### 9.4 測試大綱（tests/test_db.c）

1. 批次寫入 3 則後讀回：欄位與順序正確、sender_name 由 accounts 帶出。
2. `n == 0` 為 no-op；重複 `db_init_schema` 不影響既有訊息。
3. 原子性：批內有一則 `content_len == 0` → `DB_ERR_ARG`，且批內其他訊息未寫入。
4. 參數：NULL db、`msgs == NULL && n > 0`、NULL content、超長（4097 B）、room_id 0、
   sender_id 0 皆回 `DB_ERR_ARG`；恰好 4096 B 可往返。
5. 歷史：寫 5 則取 limit 3 → 最新 3 則且舊→新；不同房間互不干擾；空房 0 筆；
   limit 0 或 201 回 `DB_ERR_ARG`；同時間戳以寫入順序排序。
6. 多位元組 UTF-8（中文）內容往返無損。

### 9.5 實做狀態（6a）

`db_insert_messages()` / `db_load_history()` 已落地，`tests/test_db.c` 新增
`test_messages`（4 組，覆蓋 §9.4 大綱）全部通過；完整 `make test` 無回歸。
與設計落差：

1. 讀歷史以內層 `ORDER BY ... DESC LIMIT` 取最新 N 則、外層反轉為舊→新，
   一次查詢完成，不需要在 C 端翻轉。
2. 批次寫入以單一 prepared statement + `sqlite3_reset` 重複綁值，整批包在
   `BEGIN; ... COMMIT;` 內；任何一步失敗 `ROLLBACK`。
3. 尚未做效能量測（332 → 33,340 msgs/s 的數據出自 server.md §5.4 的先前實測），
   待 Writer 接線後以 `chat-bench` 驗證。
