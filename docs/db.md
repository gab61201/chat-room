# DB 模組設計（server/include/db.h）

對應設計：[server.md](server.md) §5.5（讀路徑：Worker 各自持有 SQLite connection
直讀）、§1（Writer 獨佔寫入連線）。

## 1. 定位與範圍

封裝 SQLite 存取，本單位只做 **accounts 表**（註冊與帳密驗證），供後續
register/login 業務單位使用。聊天室、歷史訊息、User→Room 關係表是後續
單位，不在本單位範圍。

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

- rooms / messages / room_members 表與歷史查詢（後續 Writer、業務單位）。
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