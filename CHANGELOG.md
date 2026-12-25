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
