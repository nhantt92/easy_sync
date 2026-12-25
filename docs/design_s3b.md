# Thiết kế S3b: master cho một node

**Trạng thái: đã duyệt kèm sửa đổi, 26/12/2026.** Bản này đã gộp các sửa đổi đó. Dùng với SPEC v0.4, wire 0x0004.

Phạm vi: logic master cho **một** node, store gateway trong RAM (chỉ để test), mô phỏng nối với `node.c` thật.
Để S3c: lập lịch nhiều node và hai bus, sức khỏe bus, mức ONLINE/DEGRADED, bộ đếm, phát hiện hai địa chỉ trùng `device_id`.
Để S7: SQLite, cổng serial, CLI.

Ký hiệu dùng trong tài liệu:

| Ký hiệu | Nghĩa |
|---|---|
| `cursor` | Mốc liên tục cao nhất đã lưu hoặc đã được duyệt bỏ qua. Chỉ mốc này được ACK |
| `through` | Mốc đã xử lý xong: mọi `seq ≤ through` đều là record đã lưu, khoảng thiếu đang mở, hoặc khoảng đã duyệt |
| `last_record` | `seq` lớn nhất có record trong store |
| `acked`, `newest` | `acked_seq`, `newest_seq` node báo gần nhất |

Luôn có `cursor ≤ through`. Tải tiếp từ `through + 1`; ACK bằng `cursor`. Không có khoảng thiếu đang mở thì hai mốc bằng nhau.

## 1. API

Master không mở cổng, không chờ, không gọi store trong lúc xử lý frame. Mỗi lần gọi `next`, nó trả đúng một bước:

| Bước | Bên gọi làm gì |
|---|---|
| `TRANSACTION` | Gửi một yêu cầu Modbus, rồi gọi `done` |
| `STORE` | Gọi `run_store` ở nơi được phép chờ DB. Cổng serial không bị giữ |
| `WAIT` | Không làm gì tới thời điểm `at_ms`, hoặc tới khi có lệnh của người vận hành |

```c
typedef enum { EASY_SYNC_STEP_WAIT, EASY_SYNC_STEP_TRANSACTION, EASY_SYNC_STEP_STORE } easy_sync_step_kind_t;
typedef enum { EASY_SYNC_TXN_FAST_STATUS, EASY_SYNC_TXN_STATUS, EASY_SYNC_TXN_SYNC } easy_sync_txn_class_t;

typedef struct {
    easy_sync_step_kind_t kind;
    uint32_t at_ms;                 /* WAIT */
    uint32_t ticket;                /* TRANSACTION: đưa lại vào done */
    easy_sync_txn_class_t txn_class;/* để S3c xếp ưu tiên */
    uint8_t  function;              /* 0x03 hoặc 0x10 */
    uint16_t address, quantity;
    const uint16_t *write_regs;     /* 0x10; còn hiệu lực tới khi gọi done */
} easy_sync_step_t;

typedef enum {
    EASY_SYNC_IO_OK,                /* trả lời đúng địa chỉ, function, độ dài, CRC */
    EASY_SYNC_IO_EXCEPTION,
    EASY_SYNC_IO_TIMEOUT,
    EASY_SYNC_IO_BAD_FRAME,
    EASY_SYNC_IO_NOT_SENT           /* cổng của gateway lỗi: không tính lỗi cho node */
} easy_sync_io_t;

int  easy_sync_master_init(easy_sync_master_t *m, const easy_sync_master_config_t *cfg);
void easy_sync_master_next(easy_sync_master_t *m, uint32_t now_ms, easy_sync_step_t *out);
int  easy_sync_master_done(easy_sync_master_t *m, uint32_t now_ms, uint32_t ticket,
                           easy_sync_io_t io, uint8_t exception,
                           const uint16_t *regs, size_t words);
int  easy_sync_master_run_store(easy_sync_master_t *m, uint32_t now_ms);

/* Lệnh của người vận hành: chỉ ghi nhận yêu cầu, kết quả báo bằng sự kiện.
 * reason và operator_name phải còn hiệu lực tới sự kiện đó. */
int  easy_sync_master_resolve_gap(easy_sync_master_t *m, uint64_t from, uint64_t to, int force,
                                  const char *reason, const char *operator_name);
int  easy_sync_master_clear_halt(easy_sync_master_t *m, const char *reason, const char *operator_name);
int  easy_sync_master_bind(easy_sync_master_t *m, uint64_t device_id, uint32_t now_ms);
void easy_sync_master_info(const easy_sync_master_t *m, easy_sync_master_info_t *out);
```

- Gọi `next` nhiều lần trước `done` thì nhận lại đúng bước cũ, cùng `ticket`. `done` với `ticket` khác bị từ chối và không đổi gì.
- Một context chỉ được một luồng gọi tại một thời điểm. Trong lúc `run_store` chạy, không gọi hàm nào khác của context đó; node khác trên bus vẫn chạy.
- Sự kiện báo qua hook `on_event(ctx, event)`, chỉ khi trạng thái **đổi**, không lặp lại mỗi vòng. Hook không được gọi ngược vào master.

**Thời gian:** `uint32_t` ms đơn điệu, tràn sau 49,7 ngày. Chỉ so bằng `(int32_t)(now - deadline) >= 0`. Mọi khoảng chờ tối đa vài giờ. Hạn đã qua được kéo về hiện tại ở mỗi lần gọi `next`, nên một hạn cũ không bao giờ bị hiểu nhầm thành tương lai. Bên gọi phải gọi `next` ít nhất một lần mỗi 24 ngày; vòng 30 giây của STATUS bảo đảm điều đó.

**Hợp đồng của bên gọi:** trước khi gửi, bỏ mọi byte còn trong bộ đệm nhận; kiểm tra địa chỉ, function, độ dài, CRC16 của trả lời. RTU không có số giao dịch nên trả lời trễ vẫn có thể lọt. Vì vậy:
- Echo của COMMAND chỉ là gợi ý. Chỉ RESULT có **đúng token** mới chứng minh lệnh được nhận.
- Kết luận nặng (mục 2.3) cần **hai STATUS khác giao dịch cùng nói một điều**.

### Tham số

| Tham số | Mặc định | Nguồn |
|---|---:|---|
| `fast_period_ms` | 1000 | Đề xuất; S3c sẽ điều phối |
| `status_period_ms` | 30.000 | SPEC 6.1 |
| `result_delay_ms` | 10 | SPEC 6.2 |
| `busy_poll_ms` | 20 | SPEC 6.2 |
| `command_deadline_ms` | 2000 | SPEC 6.2 |
| `gap_retry_ms`, số lần thử lại | 10.000, 3 | SPEC 6.4 |
| `storage_wait_ms` | 600.000 | Hạn chờ khi có cờ lỗi lưu trữ (mục 4) |
| `rescan_ms` | 3.600.000 | Chu kỳ đọc lại khoảng thiếu đang mở (mục 4.2) |
| Backoff | 1, 2, rồi 5 giây | SPEC 7 cho OFFLINE; đề xuất dùng chung |

## 2. Trạng thái

`BLOCKED` và `ACK_PENDING` của SPEC 6.1 là **cờ**, không phải trạng thái riêng, vì node có khoảng thiếu vẫn phải tải phần sau và vẫn đọc FAST_STATUS. `info` báo cả trạng thái lẫn cờ.

- `BLOCKED` = có khoảng thiếu chưa duyệt.
- `ACK_PENDING` = `cursor > acked`.

| Trạng thái | Việc làm | Có gửi COMMAND |
|---|---|---|
| DISCOVER | Đọc STATUS, kiểm tra | Không |
| LOAD | Store: `load`, `begin_journal`. Sau khi store lỗi thì ghi thử một transaction trước khi chạy tiếp, vì đĩa đầy vẫn đọc được | Không |
| VERIFY | Đọc lại record neo và so với store (mục 2.4) | FETCH, không kèm ACK |
| IDLE | Chọn việc kế tiếp (mục 2.2) | – |
| SEND | Xin epoch nếu chưa có, gửi COMMAND, chờ echo | Có |
| WAIT_RESULT | Đọc RESULT | Đang giữ lệnh |
| COMMIT | Store: ghi lô, mở khoảng thiếu, duyệt bỏ | Không |
| STORAGE_FAULT | `journal_id = 0`: cảnh báo, đọc STATUS theo backoff | Không |
| UNBOUND | `device_id` khác cấu hình, hoặc chưa gắn: cảnh báo, đọc STATUS mỗi 30 giây | Không |
| INCOMPATIBLE | Sai magic, version, schema, `record_bytes`, hoặc node trả lời trái đặc tả: như UNBOUND | Không |
| HALTED | CONFLICT hoặc `through > newest`: cảnh báo, vẫn đọc FAST_STATUS và STATUS | Không |
| OFFLINE | 3 lần liên tiếp không có trả lời hợp lệ: thử STATUS theo backoff | Không |
| STORE_FAULT | Store của gateway lỗi: cảnh báo, thử lại theo backoff, **vẫn đọc FAST_STATUS** | Không |

### 2.1 Bảng chuyển trạng thái

Mọi cặp (trạng thái, loại giao dịch) có thể xảy ra:

| | DISCOVER | IDLE | SEND | WAIT_RESULT | HALTED | STORE_FAULT | STORAGE_FAULT, UNBOUND, INCOMPATIBLE, OFFLINE |
|---|---|---|---|---|---|---|---|
| STATUS | Có | Có | – (1) | Chỉ khi chờ BUSY quá hạn | Có | – (2) | Có |
| FAST_STATUS | – (3) | Có | – (1) | Chỉ khi chờ BUSY quá hạn | Có | Có | – (4) |
| COMMAND | – (5) | – (5) | Có | – (5) | – (6) | – (6) | – (6) |
| RESULT | – (7) | – (7) | – (7) | Có | – (6) | – (6) | – (6) |

Lý do các ô không thể xảy ra: (1) lệnh đang gửi được làm xong trước, tối đa 2 giây; (2) STATUS được đọc ngay khi store chạy lại; (3) STATUS chứa mọi trường của FAST_STATUS; (4) node chưa dùng được, STATUS cần cho việc nhận lại; (5) chọn lệnh là chuyển ngay sang SEND; (6) bị cấm gửi lệnh, lệnh đang giữ đã bỏ; (7) chỉ đọc RESULT khi đang giữ lệnh. LOAD, COMMIT chỉ có bước STORE; VERIFY dựng lệnh rồi sang SEND ngay.

**Mọi giao dịch, mọi trạng thái:**

| Trả lời | Việc làm | Kế tiếp |
|---|---|---|
| Timeout, frame hỏng, sai số word; chưa đủ 3 lần liên tiếp | Gửi lại **nguyên** yêu cầu; COMMAND giữ token | Giữ nguyên |
| Như trên, lần thứ 3 | Bỏ lệnh đang giữ, báo OFFLINE | OFFLINE |
| `NOT_SENT` | Không tính lỗi cho node; chờ backoff | Giữ nguyên |

**STATUS** (mọi trạng thái có đọc STATUS):

| Trả lời | Việc làm | Kế tiếp |
|---|---|---|
| Exception 0x06 | Node đang phục hồi sau reboot; bỏ lệnh, đọc lại theo backoff | DISCOVER |
| Exception khác | Cảnh báo | INCOMPATIBLE |
| Sai magic, version, schema, `record_bytes` | Cảnh báo | INCOMPATIBLE |
| `device_id` khác cấu hình | Xác nhận lần hai; đang ở UNBOUND thì không cần | DISCOVER, rồi UNBOUND |
| `journal_id = 0` | Cảnh báo ngay | STORAGE_FAULT |
| `journal_id` khác nhật ký hiện hành trong store | Xác nhận lần hai | DISCOVER, rồi LOAD |
| `through > newest` | Xác nhận lần hai, rồi lưu cờ dừng | DISCOVER, rồi HALTED |
| Hợp lệ, chưa nạp store | – | LOAD |
| Hợp lệ, nhật ký có cờ dừng | – | HALTED |
| Hợp lệ, `newest` lùi | Báo sự kiện, bỏ lệnh | VERIFY |
| Hợp lệ, còn lại | Nếu đang chờ quyết định khoảng thiếu thì xét mục 4 | IDLE, hoặc WAIT_RESULT nếu đang giữ lệnh |

**FAST_STATUS:**

| Trả lời | IDLE, WAIT_RESULT | HALTED | STORE_FAULT |
|---|---|---|---|
| Không có gì lạ | Cập nhật `newest` | Giữ nguyên | Giữ nguyên |
| Cookie đổi, `newest` lùi | DISCOVER | DISCOVER | Giữ nguyên, đọc STATUS khi store chạy lại |
| Chỉ flags đổi | Đọc STATUS ngay, giữ trạng thái và lệnh đang giữ | Như bên trái | Giữ nguyên |
| Exception 0x06 | Node vừa reboot: bỏ lệnh, DISCOVER | DISCOVER | Giữ nguyên |
| Exception khác | INCOMPATIBLE | INCOMPATIBLE | Giữ nguyên |

**COMMAND trong SEND:**

| Trả lời | Việc làm | Kế tiếp |
|---|---|---|
| Echo | Hẹn đọc RESULT sau `result_delay_ms` | WAIT_RESULT |
| Exception 0x06 | Node đang giữ lệnh khác, thường là của phiên gateway trước. Gửi lại nguyên COMMAND sau `busy_poll_ms` | SEND |
| 0x06 quá `command_deadline_ms` | Bỏ lệnh, báo NODE_SLOW | DISCOVER |
| Exception 0x03 | Token có thể trùng vì DB được khôi phục từ bản cũ: xin epoch mới, thử lại **một** lần | SEND; lần hai INCOMPATIBLE |
| Exception khác | Cảnh báo | INCOMPATIBLE |

**RESULT trong WAIT_RESULT:**

| Trả lời | Việc làm | Kế tiếp |
|---|---|---|
| Exception 0x06 | Node đang phục hồi sau reboot: bỏ lệnh | DISCOVER |
| Exception khác | Cảnh báo | INCOMPATIBLE |
| IDLE | Node đã reboot, quên lệnh: bỏ lệnh | DISCOVER |
| Token khác | Bỏ kết quả. Lần 1, 2: gửi lại nguyên COMMAND. Lần 3: bỏ lệnh | SEND, rồi DISCOVER |
| BUSY | Từ đây chỉ đọc header 24 word, cách nhau `busy_poll_ms` | WAIT_RESULT |
| BUSY quá `command_deadline_ms` | Báo NODE_SLOW, **giữ token**, đọc header theo backoff; STATUS và FAST_STATUS đọc xen vào | WAIT_RESULT |
| Header hết BUSY, có record | Đọc đầy đủ | WAIT_RESULT |
| Đúng token, đã xong | Mục 2.5 | COMMIT, IDLE, VERIFY hoặc DISCOVER |

**Bước STORE:**

| Kết quả | Việc làm | Kế tiếp |
|---|---|---|
| OK | Cập nhật các mốc | IDLE, VERIFY hoặc HALTED |
| CONFLICT | Báo CONFLICT, lưu cờ dừng, không ACK | HALTED |
| Lỗi hoặc UNSURE | **Bỏ lô trong RAM**, backoff rồi nạp lại từ store | STORE_FAULT, rồi LOAD |
| Lỗi khi lưu cờ dừng | Vẫn dừng trong RAM, không COMMAND, thử lưu lại theo backoff tới khi được | HALTED |

HALTED chỉ thoát khi `journal_id` đổi, hoặc khi `clear_halt`.

### 2.2 Chọn việc trong IDLE

Theo thứ tự, lấy việc đầu tiên thỏa:

1. STATUS đến hạn 30 giây, hoặc đang cần xác nhận.
2. FAST_STATUS đến hạn.
3. `through < newest` và không trong thời gian chờ thử lại: **FETCH** từ `through + 1`. Kèm ACK `cursor` nếu `cursor > acked` và ACK không đang bị hoãn.
4. `cursor > acked` và ACK không bị hoãn: **ACK-only**.
5. Yêu cầu `resolve_gap` của người vận hành (mục 4.3).
6. Đọc lại khoảng thiếu đang mở (mục 4.2), mỗi lần một lô.
7. Không còn gì: WAIT tới hạn gần nhất.

Hệ quả:
- **ACK cuối:** hết record mới thì việc 4 tự chạy. Sau khi gateway khởi động lại, `cursor` lấy từ store và `acked` lấy từ STATUS, nên ACK còn thiếu được gửi lại mà không cần nhớ gì trong RAM.
- **`seq` gần `UINT64_MAX`:** chỉ so `through < newest` trước, rồi mới cộng 1, nên không tràn. Số record mong đợi tính bằng `newest - through`.
- **Node mất bản ghi ACK:** `acked` lùi về mốc cũ trong STATUS, việc 4 gửi lại ACK. Mốc `acked` luôn lấy giá trị node báo gần nhất, không giữ giá trị lớn nhất.

### 2.3 Kết luận phải xác nhận hai lần

`device_id` khác, `journal_id` đổi, `through > newest`. Lần đọc thứ hai cách lần đầu ít nhất 1 giây. Hai lần không giống nhau thì đếm lại từ đầu. Trong lúc chờ: không COMMAND.

### 2.4 VERIFY: kiểm tra record neo

Chạy mỗi khi đi qua DISCOVER → LOAD, tức là có khả năng node vừa reboot. FETCH đúng một record tại `last_record`, **không kèm ACK**, rồi so với store.

Record neo không đọc được, hoặc sai CRC32: thử tối đa 3 record đã lưu khác có `seq > acked`, từ lớn xuống nhỏ. Không so được record nào thì báo VERIFY_SKIPPED rồi mới tiếp tục.

Sau `clear_halt`, VERIFY kiểm tra thêm đúng `seq` đã gây xung đột, kể cả khi nó không phải record neo. Store giữ dấu "đang kiểm tra lại" tới khi VERIFY xong, nên gateway mất điện giữa chừng vẫn kiểm tra lại. Không đọc được `seq` đó thì **dừng lại như cũ**, vì chưa chứng minh được là hết xung đột.

Lý do: nếu node mất đuôi flash **và** mất `high_water`, nó có thể cấp lại `seq` mà gateway đã lưu. Nếu gateway offline trong lúc đó thì khi quay lại `newest` đã lớn hơn `through`, và không dấu hiệu nào khác lộ ra. Chỉ cần khi `last_record > acked`, vì mốc ACK bền đã là sàn của node.

### 2.5 Kiểm tra RESULT

Đúng token, `device_id`, `journal_id` trước. Sau đó theo mã; sai bất kỳ điều kiện nào thì là **lỗi giao thức**: bỏ kết quả, về DISCOVER, lần thứ ba liên tiếp thì INCOMPATIBLE.

| Mã | Điều kiện | Xử lý |
|---|---|---|
| OK, FETCH | `1 ≤ count ≤ max_records`, `first_seq = start_seq`, `acked_seq ≥ ack_through` | `validate_record`, rồi COMMIT |
| OK, ACK-only | `count = 0`, `first_seq = 0`, `acked_seq ≥ ack_through` | IDLE |
| NO_DATA | `count = 0`, `first_seq = 0` | `newest` đã lùi: DISCOVER |
| GAP | `first_seq = 0` hoặc `> start_seq`; `acked_seq ≥ start_seq` | Mở khoảng thiếu (mục 4) |
| WRONG_TARGET | `acked_seq = 0` | DISCOVER |
| BAD_REQUEST | Lệnh có ACK | DISCOVER; `through > newest` sẽ được xác nhận ở đó |
| STORAGE_ERROR, có ACK và `acked_seq < ack_through` | `first_seq = 0` | **Lỗi ghi ACK.** Cảnh báo, hoãn ACK theo `gap_retry_ms`, trong lúc đó vẫn FETCH không kèm ACK. **Không mở khoảng thiếu** |
| STORAGE_ERROR còn lại | `first_seq = 0` hoặc `> start_seq` | Mục 4 |

`acked > through` trong cùng nhật ký: báo STORE_BEHIND, vì DB của gateway có thể vừa khôi phục từ bản cũ. Vẫn tải phần node còn giữ; phần đã thu hồi sẽ trả GAP và thành khoảng thiếu.

**Thử lại một lệnh đã có kết quả phải dùng `request_id` mới.** Gửi lại token cũ thì node chỉ echo và giữ RESULT cũ, nên sẽ nhận lại đúng lỗi cũ mãi mãi. Token cũ chỉ dùng khi chưa nhận được kết quả.

`request_id` tới `0xFFFFFFFF` thì xin epoch mới trước lệnh kế tiếp.

### 2.6 Chống quay vòng

3 lệnh, hoặc 3 lần DISCOVER, liên tiếp không có tiến triển: chờ 1, 2, rồi 5 giây trước mỗi lệnh và mỗi lần DISCOVER kế tiếp, báo NO_PROGRESS một lần. **Tiến triển** là `through`, `cursor`, `acked` hoặc `newest` vượt mức cao nhất từng thấy, hoặc có record được lấp vào khoảng thiếu.

Làm rõ để không báo động sai:
- STATUS định kỳ 30 giây không tính là DISCOVER; nếu không, trụ rảnh nào cũng bị báo.
- Lệnh của VERIFY không tính riêng, vì mỗi vòng VERIFY đã tính một lần DISCOVER.
- Lệnh đọc lại khoảng thiếu không tính, vì đã có chu kỳ riêng; lệnh không lấp được gì thì cách nhau ít nhất 1 giây.

## 3. Store của gateway

```c
typedef enum {
    EASY_SYNC_GW_OK = 0,
    EASY_SYNC_GW_CONFLICT,   /* cùng khóa, khác nội dung; không ghi gì */
    EASY_SYNC_GW_FAILED,     /* chắc chắn chưa ghi gì */
    EASY_SYNC_GW_UNSURE      /* có thể đã commit, có thể chưa */
} easy_sync_gw_err_t;

typedef struct {
    uint64_t cursor, through, last_record, newest_seen;
    uint64_t halt_seq;
    uint32_t open_gaps;
    uint8_t  halt;           /* NONE, CONFLICT, SEQ_BEHIND, RECHECK */
} easy_sync_gw_state_t;

typedef struct {
    uint16_t stored, filled, late;   /* mới; lấp khoảng đang mở; đến muộn */
    uint64_t conflict_seq;
} easy_sync_gw_commit_t;

typedef struct { uint64_t from, to; uint16_t reason; uint8_t resolved, forced; } easy_sync_gap_t;

/* key = {device_id, journal_id}. */
new_epoch(ctx, *epoch)
load(ctx, device_id, *journal_id, *state)                 /* journal_id = 0: chưa có */
begin_journal(ctx, key, newest_seen, *state)
commit_batch(ctx, key, first_seq, count, record_bytes, records, *commit, *state)
open_gap(ctx, key, from, to, reason, raw, raw_bytes, *state)
resolve_gap(ctx, key, from, to, forced, reason, operator_name, *state)
set_halt(ctx, key, halt, seq, raw, raw_bytes, *state)
clear_halt(ctx, key, reason, operator_name, *state)       /* halt -> RECHECK */
prev_record(ctx, key, before, *seq)                       /* seq = 0: không có */
list_gaps(ctx, key, from, include_resolved, *gaps, capacity, *count)
```

`load` trả nhật ký hiện hành của thiết bị. `begin_journal` tạo trạng thái nếu chưa có (mọi mốc bằng 0), đặt nó thành hiện hành, và nâng `newest_seen`. Trạng thái khóa theo `(device_id, journal_id)`, nên quay lại nhật ký cũ thì chạy tiếp từ mốc cũ.

### 3.1 Cái gì nằm trong cùng một transaction

| Hàm | Trong một transaction |
|---|---|
| `new_epoch` | Tăng bộ đếm và ghi bền **trước khi** trả số |
| `begin_journal` | Tạo trạng thái, đổi nhật ký hiện hành, `newest_seen` |
| `commit_batch` | Xét từng `seq` theo bảng dưới; `through`, `last_record`, `cursor`. Có một record khác nội dung thì không ghi gì cả lô |
| `open_gap` | Thêm dòng khoảng thiếu, bản thô của record sai CRC32 nếu có; `through = to`; `cursor` |
| `resolve_gap` | Đánh dấu đã duyệt mọi phần đang mở nằm trong `[from, to]`, kèm lý do, người duyệt, có ép buộc hay không; `cursor` |
| `set_halt` | Cờ dừng, `seq`, và bản record gây xung đột để đối soát |
| `clear_halt` | Đổi cờ sang "đang kiểm tra lại", kèm lý do, người thực hiện |

`commit_batch` xét từng `seq`:

| `seq` | Việc làm |
|---|---|
| Đã có record | So nội dung |
| Lớn hơn `through` | Ghi, tăng `through` |
| Trong khoảng đang mở | Ghi, thu hẹp hoặc tách khoảng |
| Trong khoảng đã duyệt bỏ | Ghi, đánh dấu đến muộn; master báo LATE_RECORD |

Master chỉ dùng `state` khi hàm trả OK, và `conflict_seq` khi trả CONFLICT.

Trong mọi transaction, `cursor` tính lại theo một quy tắc duy nhất: **`cursor = from - 1` của khoảng thiếu đang mở thấp nhất; không có thì `cursor = through`.** Không phải quét bảng record.

Điều kiện đầu vào: `commit_batch` chỉ nhận `first_seq ≤ through + 1`, `open_gap` chỉ nhận `from = through + 1`, còn `resolve_gap` chỉ tác động phần đang mở. Nhờ vậy không bao giờ có lỗ không được ghi sổ.

### 3.2 Khi kết quả không rõ

Mọi lỗi khác CONFLICT xử lý giống hệt gateway vừa khởi động lại: bỏ lô trong RAM, backoff, `load`, rồi làm tiếp từ `through + 1`.
- Đã commit: `through` đã tăng, tải phần sau.
- Chưa commit: tải lại đúng lô đó.
- `resolve_gap` không rõ kết quả: nạp lại, không còn phần nào đang mở trong khoảng thì coi là đã duyệt.

Không ACK theo giá trị trong RAM khi chưa `load` lại được. Chỉ có một đường phục hồi nên mọi test khởi động lại cũng kiểm tra luôn trường hợp này. Giá phải trả là tải lại tối đa một lô và một lần VERIFY.

Store lỗi kéo dài: không FETCH, không ACK, vẫn đọc FAST_STATUS để ứng dụng biết trạng thái node.

### 3.3 Đổi nhật ký

`journal_id` mới, khác 0, đã xác nhận hai lần: gọi `begin_journal`, `cursor` bắt đầu từ 0. So trạng thái nhật ký cũ:

- `newest_seen > through` hoặc còn khoảng thiếu đang mở: báo **mất dữ liệu**, kèm các mốc.
- Ngược lại: chỉ báo đổi nhật ký.

`newest_seen` được lưu bền ở `begin_journal`, và ghi thêm khi hai STATUS liên tiếp đều cho thấy còn record chưa tải. Nhờ vậy gateway khởi động lại vẫn biết nhật ký cũ còn thiếu.

## 4. Khoảng thiếu

### 4.1 Mở

Sau mỗi STORAGE_ERROR hoặc GAP tại `through + 1`, đọc STATUS rồi mới quyết định. `newest_trước` là `newest_seq` đã biết trước khi gửi COMMAND đó.

| Node trả | Cờ lỗi lưu trữ (flag bit 0) | Việc làm |
|---|---|---|
| GAP, `first_seq ≠ 0` | Bất kỳ | Mở ngay tới `first_seq - 1`, vì record đã bị thu hồi |
| GAP, `first_seq = 0` | Tắt | Mở ngay tới `newest_trước` |
| STORAGE_ERROR hoặc sai CRC32 | Tắt | Thử lại 3 lần, cách 10 giây (tổng 4 lần đọc), rồi mở tới `first_seq - 1`, hoặc tới `newest_trước` nếu `first_seq = 0` |
| STORAGE_ERROR hoặc sai CRC32, biết record kế tiếp | Bật | Thử lại mỗi 10 giây và cảnh báo, tối đa `storage_wait_ms`; quá hạn thì mở và tải tiếp |
| Bất kỳ, `first_seq = 0` | Bật | **Không mở.** Cảnh báo, thử lại mãi, vì node cũng trả 0 khi flash lỗi tạm thời |

- Mỗi lần thử dùng `request_id` mới. Trong lúc chờ vẫn ACK và đọc FAST_STATUS.
- Cờ vừa tắt thì đếm lại 3 lần thử từ đầu.
- Mở xong: báo GAP_OPENED, tải tiếp từ `to + 1`. `cursor` và ACK đứng yên tại `from - 1`.

Sau khi gateway khởi động lại: `load` trả `through` và `cursor`, tải tiếp từ `through + 1`. Không tải lại phần đã có sau khoảng thiếu. Số lần thử lại đang dở được đếm lại từ đầu.

### 4.2 Đọc lại khoảng đang mở

Bắt đầu một lượt quét khi: node online lại hoặc gateway vừa khởi động, cờ lỗi lưu trữ tắt, và mỗi `rescan_ms`.

- Mỗi lần một lô, xếp sau tải record mới và ACK.
- Lô chỉ nằm trong một khoảng đang mở. Node trả GAP hoặc STORAGE_ERROR thì nhảy tới `first_seq`; `first_seq = 0` thì kết thúc lượt quét.
- Đọc được thì `commit_batch` lấp vào.

### 4.3 Duyệt bỏ

`resolve_gap(from, to, force, ...)` là yêu cầu không đồng bộ, mỗi lúc một yêu cầu:

1. `[from, to]` phải nằm trong một khoảng đang mở, nếu không báo RESOLVE_NOT_FOUND.
2. Node offline, chưa dùng được, hoặc có cờ lỗi lưu trữ: báo RESOLVE_REFUSED. Có `force` thì duyệt luôn phần còn mở, không đọc lại, và lưu dấu ép buộc.
3. Đọc lại khoảng đó lần cuối như mục 4.2, nhưng chỗ không đọc được phải thử đủ 4 lần, cách nhau 1 giây, rồi mới nhảy qua. Duyệt bỏ không hoàn tác được, nên một lần đọc lỗi thoáng qua chưa đủ.
4. Đọc STATUS. Cờ lỗi lưu trữ vừa bật thì xử lý như bước 2, vì lần đọc vừa rồi không đáng tin.
5. Duyệt bỏ các phần vẫn không đọc được, báo RESOLVE_DONE. `cursor` tăng, rồi ACK.

Store đang lỗi thì yêu cầu chờ, không bị từ chối. Đổi nhật ký thì báo RESOLVE_NOT_FOUND.

Node đang HALTED thì luôn từ chối, kể cả khi có `force`. `force` chỉ có tác dụng ở bước 2 và 4; node bình thường thì vẫn đọc lại.

## 5. CONFLICT và dừng

- CONFLICT phát hiện ở `commit_batch` hoặc VERIFY. SEQ_BEHIND khi `through > newest`; `halt_seq = 0`.
- Không ghi đè bản cũ. `set_halt` lưu bền cờ dừng, `seq`, và bản mới để đối soát.
- HALTED: không COMMAND nào nữa, kể cả ACK. Vẫn đọc FAST_STATUS và STATUS.
- Lưu cờ thất bại: vẫn dừng, thử lưu lại tới khi được.
- Cờ gắn với nhật ký, nên nhật ký mới chạy bình thường.
- **`clear_halt` nghĩa là "kiểm tra lại"**, không phải bỏ qua: chạy lại DISCOVER và VERIFY, còn xung đột thì dừng lại. Không có chế độ bỏ qua xung đột.
- Xung đột thật được xử lý ở node: xuất nhật ký, rồi kỹ thuật viên tạo `journal_id` mới.

## 6. `validate_record`

```c
/* 0: hợp lệ. Khác 0: sai. Chỉ đọc RAM. */
int (*validate_record)(void *ctx, uint64_t seq, const uint8_t *record, uint16_t record_bytes);
```

Gọi cho từng record trước COMMIT. Record thứ `i` của lô sai:

1. COMMIT các record đứng trước nó.
2. Đọc lại riêng `seq` đó, `max_records = 1`, **`request_id` mới** (đọc lại RESULT cũ chỉ nhận lại đúng dữ liệu cũ).
3. Xử lý như STORAGE_ERROR ở mục 4.1, chung bộ đếm.
4. Vẫn sai: `open_gap(seq, seq, BAD_RECORD)` kèm **bản thô**, lưu bền cùng khoảng thiếu; tải tiếp từ `seq + 1`.

Hook để trống thì coi mọi record là hợp lệ.

## 7. Bộ nhớ

| Buffer | Kích thước | Ai cấp | Dùng chung được không |
|---|---:|---|---|
| Context master | 656 byte trên máy 64 bit (đo bằng `sizeof`) | Bên gọi, mỗi node một | Không |
| COMMAND đang giữ | 48 byte | Trong context | Không |
| Lô record chờ COMMIT | 202 byte | Bên gọi, mỗi node một | Không, vì còn dùng khi DB đang ghi |
| Thanh ghi nhận | 250 byte (125 word) | Bên gọi | **Có**, mỗi bus một; chỉ dùng trong `done` |
| Frame RTU | 256 byte | Bên gọi | Có, mỗi bus một |

32 node cần khoảng 27 KB, chưa tính buffer mỗi bus. Không `malloc`. Danh sách khoảng thiếu nằm ở store, master chỉ giữ số lượng.

## 8. Test

### 8.1 Bộ mô phỏng

- `node.c` thật, `ram_store.c` thật, `master.c` thật. Ở giữa là frame RTU đủ địa chỉ và CRC16, đồng hồ ảo, một nguồn ngẫu nhiên theo seed; test hỏng thì in seed.
- Lỗi đường truyền, áp dụng riêng cho chiều đi và chiều về: mất; lặp (node nhận yêu cầu hai lần); hỏng một hoặc nhiều byte; trễ, tức là trả lời cũ đến trong giao dịch sau.
- Node mất điện: tại mọi điểm ghi và mọi lần nhả khóa, như S3a.
- Gateway mất điện: trước, giữa và sau mỗi transaction; giữa mọi cặp `next` và `done`. Chỉ còn lại phần bền của store.
- Store gateway trong RAM: transaction ghi vào bản nháp rồi đổi một lần. Có thể ép FAILED, UNSURE đã ghi, UNSURE chưa ghi.

### 8.2 Sổ độc lập

Sổ ghi mọi `(journal_id, seq, nội dung)` mà `append` trả thành công, không dùng code của master hay store. Cuối mỗi lần chạy:

- Record ở gateway khớp 100% sổ, không thiếu, không thừa; trừ `seq` mà test cố ý làm hỏng, và các `seq` đó phải nằm đúng trong khoảng thiếu.
- Sau khi hết lỗi, trong thời gian ảo có giới hạn: `through = newest`, `acked = cursor`.

Kiểm tra ở **mỗi** COMMAND được gửi:

- `ack_through` không vượt mốc liên tục, tính lại bằng cách quét trực tiếp record và khoảng đã duyệt trong phần bền của store.
- Không token nào mang hai nội dung.
- Lệnh qua được `easy_sync_command_check`; không có COMMAND trong trạng thái bị cấm.
- Node không thu hồi record nào mà gateway chưa lưu.

Khoảng thiếu:

- Record được lấp vào phải khớp sổ.
- Lúc duyệt bỏ, không `seq` nào trong phần bị bỏ còn đọc được ở node, trừ khi ép buộc.

### 8.3 Danh sách

| # | Test | Mong đợi |
|---|---|---|
| 1 | Từng dòng bảng 2.1 | Đúng việc làm và trạng thái kế tiếp |
| 2 | Mất echo, khi node đã nhận và chưa nhận | Cùng token, xử lý một lần |
| 3 | Mất RESULT; RESULT của token cũ; echo cũ đến trễ | Bỏ kết quả sai, không commit nhầm |
| 4 | Node đang giữ lệnh của phiên trước: 0x06, rồi xong | Lệnh mới chạy được, không cần reset node |
| 5 | BUSY 10 giây | Chỉ đọc 24 word, cách ≥ 20 ms, giữ token, backoff; xong thì dùng kết quả đó |
| 6 | Node reboot ở mọi bước, RESULT trả IDLE | Đọc STATUS, tải tiếp |
| 7 | `journal_id`: bằng 0; 0 rồi trở lại; đổi; đổi khi nhật ký cũ còn thiếu; quay lại nhật ký cũ | Đúng mục 3.3, không COMMAND khi bằng 0 |
| 8 | `device_id` khác; một STATUS trễ mang giá trị cũ | UNBOUND chỉ sau hai lần xác nhận |
| 9 | `newest` lùi nhưng còn ≥ `through`; `through > newest` | Tiếp tục; HALTED |
| 10 | Node cấp lại `seq` khi gateway offline | VERIFY bắt được CONFLICT, không ACK |
| 11 | Ghi ACK lỗi một lần, lỗi mãi | Vẫn tải record, không mở khoảng thiếu, ACK lại sau |
| 12 | ACK cuối; gateway reboot trước ACK cuối; node mất bản ghi ACK | `acked = cursor` |
| 13 | `seq` tới `UINT64_MAX` | Không tràn, dừng đúng |
| 14 | Record hỏng ở đầu, giữa, cuối; nhiều khoảng thiếu; duyệt theo thứ tự bất kỳ | Phần sau vẫn tải, ACK đứng yên, duyệt xong thì chạy |
| 15 | Gateway reboot khi có khoảng thiếu | Không FETCH lại `seq` nào `≤ through`, trừ record neo |
| 16 | CRC32 sai một lần, sai mãi | Đọc lại bằng token mới; mở khoảng thiếu sau 3 lần thử lại |
| 17 | FAILED, UNSURE đã ghi, UNSURE chưa ghi ở từng hàm store | Không mất, không trùng, không ACK sớm |
| 18 | CONFLICT khi commit; gateway reboot; `clear_halt` khi còn và khi hết xung đột; lưu cờ thất bại | Bản cũ còn nguyên, vẫn dừng; không COMMAND nào lọt ra |
| 19 | Đồng hồ bắt đầu ở `0xFFFFFF00`, tràn giữa mỗi loại chờ | Như bình thường |
| 20 | `request_id` tràn; DB khôi phục từ bản cũ nên trùng epoch | Epoch mới, chạy tiếp |
| 21 | Cắt điện gateway ở mọi điểm × kịch bản 40 record | Sổ khớp |
| 22 | Cắt điện node ở mọi điểm × kịch bản 40 record | Sổ khớp |
| 23 | Ngẫu nhiên: mọi lỗi cùng lúc, hàng nghìn seed | Sổ khớp |
| 24 | Đọc lại khoảng đang mở: online lại, cờ tắt, mỗi giờ; lấp đầu, giữa, cuối khoảng | Khoảng thu hẹp hoặc tách, nội dung khớp sổ |
| 25 | `resolve_gap`: đọc lại được một phần, offline, cờ lỗi, ép buộc, UNSURE | Đúng mục 4.3 |
| 26 | Cờ lỗi lưu trữ quá 10 phút, `first_seq` khác 0 và bằng 0 | Mở; không mở |
| 27 | Node luôn trả NO_DATA, WRONG_TARGET, IDLE, BAD_REQUEST, STORAGE_ERROR | Số giao dịch mỗi phút có chặn trên |
| 28 | DB gateway khôi phục từ bản cũ | STORE_BEHIND, tải phần còn giữ, phần đã thu hồi thành khoảng thiếu |
| 29 | Record neo không đọc được | Thử 3 record khác, rồi VERIFY_SKIPPED |
| 30 | Store lỗi kéo dài | Không FETCH, không ACK, vẫn có FAST_STATUS |
| 31 | Fuzz `done`: thanh ghi, độ dài, exception, `ticket` bất kỳ | Không truy cập sai bộ nhớ; không commit khi token sai |

GCC và Clang, ASan và UBSan; test nặng chia phần chạy song song. Cài lỗi cố ý vào `master.c` như đã làm với `node.c`. Biên dịch thử với `EASY_SYNC_DISABLE_MASTER`.

## 9. Quyết định cho các điểm SPEC chưa rõ

| # | Quyết định |
|---|---|
| Q1 | `first_seq = 0` thì mở một khoảng tới `newest_trước` |
| Q2 | Thay bằng mục 4.1: có cờ lỗi lưu trữ thì chờ tối đa 10 phút; `first_seq = 0` thì không mở |
| Q3 | Có VERIFY, thử thêm 3 record khác |
| Q4 | Xét `through > newest` |
| Q5 | Thay bằng mục 5: cờ dừng bền, `clear_halt` là kiểm tra lại |
| Q6 | Có INCOMPATIBLE |
| Q7 | Chung một bộ đếm: 3 lần thử lại, cách 10 giây |
| Q8 | BUSY quá 2 giây: giữ token, đọc header theo backoff |
| Q9 | Lưu bền `newest_seen` |
| Q10 | Kết luận nặng cần hai STATUS |
| Q11 | Bản thô lưu bền cùng khoảng thiếu |
| Q12 | Khoảng thiếu lấp lại được (mục 4.2), và luôn đọc lại trước khi duyệt bỏ (mục 4.3) |

Không điểm nào đổi wire format hay `node.c`. Backend của node phải bật flag bit 0 khi đọc flash lỗi phần cứng (SPEC mục 5.2).
