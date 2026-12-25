# Quy tắc của thư viện easy_sync

Nguồn yêu cầu duy nhất: `docs/Easy_Sync_SPEC_v0.4.md`. Frame mẫu: `vectors/`.

Thư viện này là repo riêng, được nhiều dự án dùng chung qua git submodule.

- C99, không `malloc`. Lõi (`src/`) không phụ thuộc HAL, RTOS, nanoMODBUS hay SQLite.
- Không đưa khái niệm của sản phẩm vào đây: trụ bơm, lít, tiền, `sale_no`, chân GPIO.
- Tên công khai dùng tiền tố `easy_sync_`.
- Không ép buffer thanh ghi thành struct. Kiểm tra độ dài trước khi chép.
- Callback đọc/ghi thanh ghi chỉ chép RAM, không chạm flash.
- Build trên PC với `-Wall -Wextra -Werror -Wconversion -Wshadow`, chạy test với ASan và UBSan.
- **Dừng lại và hỏi** nếu đặc tả mơ hồ về wire format, thứ tự ghi bền, ACK hoặc cấp `seq`.
- Không sửa đặc tả hoặc vector để test qua. Thấy sai thì báo.
- Đổi wire format phải tăng wire version. Đổi API phải ghi `CHANGELOG.md`.
- Báo cáo kết quả test thật. Test chưa chạy thì ghi "chưa chạy".
