# Payload 欄位編解碼（`payload` 模組）

對應標頭檔與實做：[common/include/payload.h](../common/include/payload.h)、[common/src/payload.c](../common/src/payload.c)。

`protocol` 模組只負責 14-byte Header 與 CRC32；Payload 內部的欄位（整數、字串、重複結構）
依 [packet.md](packet.md) §4.1 規則序列化。本模組把這些規則封裝成「游標式」讀寫函式，
供 client、bench 與 server 共用，避免各處手寫位移運算。

---

## 1. 設計

- **游標式**：寫入端 `PlWriter`、讀取端 `PlReader` 各自記錄目前位置，連續呼叫即依序
  排列欄位，呼叫端不用自己算 offset。
- **Big-Endian**：所有整數一律以網路位元組序寫入／讀出（packet.md §4.1）。
- **字串**：`len（uint16 BE）+ 內容`，不含結尾 NUL。
- **失敗不前進**：任何函式失敗時游標維持原位、輸出參數不被修改，呼叫端可直接回報錯誤。
- **零配置**：不呼叫 `malloc`；buffer 由呼叫端提供。
- **先檢查、後寫入**：寫入端先確認剩餘空間足夠才落筆；讀取端以 peek 確認欄位完整
  （字串含長度與內容）且通過長度上限／NUL 檢查後，才移動 `pos` 與寫入輸出參數。
  這就是「失敗不前進」的實做方式。

---

## 2. 介面

```c
typedef struct { uint8_t *buf; size_t cap; size_t len; } PlWriter;
typedef struct { const uint8_t *buf; size_t len; size_t pos; } PlReader;

void pl_writer_init(PlWriter *w, uint8_t *buf, size_t cap);
int  pl_put_u8 (PlWriter *w, uint8_t  v);
int  pl_put_u16(PlWriter *w, uint16_t v);
int  pl_put_u32(PlWriter *w, uint32_t v);
int  pl_put_u64(PlWriter *w, uint64_t v);
int  pl_put_str(PlWriter *w, const char *s, size_t len);

void pl_reader_init(PlReader *r, const uint8_t *buf, size_t len);
int  pl_get_u8 (PlReader *r, uint8_t  *out);
int  pl_get_u16(PlReader *r, uint16_t *out);
int  pl_get_u32(PlReader *r, uint32_t *out);
int  pl_get_u64(PlReader *r, uint64_t *out);
int  pl_get_str(PlReader *r, size_t max_len, const uint8_t **out, uint16_t *out_len);
int  pl_get_str_copy(PlReader *r, char *dst, size_t dst_cap);
```

| 函式 | 行為 |
|---|---|
| `pl_writer_init` | 設定 buffer，`len = 0`；`buf == NULL` 時 `cap` 視為 0（之後任何寫入皆回 `PL_ERR_NO_SPACE`） |
| `pl_put_*` | 於 `buf[len]` 寫入欄位並推進 `len`；寫完後 `w->len` 即 payload 長度 |
| `pl_put_str` | 寫入 `len（uint16）+ s[0..len)`；`len > 65535` 回 `PL_ERR_TOO_LONG`；`s` 可為 `NULL` 僅當 `len == 0` |
| `pl_reader_init` | 設定待解 payload，`pos = 0`；`buf == NULL` 時 `len` 視為 0 |
| `pl_get_*` | 從 `buf[pos]` 讀出欄位並推進 `pos` |
| `pl_get_str` | 零複製：`*out` 指向 `buf` 內的字串內容（**非** NUL 結尾）；`len > max_len` 回 `PL_ERR_TOO_LONG` |
| `pl_get_str_copy` | 複製到 `dst` 並補 NUL；`len >= dst_cap` 回 `PL_ERR_TOO_LONG`，內容含 NUL 回 `PL_ERR_INVALID`（packet.md §4.1「內文不得含 NUL」） |

---

## 3. 回傳值

| 常數 | 值 | 說明 |
|---|---|---|
| `PL_OK` | `0` | 成功 |
| `PL_ERR_INVALID_ARG` | `-200` | `NULL` 指標等無效參數 |
| `PL_ERR_NO_SPACE` | `-201` | 寫入：buffer 剩餘空間不足 |
| `PL_ERR_TRUNCATED` | `-202` | 讀取：剩餘位元組不足以構成該欄位 |
| `PL_ERR_TOO_LONG` | `-203` | 字串長度超過上限（寫入 65535、讀取 `max_len` / `dst_cap - 1`） |
| `PL_ERR_INVALID` | `-204` | 字串內容含 NUL |

錯誤碼取 `-200` 起，與 `ProtoError`（`-1..-6`）、`NetError`（`-100..-102`）區間不重疊，
可沿同一條回傳路徑往上傳而不混淆。

---

## 4. 使用範例（編出 packet.md §4.9 的註冊 payload）

```c
uint8_t buf[256];
PlWriter w;
pl_writer_init(&w, buf, sizeof buf);
pl_put_str(&w, "alice", 5);
pl_put_str(&w, "secret", 6);
pl_put_str(&w, "Alice", 5);
net_send_packet(fd, OP_REGISTER_REQ, seq, buf, (uint32_t)w.len);  /* w.len == 22 */
```

---

## 5. 測試

[tests/test_payload.c](../tests/test_payload.c)，只透過公開的 `pl_*` 介面驗證：

- 整數 Big-Endian 寫入／讀出，對照手寫的位元組
- 以 packet.md §4.9 的註冊 payload 位元組作為編碼與解碼的標準答案
- 空間不足（`PL_ERR_NO_SPACE`）、資料截斷（`PL_ERR_TRUNCATED`）時游標不前進、輸出不變
- 字串長度邊界：寫入 65535 / 65536、讀取 `max_len` 與 `dst_cap` 的剛好容納與超出一位元組
- `pl_get_str_copy` 拒絕內含 NUL；`pl_get_str` 不解讀內容
- `NULL` 參數回 `PL_ERR_INVALID_ARG`
