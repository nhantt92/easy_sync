# easy_sync

Thư viện C99 đồng bộ nhật ký từ node về gateway qua Modbus RTU trên RS-485.

- Đặc tả: `docs/Easy_Sync_SPEC_v0.4.md`
- Frame mẫu: `vectors/easy_sync_vectors_v0.4.json`

Trạng thái: 0.1.0, mới có codec thanh ghi (`wire.h`, `wire.c`). Chưa có node, master và các adapter.

Chạy test trên PC (cần CMake và GCC hoặc Clang):

```sh
cmake -S . -B build -DEASY_SYNC_SANITIZE=ON
cmake --build build
ctest --test-dir build --output-on-failure
```

Fuzz lâu hơn hoặc với seed khác: `build/fuzz_wire <số lần> <seed>`.

Khi đưa vào firmware, chỉ biên dịch `src/` và các adapter cần dùng. Không biên dịch `tests/`.
