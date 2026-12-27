# easy_sync

Thư viện C99 đồng bộ nhật ký từ node về gateway qua Modbus RTU trên RS-485.

- Đặc tả: `docs/Easy_Sync_SPEC_v0.4.md`
- Frame mẫu: `vectors/easy_sync_vectors_v0.4.json`
- Ảnh flash mẫu của `nor_ring`, định dạng phiên bản 1, record 48 byte: `vectors/nor_ring_v1_record48.hex`. Test không đọc được ảnh này nghĩa là định dạng đã đổi: phải tăng phiên bản định dạng và thêm ảnh mới, không ghi đè ảnh cũ.

Trạng thái: 0.1.0, có codec thanh ghi (`wire.h`, `wire.c`), lõi node (`node.h`, `node.c`) và lõi master cho một node (`master.h`, `master.c`, thiết kế ở `docs/design_s3b.md`). `adapters/nor_ring` là nhật ký trên SPI NOR (thiết kế ở `docs/design_s4.md`), mới chạy trên flash mô phỏng, chưa thử chip thật. `adapters/nanomodbus` nối node với server nanoMODBUS của dự án. Chưa có lập lịch nhiều node và sức khỏe bus; các backend RAM trong `tests/` chỉ để test.

Chạy test trên PC (cần CMake và GCC hoặc Clang):

```sh
cmake -S . -B build -DEASY_SYNC_SANITIZE=ON
cmake --build build
ctest --test-dir build --output-on-failure
```

Chạy lâu hơn hoặc với seed khác:

```sh
build/fuzz_wire <số lần> <seed>
build/fuzz_node <số lần> <seed>
build/test_node_power random <số seed> <seed đầu>
build/test_node_power points <phần> <tổng số phần>   # cắt điện tại mọi điểm
build/test_master_power random <số seed> <seed đầu>   # master và node, mọi lỗi cùng lúc
build/test_node_power last 0 1                       # record cuối luôn đọc lại được
build/test_nor_power small|hard|unmarked <phần> <tổng số phần>   # nor_ring, cắt điện mọi điểm; 120 phần mỗi loại
build/test_nor_power random|random_hard <seed đầu> <số seed>
build/test_nor_power abandon|abandon_hard <phần> <tổng số phần>    # bỏ đuôi vì slot lỗi rồi mất điện; 24 phần
build/test_nor_power record <byte> <chế độ ở trên>                 # cỡ record khác 48
```

Thêm backend lưu trữ mới: viết lại `tests/store_fixture.h` cho backend đó rồi chạy cùng bộ test.

Khi đưa vào firmware, chỉ biên dịch `src/` và các adapter cần dùng (target `easy_sync_nor_ring`). Không biên dịch `tests/`.
