# Thiết kế S4A: `adapters/nor_ring`, chỉ trên PC

**Trạng thái: đã duyệt kèm 9 bổ sung, 26/12/2026.** Bản này đã gộp các bổ sung đó. Tiến độ ở mục 13. Dùng với SPEC v0.4, wire 0x0004 (không đổi wire).

Phạm vi: nhật ký trên SPI NOR, cài đặt `easy_sync_store_t`, chạy với NOR mô phỏng.
Để S4B: nối driver thật, đo thời gian, thử cắt điện trên board.

| Từ | Nghĩa |
|---|---|
| Đuôi | Sector log đang được ghi tiếp |
| Sector sẵn | Đã xóa xong, đã kiểm tra trắng, có dấu `ERASED` |
| Sector bẩn | Không chứa dữ liệu cần giữ và chưa sẵn; phải xóa trước khi dùng |
| Củng cố | Program lại đúng giá trị cũ để bit chưa ổn định về hẳn 0 |
| Giết slot | Program commit về `0x00000000`. Slot là **chết** khi không còn bit nào mà commit đúng để ở 1 còn đọc ra 1 |

## 1. Giao diện flash và cấu hình

```c
typedef enum { EASY_SYNC_NOR_OK = 0, EASY_SYNC_NOR_IO, EASY_SYNC_NOR_TIMEOUT } easy_sync_nor_err_t;

typedef struct {
    int (*read)(void *ctx, uint32_t addr, uint8_t *out, uint32_t bytes);
    int (*program)(void *ctx, uint32_t addr, const uint8_t *in, uint32_t bytes); /* trong một trang 256 byte */
    int (*erase)(void *ctx, uint32_t addr);                                      /* một sector */
} easy_sync_nor_flash_t;

typedef struct {
    const easy_sync_nor_flash_t *flash;
    void *flash_ctx;
    uint64_t device_id;
    uint8_t  record_bytes;        /* 1..202 */
    uint32_t sector_bytes;        /* lũy thừa của 2, ít nhất 4 slot; thật là 4096 */
    uint16_t meta_first, meta_sectors;   /* ít nhất 2, khuyến nghị 4 */
    uint16_t log_first,  log_sectors;    /* ít nhất 4 */
    uint16_t ready_sectors;       /* số sector sẵn cần giữ, mặc định 1 */
    uint32_t nearly_full_records; /* ngưỡng flag bit 1 */
} easy_sync_nor_ring_config_t;
```

Bên gọi phải bảo đảm:

- `program` và `erase` chỉ trả về khi flash đã xong hoặc quá hạn. Có timeout, không chờ vô hạn.
- **`read` phải chờ flash hết bận.** MCU có thể reset trong khi flash còn đang ghi hoặc xóa.
- JEDEC ID đã được kiểm tra trước khi mở. `nor_ring` không biết loại chip.
- Muốn gửi heartbeat trong lúc mở nhật ký thì làm bên trong các hàm này.

`nor_ring` chỉ truy cập hai vùng meta và log trong cấu hình. Hai vùng chồng nhau thì từ chối cấu hình. Checkpoint và nhật ký sự kiện nằm ngoài, nó không biết tới.

### Hàm riêng của `nor_ring`

| Hàm | Việc | Xóa sector |
|---|---|---|
| `open(marks, count)` | Mở nhật ký. `marks` là các cặp `{journal_id, seq}`: `high_water`, `base_seq`. Mốc có `seq = 0` vẫn hợp lệ: nhật ký đó chưa từng công bố record nào | Tối đa 1, chỉ sector meta kế tiếp, chỉ khi mở được (3.6) |
| `create_begin(journal_id, floor, destroy)`, `create_step()` | Tạo nhật ký, từng bước. `destroy` là quyền hủy (3.7) | Tối đa 1 mỗi bước |
| `confirm_loss()` | Xác nhận mất dữ liệu, giữ `journal_id`, sàn lấy từ lần `open` vừa rồi | Tối đa 1 |
| `info(out)` | Chỉ đọc RAM: kết quả mở, `journal_id` tìm thấy, trạng thái record cuối (mục 3.6), lý do bật bit 0 và `append_ok` (mục 4) | Không |
| `stats(out)` | Chỉ đọc RAM: số record đang lưu, chưa ACK, còn trống, số sector hỏng, số lần `append` phải tự xóa sector từ khi mở | Không |
| `export_begin`, `export_next` | Duyệt chỉ đọc (mục 5.1). Nhận riêng hàm `read`, không có `program` và `erase` để gọi | Không |

Sáu hàm còn lại theo `easy_sync_store_t`. Mọi hàm trừ `info`, `stats` và `get_status` chạy trong một worker.

## 2. Định dạng byte

Số nguyên là **little-endian**, mã hóa từng trường, không ép struct. CRC32 như SPEC. Commit = `0xA5C35A3C`.

### Slot record

`record_bytes` từ 1 tới 202. Cỡ slot **S** là lũy thừa của 2 nhỏ nhất chứa đủ `record_bytes + 16`, tối thiểu 64. Slot không bao giờ vượt trang 256 byte. Sector phải chứa ít nhất 4 slot.

| `record_bytes` | S | Record mỗi sector 4 KB |
|---|---:|---:|
| 1–48 | 64 | 63 |
| 49–112 | 128 | 31 |
| 113–202 | 256 | 15 |

| Byte | Trường |
|---:|---|
| 0 | `seq` u64 |
| 8 | record, rồi byte 0 cho tới CRC |
| S − 8 | CRC32 |
| S − 4 | commit |

**CRC tính trên `device_id`, `journal_id`, rồi tới byte 0 đến S − 9.** Hai ID không ghi vào slot. Nhờ vậy, một slot tự chứng minh nó thuộc nhật ký nào, kể cả khi header sector hỏng. (Mục 11, điểm 2.)

Với 48 byte: CRC ở 56, commit ở 60, giống hệt bản đầu của S4A. Đã so ảnh flash của hai bản sau 14.106 thao tác, giống nhau từng byte.

### Header sector log (64 byte đầu của slot đầu)

Header và bản ghi meta **luôn dài 64 byte**, không theo cỡ slot. Nhờ vậy, cấu hình `record_bytes` khác vẫn đọc được chúng và báo đúng `GEOMETRY`. Phần còn lại của slot đầu để trắng.

| Byte | Trường |
|---:|---|
| 0 | dấu `ERASED` = `0x45524153`, không nằm trong CRC |
| 4 | phiên bản định dạng u8 = 1 |
| 5 | log2 của `sector_bytes`, u8 |
| 6 | `record_bytes` u8 |
| 7 | 0 |
| 8 | `device_id` u64 |
| 16 | `journal_id` u64 |
| 24 | `first_seq` u64 |
| 32 | `lost_through` u64: `seq` cuối của khoảng mất gần nhất, 0 nếu chưa từng mất |
| 40 | `log_first` u16, `log_sectors` u16 |
| 44 | `lost_count` u64: tổng số `seq` đã mất từ khi tạo nhật ký, dùng để đếm record mà không quét |
| 52 | 0, dự trữ |
| 56 | CRC32 của byte 4–55 |
| 60 | commit |

`lost_through` được chép sang mỗi sector mới. Nhờ vậy flag bit 3 đúng sau khởi động lại mà không phải quét cả log.

### Bản ghi meta (64 byte)

Slot đầu mỗi sector meta chỉ chứa dấu `ERASED`. Còn 63 bản ghi mỗi sector. **Mỗi bản ghi đầy đủ thông tin**, nên chỉ cần một bản hợp lệ là đủ.

| Byte | Trường |
|---:|---|
| 0 | `generation` u32, tăng 1 mỗi bản |
| 4 | phiên bản u8, log2 `sector_bytes` u8, `record_bytes` u8, trạng thái u8 (1 = đang tạo, 2 = đang dùng) |
| 8 | `device_id` u64 |
| 16 | `journal_id` u64 |
| 24 | `acked_seq` u64; khi đang tạo thì là sàn `seq` |
| 32 | `log_first` u16, `log_sectors` u16 |
| 36 | 10 × u16: sector hỏng của cả log lẫn meta, theo số sector của chip; `0xFFFF` là ô trống |
| 56 | CRC32 của byte 0–55 |
| 60 | commit |

Bản hợp lệ có `generation` lớn nhất là bản đang dùng.

**Phiên bản định dạng** nằm ở byte 4 của cả header lẫn meta. Vị trí của phiên bản, CRC (byte 56) và commit (byte 60) giữ nguyên ở mọi phiên bản sau này, để bản cũ nhận ra được. CRC đúng mà phiên bản lạ: `open` trả `VERSION`, không ghi, không xóa.

### Chuyển sector meta

1. Sector meta kế tiếp đã được xóa và đánh dấu từ trước.
2. Sector hiện tại hết chỗ: ghi bản đầy đủ, `generation + 1`, vào sector kế tiếp. Ghi thân, đọc lại, commit, đọc lại.
3. Từ lúc đó sector mới là hiện tại. Sector cũ giữ nguyên.
4. Chỉ xóa sector **kế tiếp** của sector hiện tại, và chỉ khi sector hiện tại đã có bản được đọc lại đúng trong phiên này.

| Mất điện khi | Còn lại |
|---|---|
| Đang xóa sector kế tiếp | Bản hiện tại nằm ở sector khác, không bị chạm |
| Đang ghi thân hoặc commit bản mới | Bản cũ ở sector cũ. Nếu commit đã đủ thì bản mới; cả hai đều đúng |
| Sau commit | Bản mới, cộng bản cũ |

Với 4 sector, ngoài sector hiện tại và sector sẵn còn hai sector cũ làm dự phòng.

## 3. Trình tự thao tác

Ký hiệu: **P** = program, **E** = erase, **R** = đọc lại và so. Cột phải là trạng thái sau khi mở lại.

### 3.1 `append`

Không ghi gì nếu chưa mở, đang khóa vì UNSURE, hoặc `newest_seq` đã là `UINT64_MAX`.

| # | Thao tác | Mất điện ở bước này |
|---|---|---|
| 0 | Lần đầu sau khi mở: giết slot trống bị nghi ngờ (3.6) | Slot kế tiếp thành slot bị nghi ngờ |
| 1 | Đuôi hết chỗ thì mở sector (3.2) | Xem 3.2 |
| 2 | P thân slot: `seq`, record, CRC | Commit còn trắng nên không phải record. Bị giết khi mở lại |
| 3 | R thân. Sai: giết slot, trả IO. Lần gọi sau dùng slot kế với cùng `seq` | Như bước 2 |
| 4 | P commit | Đọc đúng ít nhất một lần thì củng cố và coi là record. Không thì giết |
| 5 | R cả slot | Record tồn tại |
| 6 | Tăng `newest_seq` trong RAM, trả OK | Record tồn tại |

- Lỗi ở bước 2–3: chưa hề ghi commit, nên trả IO là chắc chắn không có record. Giết không được cũng vẫn bỏ slot đó.
- Lỗi ở bước 4–5: program lại commit một lần và đọc lại. Vẫn không đúng thì trả **UNSURE** và khóa append tới khi mở lại.
- Bốn slot liên tiếp ghi lỗi: bỏ phần còn lại của sector, lần sau mở sector mới.

### 3.2 Mở sector log

Sector kế tiếp là sector vật lý ngay sau đuôi, bỏ qua sector trong danh sách hỏng.

| # | Thao tác | Mất điện ở bước này |
|---|---|---|
| 1 | Nếu chưa sẵn: chuẩn bị sector (3.3). Không được thu hồi thì trả FULL | Xem 3.3 |
| 2 | P header byte 0–59, gồm cả dấu `ERASED` | Header hỏng, không có record: sector bẩn |
| 3 | R, P commit | Đọc đúng ít nhất một lần thì củng cố, thành đuôi trống. Không thì sector bẩn |
| 4 | R header | Đuôi trống. `newest_seq` vẫn ≥ `first_seq − 1` |

**Header có CRC và commit đúng là sector dữ liệu, bất kể dấu `ERASED`.** Dấu này chỉ có nghĩa với sector chưa mở. Nó được ghi lại cùng header để không còn bit chưa ổn định.

**Header dở phía sau đuôi.** Đuôi có thể bị bỏ khi còn slot trống (4 slot lỗi liên tiếp). Mất điện lúc ghi commit của header kế tiếp thì lần mở sau có thể quay lại ghi vào đuôi cũ. Nếu để yên, header dở về sau đọc đúng lại, mang cùng `first_seq` với record vừa ghi, và làm khuất các record đó. Vì vậy, khi mở:

1. Xem sector ngay sau đuôi. Header không trắng, và không hợp lệ hoặc có `first_seq` lớn hơn mọi record trong log, là header dở: ghi 0 cả 64 byte, đọc lại 16 lần.
2. Không về hẳn 0 thì lần `append` kế tiếp phải xóa sector đó trước khi ghi vào đuôi.

Nếu `newest_seq` lấy từ sàn và cao hơn số quét được, lần append đầu luôn mở **sector mới** với `lost_through = first_seq − 1`. Phần còn trống của đuôi cũ bị bỏ, tối đa 62 slot cho mỗi lần mất dữ liệu.

### 3.3 Chuẩn bị một sector (thu hồi hoặc sector bẩn)

| # | Thao tác | Mất điện ở bước này |
|---|---|---|
| 1 | Kiểm tra điều kiện thu hồi (mục 4) | |
| 2 | P **cả 64 byte** header về 0 | Header còn nguyên: vẫn là sector cũ nhất. Header hỏng: đã ACK hết nên là sector bẩn |
| 3 | R header. Vẫn đọc hợp lệ cả 3 lần thì **không xóa**, tính một lần lỗi. Lần thử thứ ba thì vẫn xóa: chỉ xóa mới chữa được bit không ổn định, và mọi record ở đó đã ACK | Sector bẩn |
| 4 | E sector | Không có dấu `ERASED`: sector bẩn, xóa lại |
| 5 | R toàn sector là `0xFF` | Như trên |
| 6 | P dấu `ERASED`, R | Dấu đúng: sector sẵn. Dấu sai: sector bẩn |

Ghi 0 cả header, không chỉ commit: khi xóa dở, muốn header cũ "sống lại" thì toàn bộ 64 byte phải tình cờ đúng lại, gồm cả CRC.

Sector trắng nhưng không có dấu vẫn bị coi là bẩn, vì xóa dở có thể đọc giống trắng.

**Chỉ tin sector sẵn do chính lần cấp điện này xóa.** Dấu `ERASED` từ lần trước cũng có thể là dấu ghi dở hoặc nằm trên sector xóa dở. Sau mỗi lần khởi động, sector log sẵn và sector meta kế tiếp đều được xóa lại một lần, khi `maintain` chạy hoặc khi cần tới.

Với sector meta, trước bước 2 còn giết mọi bản ghi có thân đúng mà không hợp lệ, kể cả bản đang đọc ra "chết". Nếu không, xóa dở có thể làm một bản mới hơn sống lại trong các ô không giữ được dữ liệu.

### 3.4 `persist_ack`

- `seq ≤ acked_seq`: trả OK, không ghi. Ngoại lệ: dấu ACK chưa được ghi lại từ lúc mở (3.6) thì ghi trước rồi mới trả OK. `seq > newest_seq`: từ chối, không ghi.

| # | Thao tác | Mất điện ở bước này |
|---|---|---|
| 1 | Sector meta hết chỗ: chuyển sang sector kế tiếp. Chưa sẵn thì xóa ngay tại đây | Bản cũ còn hiệu lực |
| 2 | P thân, R | Mốc ACK cũ |
| 3 | P commit, R | Mốc cũ hoặc mới. Cả hai đều do gateway gửi thật |
| 4 | Tăng `acked_seq` trong RAM, trả OK | Mốc mới |

Lỗi: trả IO, bật flag bit 0 tới khi ghi được. Mốc cũ vẫn dùng.

### 3.5 `maintain`

Mỗi lần gọi làm **nhiều nhất một** việc sau, theo thứ tự. Vì vậy có tối đa một lần xóa:

1. Đọc lại chỗ vừa gặp lỗi phần cứng (nếu có). Dấu ACK chưa ghi lại được lúc mở thì ghi.
2. Sector meta kế tiếp chưa sẵn: chuẩn bị nó.
3. Số sector log sẵn ít hơn `ready_sectors`: chuẩn bị sector kế tiếp, nếu được phép thu hồi.
4. Không có gì để làm: trả OK, không ghi.

Khi đang khóa vì UNSURE, `maintain` trả lỗi và không làm gì.

### 3.6 `open`

1. Đọc mọi slot meta. Chọn bản hợp lệ mới nhất, củng cố commit của nó.
2. Đọc header mọi sector log. Header hỏng thì quét slot trong sector đó (mục 6).
3. Kiểm tra thiết bị, hình học, `journal_id` (mục 5). **Có điểm không khớp thì dừng, không program gì.** Vì vậy bước củng cố ở (1) thực hiện sau bước này.
4. Tìm đuôi và sector cũ nhất.
5. Quét slot ở đuôi: củng cố record cuối và commit của header; giết mọi slot dở.
6. Đọc lại các chỗ vừa ghi.
7. `newest_seq = max(quét được, first_seq của đuôi − 1, mốc có journal_id khớp, acked_seq)`.
8. `acked_seq > 0`: ghi một bản meta mới. Bản đang dùng có thể là bản từng bị giết dở, đọc đúng lúc này rồi hỏng về sau. Ghi mới thì mọi việc dựa vào ACK (thu hồi, trả OK cho gateway) đều dựa trên bản chắc chắn. Sector meta hết chỗ thì xóa sector kế tiếp ngay tại đây: khoảng 31 lần khởi động một lần, vì mỗi lần mở dùng hai chỗ (một chỗ bị nghi ngờ, một bản ghi mới). Ghi lỗi thì vẫn mở, `persist_ack` hoặc `maintain` làm lại.
9. Công bố trạng thái.

**Không công bố gì trước khi các bước trên xong.** Mất điện trong lúc mở, kể cả nhiều lần, chỉ dẫn tới làm lại từ đầu: củng cố và giết đều chạy lại được.

Slot không hợp lệ được đọc lại tới khi ba lần liên tiếp giống nhau, tối đa 8 lần. Phân loại slot ở đuôi:

| Đọc được | Xử lý |
|---|---|
| Hợp lệ ở ít nhất một lần | Là record. Nếu là record cuối thì kiểm tra độ ổn định như dưới |
| Commit đúng, CRC sai ở mọi lần | Record hỏng, **không phải slot chết**: vẫn chiếm một `seq` |
| CRC đúng, commit không đúng | Có thể là commit dở, có thể là commit đã công bố rồi mất ổn định. Xử lý như commit chưa ổn định |
| CRC sai, commit không đúng, có byte khác `0xFF` | Slot dở: giết. Giết không được thì nhớ là slot không tin được |
| Slot chết | Nếu thân vẫn đúng CRC thì giết lại: lần giết trước có thể bị cắt |
| Toàn `0xFF` | Trống. Slot trống đầu tiên xem dưới đây |

**Commit chưa ổn định.** Sau khi ghi lại commit của record cuối, đọc lại **16 lần**. Có lần nào sai hoặc khác nhau thì commit chưa ổn định:

| Điều kiện | Xử lý | Ứng dụng thấy |
|---|---|---|
| Có mốc hợp lệ (đúng `journal_id`), và `seq` lớn hơn mọi mốc và lớn hơn `acked_seq` | Chưa từng được công bố: giết slot, dùng lại `seq` | `discarded_seq = seq`; `newest_seq` như trước lượt đó |
| Ngược lại, hoặc không có mốc | Giữ `seq` đã cấp, không cấp lại | `last_state = UNREADABLE`; `read` record đó luôn trả BAD tới lần mở sau |

- `info` có hai trường này ngay khi `open` trả về, trước khi ứng dụng so `sale_no`. `last_state` là `NONE`, `OK` hoặc `UNREADABLE`, lấy từ việc đọc thật record có `seq = newest_seq`.
- **Phải giữ `seq` mà slot đọc không hợp lệ:** ghi lại đúng thân đã đọc đúng CRC, rồi ghi commit, rồi đọc 16 lần như trên. Lượt append dở được hoàn tất và dữ liệu được cứu. Nhờ thân đã ổn định, mọi lần mở sau đều thấy cùng một số. Nếu từ 2 bit commit trở lên, đáng lẽ là 1, đã nằm ở 0 thì slot đó từng bắt đầu bị giết, tức là chưa công bố: giết nốt (chỉ khi không có mốc nói ngược lại). Một bit thì coi là hỏng, giữ số.
- Trong 16 lần đọc: commit sai một lần là chưa ổn định. Thân sai dưới 3 lần, commit vẫn đúng, là nhiễu trên đường truyền, vì thân đã được kiểm tra trước khi bắt đầu ghi commit.
- Giết xong cũng đọc lại 16 lần. Chưa chết hẳn thì không dùng lại `seq`.
- **Ứng dụng phải nâng `high_water` lên `newest_seq` ngay sau khi mở**, trước khi cho node công bố. Nếu không, lần mở sau có thể coi record đó là chưa công bố.
- **Header của đuôi:** củng cố và đọc 16 lần. Không ổn định mà sector chưa có gì: ghi 0 header, sector thành bẩn, đuôi lùi về sector trước. Header không về 0 được thì không ghi gì thêm vào sector đó, lần append sau xóa nó. Đã có record thì để nguyên, vì record tự chứng minh được (mục 6).
- **Bản meta mới nhất:** củng cố và đọc 16 lần. Ổn định hay không cũng ghi lại một bản mới (bước 8).

**Bảng quyết định cho slot ở đuôi có thân và CRC đúng, commit sai.** `P` = max(mốc khớp `journal_id`, `acked_seq`). Slot có `seq` không lớn hơn record đã thấy trước nó trong đuôi là bản thừa: giết.

| Commit đọc 16 lần | `seq ≤ P`: đã công bố | Không có mốc, `seq > acked_seq`: không biết | Có mốc, `seq > P`: chưa công bố |
|---|---|---|---|
| Mọi bit 1 của commit còn nguyên (chưa ghi, hoặc ghi dở) | **Cứu**: ghi lại thân và commit, kiểm 16 lần | **Cứu** | Giết, dùng lại `seq` |
| Đúng 1 bit đã rơi về 0 (ô hỏng) | Giữ `seq`, báo không đọc được, không giết | Giữ `seq`, báo không đọc được | Giết, dùng lại `seq` |
| Từ 2 bit rơi về 0, chưa chết hẳn (việc giết bị cắt) | Giữ `seq`, báo không đọc được, không giết | Giết nốt, dùng lại `seq` | Giết nốt, dùng lại `seq` |
| Chết hẳn | Giữ `seq` nhờ sàn `P` | Dùng lại `seq` | Dùng lại `seq` |

- Cứu mà 16 lần đọc vẫn không ổn định: giữ `seq`, báo không đọc được.
- Giết mà không về hẳn 0: giữ `seq`, báo không đọc được.
- Cột giữa, dòng 3: chỉ slot chưa công bố mới từng bị giết, nên giết nốt là an toàn.

**Slot trống đầu tiên sau mỗi lần mở bị nghi ngờ:** có thể mất điện đúng lúc vừa bắt đầu ghi nó, đọc vẫn ra `0xFF` nhưng bit chưa ổn định. Lần `append` đầu tiên sau khi mở sẽ giết slot này rồi ghi vào slot kế. Làm lúc `append`, không làm lúc mở, để reset liên tục không ăn hết log. Meta làm tương tự ở lần ACK đầu.

Sector sẵn kế tiếp luôn bị nghi ngờ, vì sau nhiều lần cắt điện cả hai chỗ đều có thể dở dang (3.3).

### 3.7 Tạo nhật ký

| # | Thao tác | Mất điện ở bước này |
|---|---|---|
| 1 | Xóa một sector meta, ghi bản "đang tạo" với `journal_id` mới và sàn | Chưa có bản hợp lệ: trạng thái cũ hoặc `UNKNOWN_DATA`, ứng dụng phải gọi lại |
| 2 | Xóa các sector meta còn lại | `CREATING` |
| 3 | Đọc từng sector log, sector nào khác trắng thì xóa | `CREATING` |
| 4 | Nếu sàn > 0: mở sector đầu với `first_seq = sàn + 1`, `lost_through = sàn` | `CREATING` |
| 5 | Ghi bản "đang dùng", `acked_seq = 0` | `CREATING` hoặc mở được |

- `CREATING` thì gọi `create_begin` với cùng `journal_id` và sàn để làm tiếp. `info` trả hai giá trị này.
- **`generation` của bản "đang tạo" lớn hơn mọi bản meta hợp lệ đang có**, kể cả của thiết bị khác và kể cả bản có thân đúng mà commit sai.
- **Bước 1 không bao giờ xóa sector đang giữ bản meta mới nhất**, dù bản đó của ai. Sector ấy chỉ bị xóa ở bước 2, sau khi bản "đang tạo" đã đọc lại đúng.
- **Làm tiếp việc tạo dở luôn bắt đầu lại từ bước 1** với một bản "đang tạo" mới. Bản cũ có thể chỉ tình cờ đọc đúng rồi hỏng sau khi meta khác đã bị xóa.
- Có sector không xóa được: log thì đưa vào danh sách hỏng sau 3 lần; meta thì `create` thất bại, vì bản cũ trong đó có thể bị đọc nhầm sau này.
- **Bản "đang tạo" chỉ được tin khi log chưa có record nào của nhật ký đó.** Nếu bản "đang dùng" hỏng trước lần ACK đầu, bản "đang tạo" cũ hơn lại thành bản mới nhất. Tin nó thì ứng dụng sẽ tạo đè lên dữ liệu. Có record tức là việc tạo đã xong: mở bình thường với `acked_seq = 0`.
- `journal_id` ngẫu nhiên, khác 0 và khác `UINT64_MAX`, do ứng dụng cấp.

**Quyền hủy.** `create_begin` dựa vào kết quả `open` gần nhất. Bị từ chối thì trả CLOSED, không ghi gì, nhật ký đang mở vẫn dùng tiếp được.

| Kết quả mở | `destroy = 0` | `destroy` đúng |
|---|---|---|
| Chưa mở, `RETRY`, hoặc đang khóa vì UNSURE | Từ chối | Từ chối: phải mở lại trước |
| `EMPTY`, `LOST` | Được | Được |
| `CREATING`, cùng `journal_id` và sàn | Được, làm tiếp | Được |
| `CREATING`, giá trị khác | Từ chối | Được |
| `OK`, mọi record đã ACK | Được | Được |
| `OK`, còn record chưa ACK | Từ chối | Được |
| `FOREIGN`, `GEOMETRY`, `MIXED`, `UNKNOWN`, `VERSION` | Từ chối | Được |

- Giá trị đúng của `destroy` là `journal_id` mà `info` báo, kể cả của thiết bị khác. `info` báo 0 (không đọc được ID) thì dùng `EASY_SYNC_NOR_DESTROY_UNKNOWN` = `UINT64_MAX`.
- `VERSION` không có trong yêu cầu, tôi thêm vào nhóm phải có quyền.
- Không cho tạo mới bằng chính `journal_id` của nhật ký còn record. Mất điện giữa chừng thì record cũ trông như record mới.

### 3.8 Xác nhận mất dữ liệu

`confirm_loss` mở ngay một sector với `first_seq = sàn + 1`, `lost_through = sàn`. Header này là bằng chứng bền, nên khởi động lại không phải xác nhận lần nữa. Mất điện trước khi header xong thì vẫn là `LOST`.

## 4. Quy tắc bắt buộc

1. **Thu hồi:** chỉ sector cũ nhất, và chỉ khi đủ cả ba:
   - `first_seq` của sector dữ liệu kế tiếp − 1 ≤ `acked_seq`;
   - không chứa record cuối đọc được, không chứa `newest_seq`;
   - không phải đuôi.
2. `acked_seq` chỉ lấy từ meta. Mất meta thì bằng 0. Không suy từ `oldest_seq`.
3. `append` **được xóa tối đa một sector** khi không còn sector sẵn mà có sector được thu hồi. Không thì một lượt bơm bị từ chối dù log còn chỗ.
4. Sector chỉ được dùng khi có dấu `ERASED`.
5. Không ghi đè lên slot đã có dữ liệu, trừ củng cố và ghi về 0.
6. `read` với `seq` không tìm thấy: GONE khi `seq < oldest_seq` và `seq ≤ acked_seq`. Ngoài ra là BAD.

### Lỗi phần cứng khi đọc

| Tình huống | Kết quả |
|---|---|
| Hàm `read` trả lỗi, thử lại 2 lần vẫn lỗi | **IO**, bật bit 0 |
| CRC sai, ba lần đọc **giống nhau** | **BAD**, không bật bit 0 |
| CRC sai, các lần đọc khác nhau | **IO**, bật bit 0 |
| Một trong các lần đọc hợp lệ | OK |

- Bit 0 nhớ địa chỉ lỗi. Mọi `read`, `next_readable`, `append`, `maintain` sau đó thử lại địa chỉ này trước; đọc được thì tắt bit.
- Nếu chỉ riêng slot đó vẫn đọc khác nhau qua 3 lần thử ở các lần gọi khác nhau, trong khi header cùng sector đọc ổn định, thì chuyển thành BAD và tắt bit 0. Nếu không, một slot hỏng sẽ giữ bit 0 mãi.
- Lỗi đọc khi `open`: trả `RETRY`, trạng thái NOT_READY, **không giết slot, không coi là trống**.

### Lý do bật bit 0 và khả năng append

`info` trả hai trường, luôn mới, chỉ đọc RAM:

| `faults` | Nghĩa | Chặn append |
|---|---|---|
| `READ` 0x01 | Một chỗ không đọc được | **Không** |
| `UNSURE` 0x02 | Append trả UNSURE | Có, tới khi mở lại |
| `ACK` 0x04 | Chưa ghi được dấu ACK | Không |
| `CHIP` 0x08 | Xóa lỗi ở nhiều sector | Chỉ khi hết chỗ đã xóa |
| `LIST` 0x10 | Danh sách sector hỏng đầy | Không |
| `META` 0x20 | Dưới 2 sector meta tốt | Không |

- `append_ok` = 1: lần append kế tiếp dự kiến được. Ứng dụng dùng trường này để quyết định khóa, không dùng bit 0.
- `append_ok` = 0 khi nhật ký chưa mở, đang khóa vì UNSURE, hết chỗ, hoặc cần chỗ mới mà không xóa được. `maintain` vẫn thử lại; xóa được thì trường này về 1.
- Lỗi đọc một record cũ không bao giờ làm append từ chối.
- Sector chứa chỗ lỗi được xóa hoặc bị loại thì lý do `READ` tắt, và các slot "không tin được" trong đó được tính lại từ đầu.

### Cờ

| Bit | Bật khi |
|---|---|
| 0 | Lỗi đọc chưa hết, append bị khóa vì UNSURE, ACK ghi lỗi, hoặc danh sách sector hỏng đầy |
| 1 | `free_records ≤ nearly_full_records` |
| 2 | `free_records = 0` |
| 3 | `acked_seq < lost_through`, sàn cao hơn số quét được, hoặc `acked_seq + 1 < oldest_seq` |

## 5. Kết quả khi mở

| Kết quả | Dấu hiệu | `get_status` | Ứng dụng được làm |
|---|---|---|---|
| `OK` | Meta hoặc header hợp lệ, khớp hết | OK | Dùng |
| `RETRY` | Lỗi đọc | NOT_READY | Mở lại sau |
| `EMPTY` | Meta và log **toàn** `0xFF`, không có mốc nào | CLOSED | `create` |
| `LOST` | Log không còn dữ liệu, mà có mốc `seq > 0` hoặc `acked_seq > 0` trong meta | CLOSED | Chờ kỹ thuật viên: `confirm_loss`, hoặc `create` |
| `CREATING` | Có bản "đang tạo" mới nhất | CLOSED | Gọi tiếp `create` |
| `FOREIGN` | Có meta hoặc header của `device_id` khác | CLOSED | Chờ kỹ thuật viên |
| `VERSION` | Header hoặc meta có CRC đúng nhưng phiên bản định dạng lạ | CLOSED | Dùng firmware mới hơn |
| `GEOMETRY` | Số sector log, vị trí log, `record_bytes` hoặc cỡ sector không khớp | CLOSED | Chờ kỹ thuật viên |
| `MIXED` | Các header có `journal_id` khác nhau hoặc khác meta | CLOSED | Chờ kỹ thuật viên |
| `UNKNOWN_DATA` | Không có gì hợp lệ nhưng không trắng | CLOSED | Chờ kỹ thuật viên |

- `open` không tạo `journal_id`, không xóa sector log, và **không program, không xóa gì khi kết quả khác `OK`**. Khi mở được, nó có thể xóa sector meta kế tiếp (3.6 bước 8). Ngoại lệ duy nhất: lỗi đọc xảy ra sau khi đã bắt đầu củng cố thì kết quả là `RETRY`; các thao tác đó làm lại được.
- Thứ tự ưu tiên khi có nhiều dấu hiệu: `RETRY`, `VERSION`, `CREATING`, `FOREIGN`, `GEOMETRY`, `MIXED`, `LOST`. `CREATING` đứng trước vì khi đang tạo đè lên nhật ký lạ, dữ liệu lạ vẫn còn cho tới khi xóa hết.
- Flash trắng hoàn toàn mà có mốc với `journal_id` bất kỳ: `LOST`. Kỹ thuật viên xác nhận thì ứng dụng gọi `create` với `journal_id` cũ và sàn cũ.
- Vừa tạo xong, log trống, `acked_seq = 0`, không có mốc: `OK`.
- **Mất toàn bộ meta mà log còn:** vẫn `OK`. `journal_id` và số sector log lấy từ header, `acked_seq = 0`. Meta được ghi lại ở lần ACK đầu.
- Để kết luận `EMPTY` phải đọc hết hai vùng, khoảng 6,5 giây với W25Q64. Chỉ xảy ra khi không thấy meta và header nào.

### 5.1 Duyệt chỉ đọc

`export_begin(cfg)` rồi gọi `export_next` nhiều lần. Dùng được khi `open` trả bất kỳ kết quả nào: thiết bị khác, số sector không khớp, meta hỏng, lẫn nhật ký. Dành cho công cụ xuất nhật ký sau này.

- Đi theo thứ tự vật lý, trả từng record hợp lệ kèm `device_id`, `journal_id`, `seq` và số sector. Bên gọi tự sắp xếp và lọc trùng.
- ID lấy từ header của sector. Header hỏng thì thử các cặp ID gặp trong meta và các header khác, tối đa 4 cặp.
- Lỗi đọc: trả IO cho slot đó, gọi tiếp thì sang slot sau.
- Vùng log lấy từ cấu hình bên gọi đưa vào, không dựa vào số ghi trên flash. Muốn đọc nhật ký lạ thì đưa vào toàn bộ vùng log của chip.
- Không đọc được sector có phiên bản định dạng lạ.

## 6. RAM và tìm kiếm

RAM: một context cỡ cố định, gồm cấu hình, vài mốc (đuôi, sector cũ nhất, sector chứa record cuối), danh sách 10 sector hỏng, và một buffer một slot cộng 16 byte. Mục tiêu không quá 640 byte (buffer đủ cho slot 256 byte), test kiểm tra `sizeof`. Thực tế trên Cortex-M4: **568 byte**, bộ duyệt chỉ đọc 368 byte; code 12.772 byte (`-Os`), 15.856 byte (`-O2`), không có biến tĩnh; khung stack lớn nhất 192 byte (`open`, `-Os`). Không có mảng nào theo số sector.

### Thứ tự vật lý

Sector luôn được mở theo vòng. Đi từ sau đuôi, vòng về đuôi, luôn gặp: sector trống hoặc bẩn, rồi sector cũ nhất, rồi `first_seq` không giảm tới đuôi. Sector hỏng có thể xen vào và được bỏ qua.

### Khi mở

Đọc header một lượt, giữ `first_seq` lớn nhất (đuôi), nhỏ nhất (cũ nhất) và số lần `first_seq` giảm. Hai header bằng nhau thì đuôi là sector đứng sau theo vòng.

Bình thường chỉ giảm tối đa một lần. Nhiều hơn nghĩa là có sector cũ bị kẹt (mục 7): đọc thêm một lượt, loại các sector có `first_seq` thấp hơn sector trước nó và đưa vào danh sách hỏng.

### Tìm một `seq`

1. Thử slot ngay sau slot vừa đọc. FETCH tuần tự trúng ở đây: **1 lần đọc**.
2. Tìm nhị phân sector cuối cùng có `first_seq ≤ seq`: khoảng 11 lần đọc header cho 2.032 sector.
3. Trong sector, thử vị trí `seq − first_seq` trước, rồi quét tối đa 63 slot.

### Khi header hỏng

- Sector ở phía cũ nhất, đã được ACK hết theo mục 4 quy tắc 1: coi là bẩn.
- Sector nằm sau đuôi và trước sector cũ nhất, không có slot hợp lệ: coi là bẩn. Đây là trường hợp mất điện khi đang mở sector.
- Còn lại: quét slot. Slot hợp lệ có `seq` và thuộc đúng nhật ký, nên `first_seq` lấy từ slot hợp lệ đầu tiên. Record vẫn đọc được bình thường.
- Header đọc ra chết mà trong sector vẫn có slot hợp lệ: dùng như trên. Việc bỏ sector có thể đã bị cắt, rồi sector được dùng tiếp.
- Slot đọc ra trắng **không** có nghĩa phía sau hết record: slot ghi dở có thể đổi sang trắng. Tìm trong đuôi tới slot đã ghi cuối, ở sector khác tới hết.
- Không có slot nào hợp lệ: sector không rõ. Tìm nhị phân dời sang sector bên cạnh. Record trong đó là BAD. Sector chỉ được thu hồi khi tới lượt.
- Đuôi có header hỏng cũng đi theo đường này, nên không bị bỏ sót.
- Nhiều header hỏng làm chậm, không làm sai. Xấu nhất là quét tuần tự.

### Số lần đọc khi mở

Đo trên mô hình (`test_nor_ring large`), nhật ký đầy vòng, mỗi lần đọc 64 byte:

| | 496 | 1.008 | 2.032 | 4.080 |
|---|---:|---:|---:|---:|
| Số lần đọc khi mở | 1.267 | 1.840 | 2.725 | 4.776 |

Mỗi header một lần đọc. Mỗi khối trống hoặc hỏng ở meta và đuôi phải đọc 3 lần giống nhau. Củng cố record cuối, header đuôi và meta: 3 × 16 lần. Mỗi header hỏng thêm tối đa 63 × 3 lần.

**CRC khi mở (27/12/2026).** Giảm phần tính toán, không đổi số lần đọc và không đổi định dạng:

- **Khối toàn `0xFF`** không tính CRC. `fetch` vẫn đọc cho tới khi ba lần liên tiếp giống nhau; nó chỉ ghi nhận "trắng" thay cho giá trị CRC. Giá trị này khác giá trị của slot chết, nên khối lúc trắng lúc chết vẫn là không ổn định.
- **CRC-32 dùng bảng 16 phần tử** (64 byte, hằng, nằm trong flash). So sánh ở mục 10.
- **Khác biệt duy nhất so với bản cũ là khi CRC 32 bit trùng tình cờ**, khoảng 1 trên 4 tỉ:
  - Slot record trắng mà CRC của hai ID cộng 0xFF tình cờ bằng `0xFFFFFFFF`. Bản cũ coi thân đó là đúng, với `seq` = 2^64 − 1; bản mới coi là trắng. Chỉ có tác dụng nếu slot còn lúc trắng lúc không.
  - Khối đổi giữa trắng và một nội dung có cùng CRC. Bản cũ coi là ổn định, bản mới thì không.

  Với header và meta, trường hợp đầu không xảy ra: CRC của 52 và 56 byte 0xFF khác `0xFFFFFFFF`.

`free_records` tính từ khoảng cách vật lý giữa đuôi và sector chứa `acked_seq + 1`, trừ sector hỏng và slot bị nghi ngờ. Mỗi lần ACK mất khoảng 11 lần đọc, không phải quét.

## 7. Sector hỏng

**Một lần lỗi chưa kết luận gì.** Mỗi lần gọi chỉ thử chuẩn bị một sector một lần; thất bại thì trả IO, dữ liệu cũ còn nguyên. Sau mỗi lần thất bại:

1. Đọc lại một chỗ đã biết là tốt (bản meta hiện tại, hoặc header của đuôi). Chỗ đó cũng lỗi thì là **lỗi bus hoặc nguồn**: bật bit 0, không tính cho sector.
2. Chỗ đó tốt thì tính một lần lỗi cho sector. Đủ **3 lần liên tiếp** mới xét đưa vào danh sách hỏng.
3. Không đưa vào danh sách mà báo **lỗi chip** (bit 0) khi có một trong các dấu hiệu:
   - hai sector log ngay trước nó, theo vòng, đã nằm trong danh sách;
   - đã loại hai sector từ lần xóa thành công gần nhất;
   - là sector meta, và loại nó thì còn dưới 2 sector meta tốt;
   - danh sách đã đủ 10.
4. Đưa vào danh sách nghĩa là ghi một bản meta mới, `generation + 1`, **trước khi** dùng sector kế tiếp, vì sector hỏng có thể còn giữ header cũ đọc hợp lệ. Ghi meta thất bại thì không bỏ qua sector.

Khi báo lỗi chip, `append` và `maintain` vẫn thử lại sector đó mỗi lần gọi. Xóa được thì tự hết lỗi.

- Dấu hiệu "hai sector ngay trước" đọc từ danh sách bền, nên reset liên tục khi chip lỗi cũng không làm danh sách đầy dần.
- Mọi bản meta đều chứa cả danh sách, nên danh sách còn sau khi chuyển sector meta và sau mất điện.
- Mất hết meta thì mất danh sách. Khi mở, sector có header cũ bị kẹt được nhận ra nhờ thứ tự `first_seq` (mục 6) và đưa lại vào danh sách.
- Chỉ sector **không còn dữ liệu cần giữ** mới vào danh sách. Sector đang có record mà ghi lỗi 4 slot liên tiếp thì ngừng ghi thêm, khi thu hồi sẽ được thử lại.
- Sector trong danh sách không được đọc, ghi hay xóa nữa, cho tới lần `create` sau.

**Meta cần ít nhất 2 sector tốt:** một sector giữ bản hiện tại, một sector để xóa và chuyển sang. Còn 1 thì mỗi lần hết chỗ phải xóa chính bản duy nhất, nên không cho phép. Khuyến nghị 4. Dưới 2: bật bit 0; ACK còn ghi được tới khi sector hiện tại hết chỗ, sau đó trả IO.

| Số sector hỏng | Báo |
|---|---|
| 1–9 | `stats` trả số lượng, `free_records` giảm tương ứng. **Không** bật bit 0, vì bit này làm khóa bơm. Ứng dụng nên ghi sự kiện và báo thay chip |
| 10 | Danh sách đầy: bật bit 0. Append còn chạy tới khi gặp thêm sector hỏng, lúc đó trả IO |

## 8. Mô hình NOR để test

- Program chỉ đổi 1 thành 0. Vượt trang 256 byte, ra ngoài hai vùng, hoặc cần đổi 0 thành 1 thì test hỏng ngay.
- Mỗi bit có giá trị và cờ "chưa ổn định". Bit chưa ổn định trả giá trị theo chính sách: ngẫu nhiên, xen kẽ, luôn 0, luôn 1, hoặc **đọc đúng n lần rồi sai về sau**.
- Hai chế độ củng cố: program lại làm bit 0 ổn định, và **không** làm nó ổn định.

| Mất điện khi | Mỗi bit liên quan có thể là |
|---|---|
| Program | Chưa đổi, đã đổi, hoặc chưa ổn định. Chọn tập bit bất kỳ. Có cả trường hợp đọc như chưa ghi hoặc như đã ghi xong nhưng chưa ổn định |
| Erase | Giá trị cũ, 0, 1, hoặc chưa ổn định, trên cả sector |

- Program 0 lên bit chưa ổn định làm nó thành 0. Bit muốn giữ 1 mà chưa ổn định thì chỉ erase trọn vẹn mới chữa được.
- Mô phỏng thêm: MCU reset nhưng flash vẫn làm xong; sector không xóa được; bit kẹt; đọc trả lỗi; đọc sai tạm thời không có mã lỗi.

### Thiết kế chịu được tới đâu

| Tình huống | Kết quả |
|---|---|
| Bit chưa ổn định ở slot đang ghi | Chịu được: slot thành record và được củng cố, hoặc bị giết |
| Slot đọc trắng nhưng chưa ổn định | Chịu được: không dùng slot đó |
| Sector xóa dở, đọc giống trắng hoặc giống dữ liệu cũ | Chịu được: không có dấu `ERASED`. Dữ liệu cũ trong đó đã ACK hết |
| Củng cố bị cắt nhiều lần | Chịu được: làm lại, chưa công bố gì |
| Commit record bị cắt, rồi chính thao tác giết slot đó cũng bị cắt, sau đó đọc đúng cả 16 lần lúc mở và sai về sau | `seq` giữ nguyên, không cấp lại, record báo không đọc được. Cần hai lần mất điện đúng vào hai lần program liên tiếp, mỗi lần khoảng 0,4 ms |
| Program lại **không** làm bit ổn định (chưa có tài liệu W25Q nào xác nhận là có) | 16 lần đọc lại phát hiện phần lớn. Phần đọc đúng 16 lần rồi sai về sau: record đó báo không đọc được, `seq` không bị dùng lại |
| **Không chịu được:** mất điện làm hỏng slot khác trong cùng trang | CRC phát hiện, báo BAD, record đó mất |
| **Không chịu được:** nguồn thấp làm flash nhận sai lệnh hoặc sai địa chỉ | Có thể hỏng bất kỳ đâu. Cần BOR phù hợp, xét ở S4B |
| **Xác suất rất nhỏ:** xóa dở tình cờ tạo đúng dấu `ERASED` 32 bit | Khoảng 1 trên 4 tỉ mỗi lần cắt, nếu bit ngẫu nhiên đều. Dữ liệu ghi vào vẫn phải qua bước đọc lại |

Diễn đàn linux-mtd có người gặp bit đọc lúc được lúc không sau khi mất điện khi ghi hoặc xóa ([2011](https://lists.infradead.org/pipermail/linux-mtd/2011-October/038180.html)), nhưng cũng có người không tái hiện được trên board của họ ([2015](https://lists.infradead.org/pipermail/linux-mtd/2015-October/062846.html)). Tôi chưa tìm thấy số liệu riêng cho W25Q.

## 9. Test

| Nhóm | Nội dung |
|---|---|
| Định dạng | Byte cố định của slot, header, meta; `record_bytes` 1, 48, 49, 112, 113, 202; 0 và 203 bị từ chối; phiên bản lạ |
| Ảnh mẫu | `vectors/nor_ring_v1_record48.hex`, do bản đầu của S4A ghi: có quay vòng, sàn, slot chết, sector hỏng, sector sẵn. `test_nor_image` duyệt, mở, đọc mọi record rồi ghi tiếp |
| Cắt điện | Tại **mọi** program và erase của append, mở sector, ACK, chuyển sector meta, `maintain`, `open`, `create`, `confirm_loss`. Mỗi điểm thử mọi kiểu dở và mọi chính sách đọc bit |
| Cắt lần 2, lần 3 | Trong lúc phục hồi, tại mọi thao tác. Vòng ba tầng chạy trên hình học nhỏ |
| Log | Quay vòng ≥ 3 lần; đầy; ACK rồi ghi tiếp; slot chết ở mọi vị trí; record hỏng giữa log |
| Mất dữ liệu | Mất đuôi, mất ACK, mất toàn bộ meta, header hỏng ở đầu, giữa, đuôi; nhiều header hỏng liền nhau |
| Mở | Đủ các dòng mục 5. Kiểm tra **không có** program hay erase nào khi kết quả khác `OK` (trừ `RETRY` giữa lúc củng cố) |
| Lỗi | Sector hỏng từng bước của 3.3; sector kẹt còn header cũ; danh sách đầy; lỗi đọc tạm thời tại từng lần đọc: không được thành BAD, GONE hay slot bị giết |
| Quy tắc | `maintain` và `append` tối đa một erase; không thu hồi record chưa ACK hoặc record cuối |
| S3a, S3b | Chạy lại toàn bộ với `nor_ring` |

**Đối chiếu độc lập:** test giữ sổ riêng gồm record đã append thành công, ACK đã trả OK. Sau mỗi lần mở lại: mọi record chưa ACK phải còn đúng nội dung, không `seq` nào có hai nội dung, `acked_seq` không vượt mốc gateway gửi.

**Hình học:**

| | Sector log × cỡ | Dùng cho |
|---|---|---|
| Nhỏ | 4 × 256 byte (3 record mỗi sector) | Cắt điện vét cạn, test S3a và S3b. Trùng hình học của backend RAM |
| 496 × 4.096 | W25Q16 | Quay vòng 3 lần, mở, đầy, cắt điện quanh chỗ chuyển sector và chỗ quay vòng |
| 2.032 × 4.096 | W25Q64 | Như trên, đếm số lần đọc khi mở |
| 1.008 và 4.080 × 4.096 | W25Q32, W25Q128 | Mở, đầy, quay vòng một lần |

**Khác biệt đã biết khi chạy lại test S3:**

- Backend RAM xóa mọi sector thu hồi được trong một lần `maintain`. Fixture của `nor_ring` đặt `ready_sectors = 4` và gọi `maintain` tới khi hết việc. Giới hạn một erase được kiểm tra ở test riêng.
- `nor_ring` bỏ một slot ở lần append đầu sau mỗi lần mở.

Các chỗ đã sửa trong test S3, không nới điều kiện mất hay trùng record:

| Chỗ | Cũ | Mới | Lý do |
|---|---|---|---|
| `tests/test_node_power.c`, `medium[]` | 4.096 | 8.192 | Ảnh chụp NOR mô phỏng dài 5.632 byte, backend RAM ngắn hơn |
| `tests/test_node.c`, `test_lost_ack` | `maintain` lần đầu sau khi mở không được ghi gì | Cho một lần `maintain` xóa lại sector trống, thêm kiểm tra `oldest_seq` không đổi và record 7–9 vẫn bền; lần sau không ghi gì như cũ | Sector sẵn của phiên trước phải xóa lại (3.3) |

Dung lượng log (4 sector × 3 record) không phải đổi ở test S3 nào.

## 10. Thời gian và độ bền

Nguồn: [datasheet W25Q64JV-DTR](https://www.pjrc.com/teensy/winbond_w25q64jvxgim.pdf): program trang 0,4 ms điển hình, 3 ms tối đa; xóa sector 45 ms, 400 ms; tối thiểu 100.000 lần xóa mỗi sector. Phiên bản chip trên board chưa đối chiếu.

SPI 10,5 MHz: 0,76 µs mỗi byte, đọc 64 byte mất 52 µs. **Đây là tính toán, chưa đo**, và chưa gồm thời gian phần mềm mỗi lần gọi.

| Việc | Điển hình | Tối đa |
|---|---:|---:|
| `append` bình thường | 1,0 ms | 6,2 ms |
| `append` khi mở sector sẵn | 2 ms | 13 ms |
| `append` phải tự xóa một sector | 51 ms | 420 ms |
| ACK | 1,5 ms | 7 ms |
| ACK phải tự xóa sector meta | 51 ms | 415 ms |
| `maintain` có xóa | 49 ms | 410 ms |
| Mở, 496 sector | 70 ms | 80 ms |
| Mở, 2.032 sector | 145 ms | 155 ms |
| Mở, 4.080 sector | 250 ms | 260 ms |
| Mở, khi phải xóa sector meta (khoảng 31 lần khởi động một lần) | thêm 49 ms | thêm 410 ms |
| Kiểm tra trắng toàn bộ, 2.032 sector | 6,5 s | 6,5 s |
| Tạo nhật ký khi 2.032 sector đều có dữ liệu | 1,6 phút | 14 phút |

Nếu mỗi lần đọc tốn thêm 20 µs phần mềm thì mở 2.032 sector thêm khoảng 50 ms.

**Đo thật và ước tính sau khi giảm CRC (27/12/2026).** Bảng trên thấp hơn thực tế. S4B-1 đo trên W25Q64FV, 2.032 sector, bản `-Og`, 168 MHz, bằng bản **chưa** giảm CRC. Bản mới **chưa đo trên board**.

| Mở, trung vị | Gần trống (4.280 record) | Đầy vòng |
|---|---:|---:|
| Đo, bản cũ | 1.252 ms | 452 ms |
| Số lần đọc | 6.530 | 2.705 (không đổi) |
| Byte phải tính CRC, cũ → mới (đếm trên mô hình) | 786.000 → 12.000 | 199.000 → 115.000 |
| **Ước tính, bản mới** | **850–895 ms** | **360–375 ms** |

Cách tính: lấy số đo trừ thời gian CRC cũ (85–95 chu kỳ mỗi byte), cộng CRC mới (khoảng 20 chu kỳ mỗi byte) và phần kiểm tra trắng (khoảng 9 chu kỳ mỗi byte). Số chu kỳ đếm từ mã máy `-Og`, cộng với thời gian chờ flash, không phải số đo. Phần còn lại gần như toàn bộ là đọc SPI, 125 µs mỗi lần 64 byte; giảm tiếp là việc của driver.

So hai cỡ bảng CRC trên Cortex-M4 (GCC 14.2):

| | Từng bit | Bảng 16 | Bảng 256 |
|---|---:|---:|---:|
| Bảng, byte | 0 | 64 | 1.024 |
| Mã, byte, `-Og` / `-Os` | 84 / 48 | 56 / 56 | 52 / 44 |
| Chu kỳ mỗi byte, `-Og` [ước tính] | 85–95 | khoảng 20 | 16 khi trúng cache, khoảng 20 khi trượt |

Chọn bảng 16. Cache dữ liệu của flash STM32F4 chỉ có 8 dòng × 16 byte: bảng 64 byte nằm gọn, bảng 1 KB thì phần lớn lần tra phải chờ flash 5 chu kỳ. Bảng 256 vì vậy gần như không nhanh hơn mà tốn thêm 960 byte. Trên chip không phải chờ flash, bảng 256 nhanh hơn khoảng 20%; khi mở nhật ký chỉ lợi thêm vài ms.

**Khởi động lại liên tục.** Việc xóa lại sector sẵn nằm ở `maintain` (hoặc ở `append` khi thật sự cần chỗ), **không ở `open`**.

| Khởi động lại mỗi giây, cả ngày | Số lần xóa | Tới 100.000 lần |
|---|---|---|
| Gọi `maintain` ngay sau mỗi lần mở | 86.400 lần, trên cùng một sector log | Khoảng 28 giờ |
| Chỉ mở, không gọi `maintain` | Log: 0. Meta: khoảng 2.700, chia cho 4 sector | Khoảng 150 ngày |

Vì vậy ứng dụng chỉ gọi `maintain` sau khi đã chạy ổn định 60 giây. `test_restarts` mở lại 1.000 lần: log 0 lần xóa, meta 31 lần.

**Độ bền ở 1.000 record mỗi ngày** (365.000 mỗi năm, 63 record một sector):

| | Lần xóa mỗi sector mỗi năm | Số năm tới 100.000 lần |
|---|---:|---:|
| Log 496 sector | 11,7 | hơn 8.000 |
| Log 2.032 sector | 2,9 | hơn 30.000 |
| Meta 4 sector, xấu nhất: mỗi record một ACK | 1.450 | khoảng 69 |

Meta mòn nhanh nhất nhưng vẫn đủ. ACK theo lô 4 record thì còn khoảng 360 lần mỗi năm.

## 11. Điểm SPEC chưa rõ và sửa đổi đề xuất

Đã duyệt và đã đưa vào SPEC mục 5.2–5.4.

| # | Mục | Hiện tại | Đề xuất |
|---|---|---|---|
| 1 | 5.3 | Layout cũ: log 0–495, meta 496–499 | Vị trí và số sector theo cấu hình. Bảng cụ thể thuộc profile của ứng dụng |
| 2 | 5.3 | CRC slot trên byte 0–55 | Thêm `device_id` và `journal_id` vào phép tính CRC. Record cứu được khi header hỏng, không lẫn với nhật ký cũ |
| 3 | 5.3 | Chưa có định dạng meta, header chưa có vị trí từng trường | Theo mục 2, gồm little-endian và `lost_through` |
| 4 | 5.3 quy tắc 6 | Ghi commit của header về 0 trước khi xóa | Ghi 0 cả 64 byte header, đọc lại rồi mới xóa |
| 5 | 5.3 quy tắc 8 | Không nói `append` có được xóa không | Được, tối đa một sector, khi không còn sector sẵn |
| 6 | 5.4 bước 3 | Củng cố slot có commit đúng | Thêm: đọc nhiều lần, một lần hợp lệ là đủ; bỏ slot trống đầu tiên ở lần append đầu sau khi mở |
| 7 | 5.4 bước 3 | Không nói về slot có commit đúng mà CRC sai | Là record hỏng, chiếm một `seq`; không phải slot chết |
| 8 | 5.4 bước 4 | Không tính header đuôi | Thêm `first_seq − 1` của đuôi vào phép lấy max |
| 9 | 5.4 | "Log trống nhưng `high_water > 0`" | Thêm trường hợp meta có `acked_seq > 0`: record cuối không bao giờ bị thu hồi, nên log trống là mất dữ liệu |
| 10 | 5.4 | Xác nhận mất dữ liệu: không nói lưu bền thế nào | Mở ngay sector với `first_seq = sàn + 1` |
| 11 | 5.3, 5.4 | Không có sector hỏng, không có tạo nhật ký dở | Theo mục 3.7 và 7 |
| 12 | 5.2 | Bit 0 bật "cho tới khi đọc lại được" | Thêm cách phân biệt lỗi phần cứng với record hỏng, và lối thoát khi chỉ một slot không ổn định (mục 4) |
| 13 | 5.4 bước 1 | `nor_ring` đọc JEDEC | Việc của ứng dụng; `nor_ring` không biết loại chip |

**Việc để lại cho ứng dụng (S5):** thử lại khi `append` trả IO, ghi sự kiện khi có sector hỏng, và lưu mốc kèm `journal_id`.

### Kiểm tra trong lớp flash mô phỏng

Chạy trong **mọi** test dùng `nor_ring`, test hỏng ngay khi vi phạm:

- program, erase ngoài hai vùng được cấp; program vượt trang; program cần đổi bit 0 thành 1, hoặc đặt 1 lên bit chưa ổn định;
- xóa sector meta đang giữ bản mới nhất, bất kể của thiết bị nào, kể cả trong lúc `create`;
- ghi 0 header hoặc xóa sector có record chưa ACK, hoặc có record mới nhất. Lớp này tự giải mã flash và tự lấy mốc ACK từ meta, không hỏi `nor_ring`. Chỉ tắt trong lúc `create`;
- bất kỳ program hay erase nào khi đang ở chế độ chỉ đọc.

## 12. File

```text
adapters/nor_ring/easy_sync_nor_ring.h, easy_sync_nor_ring.c
tests/nor_sim.h, nor_sim.c        mô hình NOR và kiểm tra quy tắc flash
tests/nor_store.h, nor_store.c    fixture store_fixture.h cho nor_ring
tests/test_nor_sim.c              test của mô hình
tests/test_nor_ring.c             chức năng, lỗi, hình học lớn (`large`)
tests/test_nor_power.c            cắt điện và chạy ngẫu nhiên
```

Không sửa `src/`, vector và `tests/store_fixture.h`.

## 13. Tiến độ

Mỗi bước đạt mới sang bước sau.

| Bước | Trạng thái |
|---|---|
| 0. Sửa thiết kế, SPEC, CHANGELOG | Xong |
| 1. Mô hình NOR và test của nó | Đạt (`test_nor_sim`) |
| 2. Append và mở | Đạt (`test_nor_ring`) |
| 3. ACK và meta | Đạt (`test_nor_ring`) |
| 4. Quay vòng và `maintain` | Đạt (`test_nor_ring`, gồm 496, 1.008, 2.032, 4.080 sector) |
| 5. Sector hỏng | Đạt (`test_nor_ring`) |
| 6. Cắt điện mọi điểm | Đạt (`test_nor_power`): 120 trạng thái của vòng × 3 chế độ, 24.000 lượt ngẫu nhiên, tạo nhật ký, bỏ đuôi vì slot lỗi, năm cỡ record khác, 496 và 2.032 sector |
| 7. Chạy lại test S3a, S3b | Đạt: mọi test node và master chạy hai lần, với backend RAM và với `nor_ring` (`_nor`) |

Kết quả ngày 26/12/2026, bản cuối của `nor_ring`:

- Lượt quét đầy đủ, 184 phần: 10.850.767 lần cắt thứ nhất, 14.077.219 lần thứ hai (đang phục hồi), 20.160.799 lần thứ ba. 34.418.307 lượt phục hồi, không lỗi. Gồm đủ 120 trạng thái × 3 chế độ, 24.000 lượt ngẫu nhiên, tạo nhật ký, 24 trạng thái bỏ đuôi × 2 chế độ, và một phần các trạng thái cho record 1, 49, 112, 113, 202 byte.
- `ctest`: 126/126 với GCC và Clang, mỗi trình biên dịch một bản thường và một bản ASan + UBSan.
- Cài 70 lỗi cố ý vào `nor_ring`: bộ test bắt được cả 70, trong đó có việc cài lại từng lỗi đã sửa sau khi đối chiếu S4A.
  - Lượt đầu của S4A (43 lỗi) để lọt 9, nên đã thêm `test_settles`, `test_brown_out`, `test_single_rules` và một trường hợp trong `test_chip_fault`.
  - Lượt đầu của phần đối chiếu để lọt 5, nên đã thêm `test_cut_header` và thêm trường hợp trong `test_init`, `test_erased_mark`, `test_create_guard`.
  - `create_begin` có hai lớp giữ sector meta mới nhất: chọn sector bắt đầu, và loại sector đó khi tìm. Bỏ riêng lớp thứ hai không đổi hành vi, nên lỗi cài là bỏ cả hai.
- Trong ctest chỉ chạy 4 trong 120 trạng thái cho mỗi chế độ. Quét đủ thì gọi `test_nor_power <chế độ> <phần> <tổng số phần>`.

Kết quả ngày 27/12/2026, bản giảm CRC khi mở (mục 6, 10):

- CRC mới bằng cách tính từng bit với dữ liệu ngẫu nhiên ở mọi độ dài 0–512 byte và với mọi vector. Ảnh `nor_ring_v1_record48.hex` không đổi.
- **So vết bản cũ và bản mới:** 568 phần, gồm lượt quét cắt điện đầy đủ. Thứ tự và nội dung đọc, ghi, xóa, kết quả và thông tin của vòng giống hệt ở cả 568 phần, 17.088.392.907 thao tác. 9.389.639 lần cắt thứ nhất, 13.437.481 lần thứ hai, 19.367.790 lần thứ ba, 32.973.399 lượt phục hồi, không lỗi.
- `test_nor_ring` có thêm ba trường hợp sau khi lượt so vết bắt đầu. Bản cuối được so vết riêng: giống hệt, 1.664.615 thao tác.
- `ctest`: 126/126 với GCC và Clang, mỗi trình biên dịch một bản thường và một bản ASan + UBSan. Sau khi thêm ba trường hợp trên, chạy lại 7 test liên quan ở cả bốn bản dựng: đạt.
- Cài 36 lỗi cố ý vào phần sửa: bắt được cả 36. Lượt đầu để lọt 3, nên đã thêm ba trường hợp nói trên.
- Thời gian mở của bản mới chưa đo trên board.

Chưa làm, thuộc S4B: driver thật, đo thời gian, cắt điện trên chip thật.
