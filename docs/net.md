# TCP Socket 封裝與封包收發（`net` 模組）

對應標頭檔與實做：[common/include/net.h](../common/include/net.h)、[common/src/net.c](../common/src/net.c)。

本模組封裝原生 TCP / Unix Domain Socket 的完整讀寫、逾時設定與自訂協定封包收發，解決串流 Socket 的部分寫入（partial write）、TCP 黏包與拆包問題。

---

## 1. 回傳值與錯誤碼設計

所有函式皆遵循統一的回傳值約定：

- **`>= 0`**：成功（`net_recv_packet` 回傳實際 payload 位元組長度 `0..65536`；其餘函式回傳 `NET_OK = 0`）。
- **`< 0`**：失敗或連線關閉，依來源分為兩段不重疊的負數區間：
  - `ProtoError`（`-1..-6`，定義於 [protocol.h](../common/include/protocol.h)）：封包格式、長度或 CRC32 錯誤。
  - `NetError`（`-100..-102`，定義於 [net.h](../common/include/net.h)）：底層 Socket I/O 狀態。

| 常數 | 值 | 說明 |
|---|---|---|
| `NET_OK` | `0` | 操作成功 |
| `NET_ERR_IO` | `-100` | 無效參數（如 `fd < 0`、`NULL` 指標）或系統呼叫錯誤 |
| `NET_ERR_EOF` | `-101` | `recv()` 回傳 `0`，表示對端已正常關閉連線 |
| `NET_ERR_TIMEOUT` | `-102` | 觸發 `EAGAIN` 或 `EWOULDBLOCK`（收發逾時） |

---

## 2. 封包收發流程

### 傳送：`net_send_packet`

1. 呼叫 `proto_encode()` 將 `opcode`、`seq` 與 `payload` 編碼為 Big-Endian 14-byte Header + Payload（含 IEEE 802.3 CRC32）。
2. 呼叫 `net_send_all()` 以迴圈方式寫滿所有位元組，確保不因部分寫入而送出殘缺封包。

### 接收：`net_recv_packet`

```text
net_recv_exact(14B Header)
        │
        ├─▶ 預檢 Magic == 0x4352？ ──(否)──▶ PROTO_ERR_BAD_MAGIC
        ├─▶ 預檢 Length <= 65536？ ─(否)──▶ PROTO_ERR_TOO_LARGE
        ├─▶ 預檢 out_cap >= Length？(否)──▶ PROTO_ERR_BUF_TOO_SMALL
        ▼
net_recv_exact(Length B Payload)
        │
        ▼
proto_decode() 驗證 CRC32 並寫入 out_hdr / out_payload
```

先預檢 Header 再接收 Payload，可避免在收到惡意或損毀的巨大 `length` 時浪費時間等待不存在的資料，或發生緩衝區溢位。

---

## 3. API 規格

### `net_set_timeout`
```c
int net_set_timeout(int fd, int rcv_ms, int snd_ms);
```
- **輸入**：`fd`、接收逾時毫秒 `rcv_ms`、傳送逾時毫秒 `snd_ms`（任一參數 `<= 0` 則跳過該方向設定）。
- **行為**：透過 `setsockopt()` 設定 `SO_RCVTIMEO` 與 `SO_SNDTIMEO`。
- **輸出**：成功回傳 `NET_OK`（`0`），參數無效或設定失敗回傳 `NET_ERR_IO`。

### `net_send_all`
```c
int net_send_all(int fd, const void *buf, size_t len);
```
- **輸入**：`fd`、資料緩衝區 `buf`、總長度 `len`。
- **行為**：迴圈呼叫 `send(fd, ..., MSG_NOSIGNAL)` 直到寫滿 `len` bytes；遇 `EINTR` 自動重試（使用 `MSG_NOSIGNAL` 避免對端關閉時觸發 `SIGPIPE` 中止行程）。
- **輸出**：成功 `NET_OK`；逾時 `NET_ERR_TIMEOUT`；其餘錯誤 `NET_ERR_IO`。

### `net_recv_exact`
```c
int net_recv_exact(int fd, void *buf, size_t len);
```
- **輸入**：`fd`、輸出緩衝區 `buf`、預期長度 `len`。
- **行為**：迴圈呼叫 `recv(fd, ..., 0)` 直到讀滿 `len` bytes；遇 `EINTR` 自動重試。
- **輸出**：成功 `NET_OK`；對端關閉回傳 `NET_ERR_EOF`；逾時 `NET_ERR_TIMEOUT`；其餘錯誤 `NET_ERR_IO`。

### `net_send_packet`
```c
int net_send_packet(int fd, uint16_t opcode, uint16_t seq,
                    const void *payload, uint32_t payload_len);
```
- **輸入**：`fd`、指令代碼 `opcode`、序號 `seq`、`payload` 指標與長度 `payload_len`。
- **輸出**：成功 `NET_OK`；編碼錯誤回傳 `ProtoError`；傳送失敗回傳 `NET_ERR_*`。

### `net_recv_packet`
```c
int net_recv_packet(int fd, PacketHeader *out_hdr,
                    uint8_t *out_payload, size_t out_cap);
```
- **輸入**：`fd`、`out_hdr`、payload 緩衝區 `out_payload` 與容量 `out_cap`（若已知預期為空 payload，可傳入 `NULL, 0`）。
- **輸出**：成功回傳實際 `payload_len`（`>= 0`）；失敗回傳對應的 `ProtoError` 或 `NetError`。
