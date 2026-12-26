# Easy_Sync by EasyConnect

**Đặc tả triển khai v0.4 · 25/12/2026 · Wire version 0x0004**

Easy_Sync là thư viện C99 đồng bộ nhật ký có thứ tự từ node về gateway qua Modbus RTU trên RS-485. Tài liệu này thay thế v0.3 và là nguồn yêu cầu chính của thư viện. Nội dung riêng của từng sản phẩm, ví dụ trụ bơm, nằm ở repo của sản phẩm đó.

## 0. Thay đổi so với v0.3

| Mục | v0.4 |
|---|---|
| Record hỏng hoặc bị mất | Có `resolve_gap` do người vận hành duyệt, không kẹt vĩnh viễn |
| Kết quả GAP và STORAGE_ERROR | `first_seq` báo record kế tiếp còn đọc được |
| Node vừa khởi động, chưa có lệnh | RESULT trả mã mới 7 IDLE |
| Quy tắc exception | Mỗi trường hợp chỉ có một cách trả lời (mục 4.4) |
| CRC đầu cuối | Record có CRC32 trong payload, gateway kiểm tra trước khi commit |
| Mất phần cuối nhật ký | Không cấp lại `seq` cũ, dùng sàn `seq` (mục 5.4) |
| Đọc RESULT khi BUSY | Chỉ đọc header 24 word |
| Backend chính trên STM32 | `nor_ring`; littlefs không thuộc phạm vi v0.4 |
| Stack Modbus trên STM32 | nanoMODBUS |
| Sức khỏe bus | Thuộc lõi master (mục 7) |
| Phạm vi | Chỉ STM32 và gateway Linux. ESP32, Windows để sau |

Wire v0.4 không tương thích v0.3. Master từ chối gửi COMMAND nếu magic hoặc version khác.

## 1. Nguyên tắc bất biến

1. Node chỉ công bố một `seq` sau khi record đã ghi bền.
2. Đọc không làm thay đổi hay xóa dữ liệu. Gửi lại cùng một lệnh là an toàn.
3. Gateway chỉ ACK mốc đã commit bền xuống đĩa.
4. Node chỉ báo `acked_seq` mới sau khi mốc đó đã ghi bền.
5. Node không thu hồi record chưa ACK.
6. Một `seq` đã từng cấp trong một nhật ký thì không bao giờ cấp lại cho nội dung khác.
7. Không bên nào tự nhảy qua khoảng thiếu. Chỉ người vận hành được duyệt việc bỏ qua.

## 2. Phạm vi và cấu trúc

```text
easy_sync/                 ← repo riêng, gắn vào dự án bằng git submodule
  include/easy_sync/   easy_sync_config.h  wire.h  node.h  master.h
  src/                 wire.c  node.c  master.c
  adapters/nanomodbus/ Nối node core với nanoMODBUS
  adapters/nor_ring/   Nhật ký trên SPI NOR
  tests/               Test chạy trên PC
  vectors/             easy_sync_vectors_v0.4.json, nor_ring_v1_record48.hex
  docs/                Đặc tả này
  CLAUDE.md            Quy tắc cho Claude Code khi sửa thư viện
  CMakeLists.txt  LICENSE  CHANGELOG.md  README.md
```

- Core không phụ thuộc HAL, RTOS, nanoMODBUS, SQLite và không dùng `malloc`.
- Mọi context và buffer do bên gọi cấp.
- Tên hàm công khai dùng tiền tố `easy_sync_`.
- Có macro `EASY_SYNC_DISABLE_NODE` và `EASY_SYNC_DISABLE_MASTER`.
- Phiên bản thư viện theo semver, tách khỏi wire version.
- Không ép buffer thanh ghi thành struct C. Mã hóa và giải mã từng trường.
- Lõi không chứa khái niệm nào của trụ bơm.

## 3. Định danh

| Trường | Kiểu | Quy tắc |
|---|---|---|
| `device_id` | u64 | Do ứng dụng cấp, khác 0, không đổi khi đổi địa chỉ hay cổng |
| `journal_id` | u64 | Số ngẫu nhiên khác 0, tạo khi khởi tạo nhật ký mới, giữ qua reboot |
| `seq` | u64 | Bắt đầu từ 1, tăng 1 cho mỗi record |
| `newest_seq` | u64 | `seq` cao nhất từng cấp và ghi bền; 0 nếu chưa có |
| `oldest_seq` | u64 | Record cũ nhất còn đọc được; 0 nếu không còn record |
| `acked_seq` | u64 | Mốc ACK cộng dồn đã ghi bền; chỉ tăng |
| `cursor` | u64 | Phía gateway: mốc liên tục cao nhất đã commit hoặc đã được duyệt bỏ qua |

Khóa duy nhất tại gateway: `(device_id, journal_id, seq)`.

`seq` liên tục trong điều kiện bình thường. Ngoại lệ duy nhất là khoảng mất do sàn `seq` ở mục 5.4.

`journal_id = 0` trong STATUS không phải một định danh. Nó có nghĩa là **nhật ký chưa mở được**: chip hỏng, nhật ký lạ, hoặc đang chờ xác nhận mất nhật ký. Khi đó `oldest_seq`, `newest_seq`, `acked_seq` đều bằng 0 và flag bit 0 bật, kể cả khi node còn biết ID cũ.

## 4. Giao thức

### 4.1 Quy ước

- Chỉ dùng function `0x03` và `0x10`, unicast. Capability `0x17` luôn bằng 0.
- Địa chỉ là offset PDU bắt đầu từ 0. Số nhiều word gửi word cao trước, byte cao trước.
- Payload là chuỗi byte: byte chẵn ở byte cao của word. Tổng byte lẻ thì thêm một byte 0 ở cuối lô.
- Bit chưa định nghĩa và `reserved` gửi bằng 0. Bên nhận STATUS và FAST_STATUS bỏ qua các bit này, không coi là lỗi. Riêng COMMAND có bit lạ thì bị từ chối theo mục 4.4.

### 4.2 Bản đồ thanh ghi

| Vùng | Base | Word | Trường theo thứ tự (số word) |
|---|---:|---:|---|
| STATUS | 0x5000 | 29 | magic (1), version (1), capabilities (1), device_id (4), journal_id (4), oldest_seq (4), newest_seq (4), acked_seq (4), schema_id (1), record_bytes (1), flags (1), free_records_estimate (2), reserved (1) |
| FAST_STATUS | 0x5040 | 8 | app_state (1), flags (1), newest_seq (4), journal_cookie (2) |
| COMMAND | 0x5100 | 24 | gateway_epoch (4), request_id (2), device_id (4), journal_id (4), flags (1), start_seq (4), ack_through (4), max_records (1) |
| RESULT header | 0x5200 | 24 | gateway_epoch (4), request_id (2), device_id (4), journal_id (4), result_code (1), record_count (1), first_seq (4), acked_seq (4) |
| RESULT payload | 0x5218 | ≤ 101 | Các record liên tiếp |
| Vùng ứng dụng | 0x6000–0x6FFF | – | Do profile định nghĩa, lõi không xử lý |

- `magic = 0x4553`, `version = 0x0004`.
- `capabilities`: bit 0 = 0x17 (luôn 0), bit 1 = FAST_STATUS (luôn 1 trong v0.4).
- `flags` của STATUS và FAST_STATUS: bit 0 lỗi lưu trữ, bit 1 sắp đầy, bit 2 đầy, bit 3 có khoảng `seq` bị mất.
- Bit 3 bật khi còn khoảng mất nằm sau `acked_seq`, và tắt khi ACK đã vượt qua khoảng đó.
- `free_records_estimate = 0xFFFFFFFF` khi chưa biết.
- `journal_cookie` = CRC-32/ISO-HDLC của 16 byte `device_id || journal_id`, big-endian. Cookie chỉ để phát hiện thay đổi, không dùng làm định danh.
- `record_bytes` từ 1 đến 202. `max_records ≤ floor(202 / record_bytes)`.

### 4.3 Lệnh

Cờ COMMAND: bit 0 = `HAS_ACK`.

| Loại | Điều kiện |
|---|---|
| FETCH | `max_records > 0`, `start_seq > 0`, `HAS_ACK = 0`, `ack_through = 0` |
| FETCH + ACK | Như FETCH, `HAS_ACK = 1`, `start_seq > ack_through` |
| ACK-only | `HAS_ACK = 1`, `max_records = 0`, `start_seq = 0` |

Token là cặp `(gateway_epoch, request_id)`. `gateway_epoch` khác 0, mới sau mỗi lần gateway khởi động và lấy từ bộ đếm bền trong DB. `request_id` tăng trong phiên; sắp tràn thì mở epoch mới. `gateway_epoch = 0` là lệnh sai, vì trùng với RESULT lúc IDLE. `request_id = 0` là giá trị hợp lệ.

Node xử lý COMMAND theo đúng thứ tự:

1. Kiểm tra tĩnh theo mục 4.4. Không đạt thì trả exception, không đổi RESULT. Bước này không xét `device_id` và `journal_id`, kể cả khi bằng 0; việc đó thuộc bước 5.
2. Token và nội dung giống hệt lệnh đang giữ: trả echo, không làm lại. Cùng token nhưng khác nội dung: exception 0x03, kể cả khi đang BUSY.
3. Đang BUSY với lệnh khác: exception 0x06.
4. Nhận lệnh: đặt RESULT thành token mới + BUSY trong cùng một vùng khóa, rồi trả echo. RESULT lúc BUSY mang định danh của lệnh; `acked_seq` là mốc hiện tại, hoặc 0 nếu lệnh sai đích.
5. Worker xử lý ngoài callback: sai `device_id` hoặc `journal_id` thì WRONG_TARGET, không có tác dụng phụ. Khi nhật ký chưa mở được, mọi COMMAND đều WRONG_TARGET, gồm cả lệnh có `journal_id = 0`.
6. Có ACK: `ack_through > newest_seq` thì BAD_REQUEST. Lớn hơn `acked_seq` thì ghi bền rồi mới cập nhật. Nhỏ hơn hoặc bằng thì bỏ qua, không báo lỗi.
7. Có FETCH: đọc và kiểm tra từng record, dừng trước record lỗi, rồi công bố toàn bộ RESULT trong một vùng khóa.

ACK thành công nhưng FETCH lỗi thì RESULT vẫn mang `acked_seq` mới.

Ghi bền ACK thất bại thì trả STORAGE_ERROR với `first_seq = 0`, `acked_seq` giữ mốc cũ, và không làm phần FETCH.

Khi lệnh BUSY lâu, ví dụ worker đang chạy `maintain`, STATUS, FAST_STATUS và RESULT vẫn đọc được bình thường.

### 4.4 Quy tắc trả lời, không có lựa chọn khác

| Yêu cầu | Trả lời |
|---|---|
| 0x03 đúng base và đúng độ dài của STATUS hoặc FAST_STATUS | Dữ liệu |
| 0x03 tại 0x5200, độ dài 24–125 word | Dữ liệu, phần thừa điền 0 |
| 0x03 bất kỳ địa chỉ hoặc độ dài khác trong 0x5000–0x5FFF, gồm cả COMMAND | Exception 0x02 |
| 0x10 không bắt đầu tại 0x5100 | Exception 0x02 |
| 0x10 tại 0x5100, khác 24 word | Exception 0x03 |
| COMMAND có bit lạ, `gateway_epoch = 0`, sai điều kiện mục 4.3, hoặc `max_records` quá giới hạn | Exception 0x03 |
| Token đang giữ nhưng nội dung khác | Exception 0x03 |
| COMMAND mới khi đang BUSY | Exception 0x06 |
| Bất kỳ yêu cầu nào khi node còn đang phục hồi nhật ký lúc khởi động | Exception 0x06 |
| Function khác | Exception 0x01 |
| Broadcast vào 0x5000–0x5FFF | Bỏ qua, không trả lời, không tác dụng phụ |

### 4.5 Kết quả

| Mã | Tên | `record_count` | `first_seq` |
|---|---|---|---|
| 0 | OK | FETCH: ≥ 1. ACK-only: 0 | FETCH: bằng `start_seq`. ACK-only: 0 |
| 1 | NO_DATA | 0 | 0 |
| 2 | BUSY | 0 | 0 |
| 3 | GAP | 0 | `seq` kế tiếp đọc được, 0 nếu không có |
| 4 | WRONG_TARGET | 0 | 0; `acked_seq = 0`, định danh lấy từ COMMAND |
| 5 | BAD_REQUEST | 0 | 0 |
| 6 | STORAGE_ERROR | 0 | `seq` kế tiếp đọc được, 0 nếu không có hoặc nếu lỗi khi ghi bền ACK |
| 7 | IDLE | 0 | 0; mọi trường khác bằng 0 |

- NO_DATA: `start_seq > newest_seq`.
- GAP: `start_seq` thuộc vùng đã thu hồi, tức là nằm trước vùng còn giữ **và** `≤ acked_seq`.
- STORAGE_ERROR: `start_seq` thuộc vùng còn giữ nhưng record hỏng, hoặc thuộc khoảng mất ở mục 5.4.
- Lô OK được phép ngắn hơn `max_records`. Khi gặp record lỗi giữa lô, chỉ trả phần liên tục phía trước.

## 5. Hợp đồng node

### 5.1 API

```c
int  easy_sync_node_init(easy_sync_node_t *n, const easy_sync_node_config_t *cfg);
int  easy_sync_node_read_regs(easy_sync_node_t *n, uint16_t addr, uint16_t qty, uint16_t *out);
int  easy_sync_node_write_regs(easy_sync_node_t *n, uint16_t addr, uint16_t qty, const uint16_t *in);
int  easy_sync_node_step(easy_sync_node_t *n);
int  easy_sync_node_append(easy_sync_node_t *n, const void *record, uint64_t *seq_out);
void easy_sync_node_set_app_state(easy_sync_node_t *n, uint16_t state);
```

- `read_regs` và `write_regs` trả 0 hoặc mã exception Modbus. Chúng chỉ chép RAM, không chạm flash, không chờ.
- `node_step` và `node_append` chạy ở **một** worker duy nhất.
- `cfg` có hook `lock/unlock` bắt buộc để bảo vệ snapshot. Vùng khóa chỉ chép dữ liệu, không gọi storage.
- `cfg` có hook tùy chọn `on_committed(seq)`. Thứ tự bắt buộc: ghi bền → hook → công bố `newest_seq`. Hook chạy trong worker, ngoài vùng khóa. Hook chỉ được ghi vùng nhanh như backup SRAM; không chạm flash, không gọi ngược vào node. Node cũng gọi hook khi mở nhật ký mà thấy `newest_seq` lớn hơn mốc đã báo.
- `node_init` chỉ dùng RAM. Nên bật Modbus trước rồi mới mở nhật ký; trong lúc đó node trả 0x06.

### 5.2 Hợp đồng lưu trữ

`append`, `read(seq)`, `next_readable(seq)`, `get_status`, `persist_ack`, `maintain`.

- `append` chỉ trả thành công khi record đọc lại đúng và đã có dấu commit. Trả lỗi thường thì record chắc chắn không tồn tại.
- Nếu không chắc record có tồn tại hay không, `append` trả UNSURE và backend khóa mọi `append` cho tới khi nhật ký được mở lại. Mở lại được mà không cần reset MCU; trong lúc đó node vẫn trả lời Modbus bằng trạng thái đã công bố gần nhất.
- Sau UNSURE, hoặc sau khi mất điện lúc đang `append`, ứng dụng phải mở nhật ký và so với record cuối **trước khi chạy `maintain`** và trước khi ghi lại cùng dữ liệu.
- `append` và `maintain` **không bao giờ thu hồi record có `seq = newest_seq`**, kể cả khi đã ACK, để ứng dụng luôn đọc lại được record cuối sau khi khởi động. Vì vậy, không đọc được record cuối nghĩa là record đó hỏng hoặc bị mất, không phải đã thu hồi.
- Backend cấp `seq`. `get_status` chỉ đọc RAM.
- Lỗi phần cứng phải tách khỏi record hỏng. Hàm đọc flash báo lỗi, hoặc cùng một chỗ đọc ra khác nhau giữa các lần, là lỗi phần cứng (IO). Đọc nhiều lần giống nhau mà CRC sai mới là record hỏng (BAD). Chỉ riêng một slot cứ đọc khác nhau, trong khi chỗ khác đọc ổn định, thì sau 3 lần thử được coi là BAD.
- `append` được xóa tối đa một sector khi không còn sector đã xóa sẵn mà có sector được phép thu hồi.
- `read` hoặc `next_readable` gặp lỗi phần cứng thì backend phải bật flag bit 0 cho tới khi đọc lại được. Node trả `first_seq = 0` cả khi không còn record lẫn khi `next_readable` lỗi; gateway phân biệt hai trường hợp bằng bit này.
- `maintain` làm việc chậm như xóa sector trước. Ứng dụng quyết định khi nào được gọi.

### 5.3 Backend `nor_ring`

Nằm ở `adapters/nor_ring`. Chi tiết và lý do ở `docs/design_s4.md`.

**Cấu hình.** Bên gọi cấp ba hàm `read`, `program`, `erase` có mã lỗi, và vị trí, số sector của hai vùng **meta** và **log**. `nor_ring` không biết loại chip, không đọc JEDEC, không biết các vùng khác trên chip. Layout cụ thể thuộc profile của ứng dụng. Meta cần ít nhất 2 sector tốt, khuyến nghị 4. RAM cố định, không tăng theo số sector.

**Cỡ slot.** `record_bytes` từ 1 tới 202. Cỡ slot S là lũy thừa của 2 nhỏ nhất chứa đủ `record_bytes + 16`, tối thiểu 64: 64 byte cho record tới 48, 128 cho tới 112, 256 cho tới 202. Sector phải chứa ít nhất 4 slot.

Số nguyên trong flash là little-endian. Commit = `0xA5C35A3C`. Dấu `ERASED` = `0x45524153`. Mỗi khối kết thúc bằng CRC32 rồi commit. Slot record dài S byte: CRC32 ở S − 8, commit ở S − 4. Header và bản ghi meta luôn dài 64 byte: CRC32 ở 56, commit ở 60.

| Khối | Nội dung |
|---|---|
| Slot record | `seq` u64 (0) · record (8) · 0 cho tới CRC. CRC tính trên `device_id`, `journal_id` (không ghi vào slot), rồi byte 0 đến S − 9 |
| Header sector log, 64 byte đầu của slot đầu | `ERASED` (0) · phiên bản u8 (4) · log2 cỡ sector u8 (5) · `record_bytes` u8 (6) · 0 (7) · `device_id` u64 (8) · `journal_id` u64 (16) · `first_seq` u64 (24) · `lost_through` u64 (32) · `log_first` u16 (40) · `log_sectors` u16 (42) · `lost_count` u64 (44) · 0 (52). CRC tính trên byte 4–55 |
| Bản ghi meta | `generation` u32 (0) · phiên bản u8 (4) · log2 cỡ sector u8 (5) · `record_bytes` u8 (6) · trạng thái u8 (7): 1 đang tạo, 2 đang dùng · `device_id` u64 (8) · `journal_id` u64 (16) · `acked_seq` u64 (24), khi đang tạo là sàn `seq` · `log_first` u16 (32) · `log_sectors` u16 (34) · 10 × u16 số sector hỏng (36), `0xFFFF` là trống. CRC tính trên byte 0–55 |

`lost_through` là `seq` cuối của khoảng mất gần nhất, `lost_count` là tổng số `seq` đã mất. Slot đầu của sector meta chỉ có dấu `ERASED`. Bản meta hợp lệ có `generation` lớn nhất là bản đang dùng.

Phiên bản định dạng hiện là 1. CRC đúng mà phiên bản lạ thì báo lỗi, không ghi, không xóa. Vị trí của phiên bản, CRC và commit không đổi ở các phiên bản sau.

Quy tắc ghi:

1. Xóa sector xong, đọc lại thấy trắng, mới ghi dấu `ERASED`. Sector không có dấu này phải xóa lại trước khi dùng, kể cả khi đọc thấy trắng.
2. Mở sector: ghi dấu `ERASED` lần nữa cùng các trường header và CRC, đọc lại, rồi ghi commit và đọc lại. Sector được mở lần lượt theo vòng, bỏ qua sector hỏng. Header có CRC và commit đúng là sector dữ liệu, bất kể dấu `ERASED`.
3. Append: ghi `seq`, record và CRC, đọc lại, rồi ghi commit và đọc lại.
4. Slot ghi dở là slot chết: ghi commit = 0 và bỏ qua. **`seq` đó dùng lại cho slot vật lý kế tiếp**, nên `seq` vẫn liên tục. Slot có commit đúng mà CRC sai là record hỏng, không phải slot chết: nó chiếm một `seq`.
5. Vì có slot chết, tìm record bằng `first_seq` của sector rồi tìm `seq` trong sector.
6. Trước khi xóa một sector, ghi **cả 64 byte** header về 0 và đọc lại. Vẫn đọc hợp lệ thì không xóa, trừ lần thử thứ ba. Chỉ tin sector đã xóa trong chính lần cấp điện này; dấu `ERASED` từ trước thì xóa lại.
7. Chỉ thu hồi sector cũ nhất, khi mọi record trong đó có `seq ≤ acked_seq` và không chứa record cuối (mục 5.2).
8. `maintain` giữ sẵn sector đã xóa, mỗi lần gọi xóa tối đa một sector. Hết chỗ thì `append` trả lỗi đầy và giữ nguyên dữ liệu.
9. ACK ghi nối tiếp trong meta. Hết sector thì ghi bản đầy đủ vào sector meta kế tiếp đã xóa sẵn. Không bao giờ xóa sector đang giữ bản hiện tại.

**Sector hỏng.** Chuẩn bị một sector thất bại 3 lần liên tiếp, trong khi chỗ khác vẫn đọc tốt, thì đưa vào danh sách hỏng trong meta trước khi bỏ qua nó. Lỗi bus, lỗi nguồn không được tính. Nhiều sector liên tiếp cùng lỗi là lỗi chip: bật flag bit 0, không thêm vào danh sách. Dưới 2 sector meta tốt, hoặc danh sách đủ 10, thì bật flag bit 0.

**Flag bit 0 không có nghĩa là không append được.** Lỗi đọc một record cũ không được làm `append` từ chối. Backend phải cho ứng dụng biết riêng lý do bật bit 0 và khả năng append.

### 5.4 Phục hồi và sàn `seq`

Ứng dụng kiểm tra JEDEC ID trước. Khi mở, `nor_ring`:

1. Đọc meta và header mọi sector log. Header hỏng thì tìm record hợp lệ trong sector đó.
2. Kiểm tra phiên bản, `device_id`, `journal_id`, số sector log, `record_bytes`. Có điểm không khớp thì báo lỗi, **không ghi, không xóa**, chờ kỹ thuật viên. Lỗi đọc thì thử lại sau, không coi là trống.
3. Đuôi là sector có `first_seq` lớn nhất. Xử lý mọi slot dở trong đó. Header dở ở sector ngay sau đuôi được ghi về 0; không về hẳn 0 thì phải xóa sector đó trước lần append kế tiếp.
4. Ghi lại commit của record cuối, của header đuôi và của bản meta mới nhất, rồi đọc lại 16 lần.
5. Tính `newest_seq = max(quét được, first_seq của đuôi − 1, high_water, acked_seq)`.
6. `acked_seq > 0` thì ghi lại một bản meta mới, vì bản cũ có thể hỏng về sau.

Mở nhật ký không bao giờ xóa sector log. Việc xóa lại sector sẵn thuộc `maintain`, hoặc `append` khi thật sự cần chỗ. Ứng dụng chỉ nên gọi `maintain` sau khi đã chạy ổn định một lúc, để khởi động lại liên tục không làm mòn một sector.

**Commit của record cuối không ổn định** (16 lần đọc có lần sai hoặc khác nhau, hoặc CRC đúng mà commit không đúng):

- Có `high_water` hợp lệ, và `seq` lớn hơn cả `high_water` lẫn `acked_seq`: record chưa từng được công bố. Đánh dấu slot chết, dùng lại `seq`.
- Ngược lại, hoặc không có `high_water`: giữ nguyên `seq` đã cấp, không cấp lại. Thân đúng CRC thì ghi lại thân và commit rồi kiểm 16 lần như trên; ổn định thì là record bình thường, không thì báo record đó không đọc được. **Slot có `seq` không lớn hơn `high_water` hoặc `acked_seq` không bao giờ bị giết.**
- Ngoại lệ khi không biết `seq` đã công bố chưa (không có `high_water`, `seq > acked_seq`): từ 2 bit đáng lẽ là 1 trong commit đã về 0 nghĩa là slot từng bắt đầu bị đánh dấu chết, nên làm nốt việc đó.

Ứng dụng phải nâng `high_water` lên `newest_seq` ngay sau khi mở, trước khi node công bố.

Backend phải cho ứng dụng biết kết quả này trước khi ứng dụng so record cuối (mục 5.2).

**Sau mỗi lần mở, slot trống đầu tiên ở đuôi không được dùng**: có thể mất điện lúc vừa bắt đầu ghi nó, đọc như trắng nhưng chưa ổn định. Lần `append` đầu tiên ghi commit của slot đó về 0 rồi dùng slot kế. Meta làm tương tự ở lần ACK đầu. Sector xóa sẵn kế tiếp luôn phải xóa lại trước khi dùng.

`high_water` là `newest_seq` gần nhất do ứng dụng giữ ngoài flash, ví dụ backup SRAM. Mốc bằng 0 kèm `journal_id` đúng vẫn là mốc hợp lệ: chưa công bố record nào. Mất hoặc hỏng thì coi là không có.

`high_water` phải được lưu **kèm `journal_id`** của nhật ký sinh ra nó, và chỉ dùng làm sàn khi `journal_id` khớp với nhật ký đang mở. Ứng dụng giữ nhiều mốc như vậy thì lấy mốc lớn nhất trong các mốc khớp. Ứng dụng biết `journal_id` từ lúc mở nhật ký, nên `on_committed` không cần truyền thêm.

Nếu `newest_seq` tính được lớn hơn số quét được, khoảng giữa là dữ liệu đã mất: đặt flag bit 3, ghi sự kiện, và append tiếp từ `newest_seq + 1`, trong một sector mới có `lost_through = newest_seq`. FETCH vào khoảng đó trả STORAGE_ERROR.

Log trống mà `high_water > 0`, hoặc meta có `acked_seq > 0`, có thể là flash bị thay hoặc đọc lỗi: record cuối không bao giờ bị thu hồi, nên log của một nhật ký đã có record không thể trống. Dừng append và chờ kỹ thuật viên xác nhận. Khi được xác nhận, giữ `journal_id` cũ, áp dụng sàn `seq` và mở ngay một sector với `first_seq = sàn + 1` để không phải xác nhận lại. Nếu flash trống tới mức không còn `journal_id` để so thì `high_water` với `journal_id` bất kỳ vẫn là dấu vết nhật ký cũ: vẫn dừng và chờ, không bỏ qua mốc đó để tạo nhật ký mới.

Nếu bản ghi ACK bền bị mất, `acked_seq` về mốc cũ hơn hoặc 0. **Không suy `acked_seq` từ `oldest_seq`.** Node chờ gateway gửi lại ACK và chưa thu hồi thêm sector nào cho tới lúc đó. Trong thời gian này, vùng đã thu hồi không phân biệt được với vùng bị mất, nên bit 3 có thể bật và FETCH vào vùng đó trả STORAGE_ERROR. Mất toàn bộ meta mà log còn thì vẫn mở được: `journal_id` và số sector lấy từ header.

Việc mở nhật ký không bao giờ tự tạo nhật ký. Chỉ tạo `journal_id` mới, bằng lệnh riêng của ứng dụng, khi flash trống và không còn dấu vết nhật ký cũ, hoặc khi kỹ thuật viên yêu cầu. Việc tạo ghi ý định vào meta trước khi xóa dữ liệu cũ, nên mất điện giữa chừng thì làm tiếp được. Bản ý định có `generation` lớn hơn mọi bản meta hợp lệ đang có, kể cả của thiết bị khác. Sector giữ bản meta mới nhất chỉ được xóa sau khi bản ý định đã đọc lại đúng.

Lệnh tạo bị từ chối khi nhật ký mở được mà còn record chưa ACK, khi flash thuộc thiết bị khác, không khớp cấu hình, lẫn nhật ký, có phiên bản định dạng lạ hoặc không hiểu được. Muốn hủy thì lệnh phải mang đúng `journal_id` cũ, hoặc giá trị quy ước `UINT64_MAX` khi không đọc được ID.

`nor_ring` có chế độ duyệt chỉ đọc, dùng được cả khi không mở được nhật ký. Chế độ này không bao giờ ghi hay xóa.

## 6. Hợp đồng gateway

### 6.1 Vòng đời một node

| Trạng thái | Việc làm |
|---|---|
| DISCOVER | Đọc STATUS, kiểm tra magic, version, schema, `record_bytes`, định danh |
| STORAGE_FAULT | `journal_id = 0`: chỉ cảnh báo lỗi lưu trữ. Không gửi COMMAND, không tạo cursor, không coi là nhật ký mới hay mất dữ liệu. Tiếp tục đọc STATUS |
| UNBOUND | `device_id` khác cấu hình: cảnh báo, không gửi COMMAND, chờ người vận hành gắn lại |
| IDLE | Đọc FAST_STATUS định kỳ |
| WAIT_RESULT | Đã gửi COMMAND, chờ đọc RESULT |
| COMMIT | Kiểm tra và ghi DB |
| ACK_PENDING | `cursor > acked_seq`, cần gửi ACK |
| BLOCKED | Có khoảng thiếu chưa duyệt |
| INCOMPATIBLE | Sai magic, version, schema, `record_bytes`: cảnh báo, không gửi COMMAND |
| HALTED | Đã dừng theo mục 6.5: không gửi COMMAND, vẫn đọc STATUS và FAST_STATUS |
| STORE_FAULT | Store của gateway lỗi: không FETCH, không ACK, vẫn đọc FAST_STATUS |
| OFFLINE | Thử lại theo lịch riêng |

ACK_PENDING và BLOCKED là cờ, đi kèm trạng thái khác, vì node có khoảng thiếu vẫn được tải phần sau.

Đọc STATUS đầy đủ khi khởi động, online lại, cookie đổi, `newest_seq` lùi, flags đổi, và ít nhất mỗi 30 giây.

### 6.2 Đọc RESULT

1. Gửi COMMAND, rồi phục vụ node khác. Chỉ quay lại sau `result_delay_ms`, mặc định 10 ms.
2. Lần đầu đọc cả header và payload.
3. Nếu BUSY, các lần sau chỉ đọc header 24 word, cách nhau tối thiểu 20 ms. Khi xong mới đọc đầy đủ.
4. Token khác thì bỏ kết quả. Có thể gửi lại nguyên COMMAND cùng token.
5. Quá 2 giây cho một lệnh thì giữ cursor và backoff 1, 2, rồi 5 giây. Node đang BUSY thì giữ token và đọc lại header, không gửi lệnh mới.
6. Lệnh đã có kết quả mà muốn làm lại thì phải dùng `request_id` mới. Gửi lại token cũ chỉ nhận lại RESULT cũ.
7. RTU không có số giao dịch, nên trả lời trễ có thể lọt. Echo của COMMAND chỉ là gợi ý; chỉ RESULT đúng token mới chứng minh lệnh được nhận. Kết luận `device_id` khác, `journal_id` đổi, hoặc node lùi mốc cần hai lần đọc STATUS cách nhau ít nhất 1 giây.
8. 3 lệnh hoặc 3 lần đọc lại STATUS liên tiếp không có tiến triển thì backoff 1, 2, rồi 5 giây và báo sự kiện.

### 6.3 Kiểm tra và commit

1. Kiểm tra token, định danh, mã, số lượng, `first_seq`, độ dài. Bộ giải mã RESULT chỉ kiểm tra độ dài và số lượng record; đối chiếu với lệnh đã gửi và với bảng mục 4.5 là việc của master.
2. Gọi hook `validate_record` của profile cho từng record. Record sai CRC32 thì không commit, đọc lại tối đa 3 lần, cách nhau tối thiểu 10 giây, rồi mở khoảng thiếu tại đúng `seq` đó và lưu bền bản thô kèm theo. Dùng chung bộ đếm với STORAGE_ERROR.
3. Trong một transaction: ghi record, tính lại cursor liên tục, lưu cursor.
4. Trùng khóa và giống nội dung: bỏ qua. Trùng khóa nhưng khác nội dung: dừng node, báo `CONFLICT`, không ACK.
5. Commit không rõ kết quả: đọc lại cursor từ DB rồi mới tiếp tục.

SQLite dùng WAL và `synchronous=FULL`. `seq`, `device_id`, `journal_id` lưu bằng BLOB 8 byte big-endian.

### 6.4 Khoảng thiếu

STORAGE_ERROR cho lệnh có ACK mà `acked_seq < ack_through` là lỗi ghi ACK. Gateway thử lại sau, cảnh báo lỗi lưu trữ và **không mở khoảng thiếu**.

Gateway giữ hai mốc: `cursor` để ACK, và `through` để tải tiếp. Mọi `seq ≤ through` đều là record đã lưu, khoảng thiếu đang mở, hoặc khoảng đã duyệt bỏ. `cursor` đứng ngay trước khoảng đang mở thấp nhất; không có khoảng nào thì bằng `through`.

Các trường hợp GAP hoặc STORAGE_ERROR còn lại:

1. Ghi một dòng `open_gap(from, to, reason)`. `to = first_seq - 1` nếu node có báo record kế tiếp, ngược lại `to` là `newest_seq` đã biết **trước khi gửi lệnh đó**.
2. Cảnh báo người vận hành.
3. Tiếp tục tải từ `to + 1` trở đi và lưu vào DB, để nghiệp vụ không bị dừng. **Cursor và ACK vẫn đứng trước khoảng thiếu.**
4. Khoảng đang mở được đọc lại khi node online lại, khi cờ lỗi lưu trữ tắt, và mỗi 1 giờ. Đọc được record nào thì lấp record đó.
5. Người vận hành gọi `easy_sync_master_resolve_gap(from, to, force, reason, operator)`. Gateway đọc lại khoảng đó lần cuối (chỗ không đọc được phải thử đủ 4 lần), chỉ duyệt bỏ phần vẫn không đọc được, tính lại cursor, rồi ACK. Node offline hoặc đang có cờ lỗi lưu trữ thì từ chối, trừ khi người vận hành chọn ép buộc; việc ép buộc được lưu lại.

Record đến sau khi khoảng của nó đã duyệt bỏ vẫn được lưu, đánh dấu đến muộn, và báo sự kiện.

STORAGE_ERROR được thử lại ít nhất 3 lần, cách nhau tối thiểu 10 giây, trước khi mở khoảng thiếu. Khi STATUS có flag bit 0 thì thử lại và cảnh báo tối đa 10 phút; quá hạn mà `first_seq` khác 0 thì mở khoảng thiếu, `first_seq = 0` thì **không mở**, chỉ cảnh báo.

### 6.5 Bất nhất

- `through > newest_seq` trong cùng `journal_id`: dừng node, cảnh báo, chờ đối soát. Xét `through` chứ không chỉ `cursor`, vì record sau khoảng thiếu cũng đã lưu.
- **Kiểm tra record neo:** mỗi khi kết nối lại mà gateway có record mới hơn `acked_seq`, đọc lại record lớn nhất đã lưu, không kèm ACK, và so nội dung. Không đọc được thì thử tối đa 3 record khác có `seq > acked_seq`; vẫn không được thì báo sự kiện rồi tiếp tục. Việc này phát hiện `seq` bị cấp lại trong lúc gateway không theo dõi.
- **Dừng node** (CONFLICT hoặc node lùi mốc) được lưu bền theo `journal_id`. `easy_sync_master_clear_halt(reason, operator)` nghĩa là kiểm tra lại, còn xung đột thì dừng lại. Không có cách bỏ qua xung đột.
- Xung đột thật được xử lý ở node: xuất nhật ký, rồi kỹ thuật viên tạo `journal_id` mới.
- `acked_seq > through`: DB của gateway có thể vừa khôi phục từ bản cũ. Báo sự kiện, tải phần node còn giữ; phần đã thu hồi thành khoảng thiếu.
- `journal_id` mới và khác 0: cursor bắt đầu từ 0. Nếu nhật ký cũ còn phần chưa tải thì cảnh báo mất dữ liệu. Gateway lưu bền `newest_seq` từng thấy của mỗi nhật ký để biết điều này sau khi khởi động lại.
- Hai địa chỉ trả cùng `device_id`: cảnh báo cấu hình.

## 7. Lập lịch và sức khỏe bus

Mỗi bus có một worker, mỗi thời điểm một giao dịch. Hai bus chạy song song. Ghi DB không được giữ cổng serial.

Thứ tự ưu tiên: lệnh của ứng dụng → việc đọc định kỳ của ứng dụng → FAST_STATUS → STATUS → đồng bộ. Mỗi bus luôn dành **ít nhất một lô đồng bộ mỗi giây** khi có dữ liệu tồn. Đồng bộ xoay vòng, một lô mỗi node.

| Mức node | Điều kiện mặc định |
|---|---|
| ONLINE | 2 phản hồi hợp lệ liên tiếp |
| DEGRADED | Trên 2% giao dịch lỗi trong 5 phút, tối thiểu 100 mẫu |
| OFFLINE | 3 lần liên tiếp không có phản hồi hợp lệ |

- Node offline được thử lại sau 1, 2, rồi tối đa 5 giây. Mỗi vòng bus thử tối đa một node offline.
- Exception Modbus là phản hồi hợp lệ về mặt kết nối.
- Mức bus: `BUS_OK`, `BUS_PARTIAL` khi có node offline, `BUS_DOWN` khi mọi node offline.
- Mỗi node có bộ đếm: giao dịch, timeout, lỗi CRC, exception, gửi lại, RTT trung bình và lớn nhất, lần phản hồi cuối, số record tồn, tuổi record tồn cũ nhất.
- Lõi phát sự kiện khi trạng thái đổi. Lõi không gửi cảnh báo ra ngoài.

## 8. Tầng vật lý tham chiếu

- 2 bus, mỗi bus 16 node, 38400 baud, 8E1. Tốc độ cấu hình được.
- Khoảng nghỉ giữa frame tối thiểu 1,75 ms khi baud trên 19200.
- Timeout chờ byte đầu 100 ms.

| Giao dịch ở 38400 | Thời gian tính toán |
|---|---:|
| FAST_STATUS | 17 ms |
| RESULT chỉ header | 26 ms |
| COMMAND | 27 ms |
| RESULT 4 record × 48 byte | 81 ms |
| Một lô đầy đủ | 108 ms |

Số liệu gồm hai khoảng nghỉ và 5 ms xử lý ở node, không gồm lỗi và chờ BUSY.

## 9. Adapter nanoMODBUS

1. Chỉ đưa vào thư viện **frame hoàn chỉnh**, đã tách theo khoảng nghỉ và có địa chỉ của mình hoặc 0. Không đưa luồng byte chung của bus.
2. `unit_id = 0` trong callback là broadcast: áp dụng mục 4.4.
3. nanoMODBUS mặc định không gửi được exception 0x06. Sửa một dòng trong `nanomodbus.h`, giữ bản sửa trên fork riêng của công ty:

```c
#define nmbs_error_is_exception(e) (((e) > 0 && (e) < 5) || (e) == 6)
```

4. Dự án sử dụng cung cấp nanoMODBUS; `easy_sync` không chứa bản sao và không có submodule lồng nhau. Commit gốc đã thử trên PC: `773e77f`.
5. Không đăng ký callback ghi một thanh ghi, để function 0x06 trả exception 0x01.

## 10. Kiểm thử bắt buộc

| Nhóm | Nội dung |
|---|---|
| Codec | Mọi frame trong `easy_sync_vectors_v0.4.json`, hai chiều; payload lẻ; 125 word; buffer ngắn |
| Quy tắc trả lời | Từng dòng của mục 4.4 |
| Đồng bộ | Mất, lặp, trễ, hỏng frame; token cũ; mất ACK cuối; gateway reboot ở mọi bước |
| `nor_ring` | Cắt điện tại **từng** thao tác program và erase, kể cả khi đang phục hồi; log quay vòng; đầy; slot chết; mất đuôi; đọc được ảnh flash mẫu `nor_ring_v1_record48.hex` |
| Khoảng thiếu | Record hỏng giữa log, vẫn tải phần sau, ACK đứng yên, duyệt xong thì chạy tiếp |
| Lập lịch | 2 bus × 16 node; một node offline; một node BUSY lâu; tất cả tồn dữ liệu; đồng bộ không bị bỏ đói |
| Fuzz | `write_regs`, `read_regs` và giải mã với dữ liệu ngẫu nhiên, chạy ASan và UBSan |

Điều kiện đạt chung: record ở gateway khớp 100% record đã append thành công, không trùng, không có `seq` nào mang hai nội dung.
