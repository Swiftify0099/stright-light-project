# Legacy Firmware Archives (`Sender/` and `Resivers/`)

> [!WARNING]
> **Historical Reference Only — Do Not Flash or Merge into Production R3.4.**
>
> Both `Sender/` (64 legacy Gateway sketch/module files) and `Resivers/` (62 legacy Field Pole sketch/module files) are preserved bit-for-bit from baseline commit `65cccfa715d9d4f85ee829b1ab7c343e5093007c` so archival comparisons and GitHub Actions protected-directory invariants remain 100% intact.

## Authoritative Production R3.4 Paths

- **Master Gateway Firmware (`ESP32-S3-WROOM-1 N16R8`)**: `MSCB_SmartPole_System_R1/Gateway_ESP32S3/Gateway_ESP32S3.ino`
- **Field Pole Firmware (`ESP32-WROOM-32 DevKit`)**: `MSCB_SmartPole_System_R1/FieldPole_ESP32/FieldPole_ESP32.ino`
- **Shared Security & Protocol Library (Single Source of Truth)**: `MSCB_SmartPole_System_R1/MSCBShared/`

Do not copy files, headers, or pin definitions from `Sender/` or `Resivers/` into `MSCB_SmartPole_System_R1/`. Any hardcoded credentials inside legacy `Sender/` / `Resivers/` configs are historical/placeholder only and excluded from R3.4 production builds.
