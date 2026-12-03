# MSCB Smart Pole R3.4 — Safe Repository Cleanup & Workflow Report

**Branch**: `r3.4-complete-system-functional-repair`  
**Legacy Anchor Baseline**: `65cccfa715d9d4f85ee829b1ab7c343e5093007c`

---

## 1. Protected Legacy Archive Integrity (`Sender/` & `Resivers/`)

| Check | Result |
| :--- | :--- |
| `Sender/` File Count | `64` files preserved |
| `Resivers/` File Count | `62` files preserved |
| `git diff --name-only 65cccfa715d9d4f85ee829b1ab7c343e5093007c -- Sender Resivers` | Empty (`0` modified, added, or deleted files) |
| Legacy Context Placement | Extracted `LEGACY_ARCHIVE_NOTICE.md` to repository root instead of placing extra files inside `Sender/` or `Resivers/` |

---

## 2. Cleanup Actions Executed Safely

| Category | Action Taken | Exact Items | Rationale |
| :--- | :--- | :--- | :--- |
| Tracked Build Artifacts | Untracked via `git rm -r --cached` & removed directory | `MSCB_SmartPole_System_R1/build_gw/` (`34` tracked generated `.d`, `.merged`, headers, `partitions.csv`, `sdkconfig`, `build.options.json`) | Generated ESP32 build cache ignored by `.gitignore` should never bloat Git or cause stale dependency skew. |
| Tracked & Local Binaries | Removed via `git rm -f` / filesystem delete | `scratch/test_ads131m08.exe` (tracked), `build_pole/`, `test_r3.exe`, `test_r3_2_2.exe` (untracked) | Zero compiled binaries (`.exe`, `.elf`, `.bin`) remain tracked in `git ls-files`. |
| Exact Root P2P Duplicates | Removed via `git rm -f` | `GwLoRa.cpp`, `GwLoRa.h`, `PoleLoRa.cpp`, `PoleLoRa.h`, `RadioConfig.h`, `RadioTypes.h` | Byte-for-byte SHA256 duplicates of `Gateway_P2P_Test/` & `Pole_P2P_Test/` with zero external callers. |
| Exact Root R3.2.1 Doc Duplicates | Removed via `git rm -f` | `R3_2_1_DEPLOYMENT_READINESS.md`, `R3_2_1_FIX_REPORT.md`, `R3_2_1_IMPLEMENTATION_PLAN.md`, `R3_2_1_TEST_EVIDENCE.md` | Byte-for-byte SHA256 duplicates of files in `MSCB_SmartPole_System_R1/Documentation/` and `Documentation/`. |
| Untracked Legacy Markers | Removed from inside protected dirs | `Sender/LEGACY_README.md`, `Resivers/LEGACY_README.md` | Replaced with root [LEGACY_ARCHIVE_NOTICE.md](file:///c:/Users/panka/OneDrive/Desktop/PS/LEGACY_ARCHIVE_NOTICE.md) so `Sender/` & `Resivers/` match `65cccfa7`. |

### Preserved Historical & Divergent Assets
- **Divergent Docs Preserved**: Comparisons between root `Documentation/` (`67` historical files) and `MSCB_SmartPole_System_R1/Documentation/` found `43` identical files, `17` diverging versions, `7` root-only `R3_2_2_*.md` reports, and `6` R1-only historical reports (`R3_1_*`, `R3_2_*`, `R3_REAL_*`, `FOURTH_*`, `FIFTH_*`); none were deleted so zero unique audit history was lost.
- **Preserved Non-Production Tools & Sketches**: `Gateway_P2P_Test/`, `Pole_P2P_Test/`, root `R3_3_1_*.md`, `MSCB_SmartPole_System_R1/Tests/HardwareTests/`, `ProtocolTests/`, and `MSCB_SmartPole_System_R1/Tests/stray_test_files/` remain intact.

---

## 3. Authoritative R3.4 Source Tree Inventory

| Path | File Count | Notes |
| :--- | :--- | :--- |
| `MSCB_SmartPole_System_R1/Gateway_ESP32S3/` | `37` files | Includes `Gateway_ESP32S3.ino`, modular `GwCommand*`, `GwTg*`, `GwAuditLog.*`, `GwSecrets.h.example`, and local gitignored `GwSecrets.h` |
| `MSCB_SmartPole_System_R1/FieldPole_ESP32/` | `25` files | Includes `FieldPole_ESP32.ino`, `Pole*.cpp/.h`, `PoleSecrets.h.example`, and local gitignored `PoleSecrets.h` |
| `MSCB_SmartPole_System_R1/MSCBShared/` | `9` files | `library.properties`, `BuildConfig.h`, `NetworkTypes.h`, `Protocol.h`, `StorageTypes.h`, `CommandSecurity.cpp/.h`, `ReplayProtection.cpp/.h` |
| `MSCB_SmartPole_System_R1/Tests/` | `36` `.cpp` suites + runners/mocks | Includes `run_all_tests.ps1`, `build_and_test.ps1`, `Arduino.h`, `ArduinoMock.h` |

---

## 4. Test Scripts, Key Checkers & GitHub Workflows Synchronized

- Updated [run_all_tests.ps1](file:///c:/Users/panka/OneDrive/Desktop/PS/MSCB_SmartPole_System_R1/Tests/run_all_tests.ps1) and [build_and_test.ps1](file:///c:/Users/panka/OneDrive/Desktop/PS/MSCB_SmartPole_System_R1/Tests/build_and_test.ps1) to compile all new Gateway modules (`GwAuditLog.cpp`, `GwCommandTargetResolver.cpp`, `GwCommandEngine.cpp`, `GwTgParser.cpp`, `GwTgMenuBuilder.cpp`, `GwTgOutbox.cpp`, `GwTgScreens.cpp`) and fixed the `$tempBinDir` premature deletion bug inside `build_and_test.ps1`.
- Updated [r3-2-2-registration-telegram.yml](file:///c:/Users/panka/OneDrive/Desktop/PS/.github/workflows/r3-2-2-registration-telegram.yml) & [r3-2-2-verification.yml](file:///c:/Users/panka/OneDrive/Desktop/PS/.github/workflows/r3-2-2-verification.yml) and created [r3-4-verification.yml](file:///c:/Users/panka/OneDrive/Desktop/PS/.github/workflows/r3-4-verification.yml) to execute the R3.4 C++ suites, verify `Sender/` & `Resivers/` purity against `65cccfa7`, and run `arduino-cli` firmware builds for both ESP32 and ESP32-S3.
- Updated root [README.md](file:///c:/Users/panka/OneDrive/Desktop/PS/README.md) with R3.4 architecture and legacy-archive navigation.
