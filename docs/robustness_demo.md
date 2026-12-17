# 強健性機制與「有 vs 無」對照示範（Robustness Demo）

對應程式：[bench/src/robustness_demo.c](../bench/src/robustness_demo.c)（編譯產物：`build/robustness-demo`）。

本專案設計了多項強健性（Robustness）機制來處理網路傳輸異常、惡意攻擊與行程終止等非預期狀況。透過執行 `./build/robustness-demo`（可指定 `1`、`2`、`3` 或 `all`），可重現以下三個機制的「無保護（WITHOUT）」與「有保護（WITH）」實際執行對照。

---

## 1. 範例一：CRC32 校驗與封包 Framing（防封包毀損與 TCP 黏包/拆包）

- **對應實做**：`common/src/protocol.c`（`proto_encode` / `proto_decode` / IEEE 802.3 CRC32）、`common/src/net.c`（`net_recv_exact` / `net_recv_packet`）。
- **異常情境**：
  1. 網路傳輸發生 1-bit 翻轉導致 Payload 內容損毀（`"hello"` → `"hXllo"`）。
  2. TCP 串流將兩個封包拆成零碎片段（4 bytes + 5 bytes + 剩餘 bytes）分批到達。
- **對照結果**：
  - **WITHOUT（原始 `recv()`、無 Framing/CRC32）**：讀到未完整拆包資料，且將損毀的 `"hXllo"` 直接視為合法訊息寫入／顯示。
  - **WITH（`libchatnet.so` Framing + CRC32）**：拆包由 `net_recv_exact` 完整重組還原兩筆封包；毀損封包立刻被 `proto_decode` 攔截並回傳 `PROTO_ERR_BAD_CRC`（-4），伺服器端直接拒絕並關閉異常連線。

---

## 2. 範例二：跨行程登入防暴力破解鎖定（Shared Memory Brute-Force Lockout）

- **對應實做**：`server/src/shm.c`（POSIX Shared Memory + `PTHREAD_PROCESS_SHARED` mutex）、`server/src/dispatch.c`（登入失敗 5 次鎖定帳號）。
- **異常情境**：攻擊者以多個連線（分散至不同 Worker 子行程）對同一帳號連續嘗試錯誤密碼。
- **對照結果**：
  - **WITHOUT（無跨行程失敗計數與鎖定表）**：第 6 次錯誤密碼仍僅回 `INVALID_CREDENTIALS`，攻擊者可無限次暴力猜測，且猜中後立刻成功登入。
  - **WITH（`chat-server` 啟用 SHM 封鎖表）**：前 5 次失敗回 `STATUS_INVALID_CREDENTIALS (1)`；第 6 次起即使分散到不同 Worker 亦立即回傳 `STATUS_ACCOUNT_BLOCKED (3)`，且鎖定期間內連正確密碼也會被阻擋。

---

## 3. 範例三：優雅關閉與 Writer 寫入佇列排空（Graceful Shutdown & Resource Cleanup）

- **對應實做**：`server/src/master.c`（`signalfd` 捕捉 `SIGINT`/`SIGTERM`、通知所有子行程、`waitpid` 回收、清理 `/chat_shm`）、`server/src/writer.c`（結束前 flush 佇列剩餘訊息並 `COMMIT`）。
- **異常情境**：高頻發送 150 則訊息（超過單批 100 筆，留下 50 筆尾部未滿批佇列）並取得伺服器 `OP_MSG_ACK` 後，伺服器立即收到終止訊號。
- **對照結果**：
  - **WITHOUT（模擬無優雅關閉直接強制終止 `SIGKILL`）**：Writer 來不及 flush 尾部批次導致已 ACK 訊息遺失，且 `/dev/shm/chat_shm` 殘留未清理。
  - **WITH（`SIGTERM` 觸發優雅關閉）**：Writer 將剩餘佇列完整落盤（150/150 筆 100% 留存於 SQLite），所有 Worker/Writer 子行程完整回收無 zombie，且 `/chat_shm` 確實移除。

---

## 4. 執行方式與封包擷取（`tcpdump`）

```bash
# 編譯並執行三個 Robustness 對照範例
make build/robustness-demo
./build/robustness-demo all

# 驗證動態函式庫連結（.so）
ldd ./build/chat-server
ldd ./build/chat-room
ldd ./build/chat-bench

# 使用 tcpdump 擷取 loopback 上的自訂 14-byte 二進位協定封包
sudo tcpdump -i lo -nn -X 'tcp port 8888'
```

在 `tcpdump -X` 的十六進位輸出中，可對應 [docs/packet.md](packet.md) 看到每個封包開頭的 Magic Bytes `43 52`（ASCII `"CR"`）、OpCode（例如 `00 10` = `OP_SERVER_INFO_REQ`、`00 50` = `OP_MSG_SEND`）、Seq、Length 與 CRC32。
