# Changelog

Phiên bản thư viện theo semver, tách khỏi wire version.

## 0.1.0 (chưa phát hành), wire version 0x0004

- Thêm `wire.h`, `wire.c`: mã hóa và giải mã STATUS, FAST_STATUS, COMMAND, RESULT.
- Thêm kiểm tra tĩnh COMMAND theo mục 4.3 và 4.4 của đặc tả.
- Thêm CRC-32/ISO-HDLC và `journal_cookie`.
- Thêm CMake, test vector, test biên và fuzz.
- Thêm `node.h`, `node.c`: lõi node, giao diện lưu trữ `easy_sync_store_t`, hook tùy chọn `on_committed`.
- Thêm backend RAM cho test, test từng dòng mục 4.4 và 4.5, test cắt điện tại mọi điểm, test ngẫu nhiên và fuzz `read_regs`, `write_regs`.
- Làm rõ đặc tả v0.4, không đổi wire version và không đổi hành vi của codec:
  - Mục 4.1: bên nhận STATUS và FAST_STATUS bỏ qua bit chưa định nghĩa và `reserved`; COMMAND có bit lạ vẫn bị từ chối.
  - Mục 4.3, 4.4: `gateway_epoch = 0` trả exception 0x03; `request_id = 0` hợp lệ.
  - Mục 4.3: `device_id`, `journal_id` sai, kể cả bằng 0, không bị chặn ở kiểm tra tĩnh mà trả WRONG_TARGET.
  - Mục 6.3: bộ giải mã RESULT chỉ kiểm tra độ dài và số lượng; đối chiếu mục 4.5 là việc của master.
  - Mục 3, 4.3, 6: nhật ký chưa mở được thì `journal_id` và các mốc `seq` bằng 0, flag bit 0 bật, mọi COMMAND trả WRONG_TARGET. Gateway chỉ cảnh báo lỗi lưu trữ, không gửi COMMAND, không tạo cursor.
  - Mục 4.2: flag bit 3 tắt khi ACK đã vượt qua khoảng mất.
  - Mục 4.3, 4.5, 6: ghi bền ACK thất bại trả STORAGE_ERROR với `first_seq = 0`; gateway không mở khoảng thiếu.
  - Mục 4.3: cùng token khác nội dung trả 0x03 kể cả khi BUSY; nội dung RESULT lúc BUSY; các vùng đọc vẫn đọc được khi BUSY lâu.
  - Mục 4.5: GAP yêu cầu `seq` nằm trước vùng còn giữ và `≤ acked_seq`.
  - Mục 5.1, 5.2: hợp đồng của `on_committed`; kết quả UNSURE và mở lại nhật ký không cần reset.
  - Mục 5.2, 5.3: ứng dụng so record cuối trước khi chạy `maintain`; `append` và `maintain` không bao giờ thu hồi record có `seq = newest_seq`, kể cả khi đã ACK.
  - Mục 5.4: `high_water` lưu kèm `journal_id` và chỉ làm sàn cho đúng nhật ký đó; flash trống không còn `journal_id` thì mốc này vẫn là dấu vết nhật ký cũ.
  - Mục 5.4: mất bản ghi ACK thì không suy `acked_seq` từ `oldest_seq`, chưa thu hồi thêm sector.
- Thêm `master.h`, `master.c`: lõi master cho một node, giao diện store gateway `easy_sync_gw_store_t`. Bỏ khỏi bản dựng bằng `EASY_SYNC_DISABLE_MASTER`. Chưa có lập lịch nhiều node và sức khỏe bus.
- Đổi hợp đồng gateway trong đặc tả v0.4, không đổi wire version và không đổi node:
  - Mục 6.4: hai mốc `cursor`, `through`; `first_seq = 0` thì khoảng thiếu kéo tới `newest_seq` đã biết trước đó, thay cho một `seq`; khoảng đang mở được đọc lại và lấp; `resolve_gap` đọc lại lần cuối và có `force`; chờ tối đa 10 phút khi có cờ lỗi lưu trữ.
  - Mục 6.5: xét `through` thay cho `cursor`; kiểm tra record neo; cờ dừng bền và `clear_halt`; `acked_seq > through`; lưu `newest_seq` từng thấy.
  - Mục 6.1: thêm INCOMPATIBLE, HALTED, STORE_FAULT; ACK_PENDING và BLOCKED là cờ.
- Làm rõ đặc tả phần gateway:
  - Mục 5.2: backend bật flag bit 0 khi đọc lỗi phần cứng.
  - Mục 6.2: làm lại lệnh đã có kết quả thì dùng `request_id` mới; trả lời trễ; giữ token khi BUSY lâu; chống quay vòng.
  - Mục 6.3: record sai CRC32 dùng chung bộ đếm thử lại và lưu bền bản thô.
- Thêm `adapters/nor_ring`: nhật ký trên SPI NOR (S4A, chạy trên NOR mô phỏng, chưa thử chip thật).
- Viết lại mục 5.3, 5.4 của đặc tả cho `nor_ring`, không đổi wire version:
  - Vị trí và số sector theo cấu hình, bỏ layout W25Q16 cố định. Định dạng từng byte của slot, header, meta; có phiên bản định dạng.
  - CRC của slot tính thêm `device_id` và `journal_id`.
  - Ghi 0 cả header trước khi xóa sector; đọc lại thấy trắng mới ghi dấu `ERASED`.
  - Chỉ tin sector đã xóa trong lần cấp điện hiện tại; ghi lại dấu ACK sau mỗi lần mở; ứng dụng nâng `high_water` ngay sau khi mở.
  - Commit chưa ổn định sau mất điện; bỏ slot trống đầu tiên sau mỗi lần mở; sector hỏng; tạo nhật ký dở; duyệt chỉ đọc.
  - `newest_seq` tính cả `first_seq` của đuôi. Log trống mà meta có `acked_seq > 0` cũng là mất dữ liệu.
  - Kiểm tra JEDEC là việc của ứng dụng.
- `nor_ring`, sau khi đối chiếu lại S4A:
  - Hỗ trợ `record_bytes` 1–202, slot 64, 128 hoặc 256 byte. Định dạng với 48 byte không đổi.
  - **Đổi API:** `easy_sync_nor_ring_create_begin` thêm tham số `destroy`, và phải gọi `open` trước. Từ chối hủy record chưa ACK hoặc flash lạ nếu không có quyền. Bỏ `EASY_SYNC_NOR_RECORD_BYTES`, thêm `EASY_SYNC_NOR_RECORD_MAX`, `EASY_SYNC_NOR_SLOT_MAX`; `export_record_t` có `record_bytes`.
  - `info` thêm `faults` (lý do bật bit 0) và `append_ok`; `journal_id` báo cả nhật ký của thiết bị khác.
  - Thêm ảnh flash mẫu `vectors/nor_ring_v1_record48.hex` và test `nor_image`, để phát hiện khi định dạng bị đổi.
  - Sửa: header dở phía sau đuôi có thể sống lại và làm khuất record ghi sau đó.
  - Sửa: `create` tính `generation` cả bản meta của thiết bị khác, không xóa sector giữ bản mới nhất trước khi bản "đang tạo" chắc chắn; làm tiếp việc tạo dở thì ghi lại bản đó.
  - Sửa: slot có `seq ≤ acked_seq` không còn bị giết khi không có mốc.
  - Sửa: dấu "không tin được" của slot và lỗi đọc được xóa khi sector đã xóa hoặc bị loại.
- Giảm thời gian mở nhật ký. Không đổi API, định dạng flash, wire version hay số lần đọc chip:
  - `easy_sync_crc32` dùng bảng hằng 16 phần tử (64 byte) thay cho tính từng bit.
  - `nor_ring` không tính CRC cho khối toàn `0xFF`; vẫn đọc đủ ba lần giống nhau.
  - Thêm test so CRC với cách tính từng bit (`tests/crc_ref.h`) và test đếm số lần đọc khối trắng.
- Mục 5.2: tách lỗi phần cứng khỏi record hỏng; `append` được xóa tối đa một sector.
- Thêm `adapters/nanomodbus`: đưa node ra sau server nanoMODBUS theo mục 4.4 và 9. Không sửa lõi, không đổi wire version. Dự án cung cấp nanoMODBUS; CMake chỉ dựng khi có `EASY_SYNC_NANOMODBUS_DIR`.
