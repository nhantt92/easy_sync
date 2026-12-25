# Changelog

Phiên bản thư viện theo semver, tách khỏi wire version.

## 0.1.0 (chưa phát hành), wire version 0x0004

- Thêm `wire.h`, `wire.c`: mã hóa và giải mã STATUS, FAST_STATUS, COMMAND, RESULT.
- Thêm kiểm tra tĩnh COMMAND theo mục 4.3 và 4.4 của đặc tả.
- Thêm CRC-32/ISO-HDLC và `journal_cookie`.
- Thêm CMake, test vector, test biên và fuzz.
