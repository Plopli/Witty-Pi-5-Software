# Fork Overview — `Witty-Pi-5-Software` (`@Plopli` `plopli/v5.4`)

This branch builds on upstream [`uugear/Witty-Pi-5-Software`](https://github.com/uugear/Witty-Pi-5-Software) `v5.4.0` (`3330b61`) with reliability hardening, a read/write NDJSON Unix-socket daemon architecture (`wp5d`), a scriptable CLI (`wp5ctl`), NTP-aware RTC synchronization, extended firmware auto-detection, an ASan/LSan/UBSan test harness, and clean Debian `arm64` packaging.

> **Upstream Compatibility:** All changes are **100% backwards compatible with stock unmodified Witty Pi 5 v1.8 firmware**. Extended protocol features (`0x39–0x3A`, `0x48–0x4F`, `0xA661–0xA964`, `0xB065–0xB66B`) are auto-detected at runtime via `I2C_EXT_MAGIC` (`0x48 == 0xA5`) and `I2C_EXT_CAPS` (`0x49`) and transparently fall back to stock v1.8 behavior when absent. Small, targeted bug-fix PRs will be submitted upstream directly off `upstream/main`.

---

## Summary of Changes

### 1. Bug Fixes & Reliability Hardening
- **`wp5lib.c`:**
  - Decode RX8025 one-hot `WEEKDAY` bitmask in `get_rtc_time()` and retry across `SEC` rollover boundaries.
  - Validate real calendar dates (including leap years) in `is_time_valid()`.
  - Retry transient I2C NACKs on unvalidated writes (keeping `i2c_get_once()` strictly single-shot).
  - Hold a single outer `lock_file()` scope across multi-register reads, alarm setters/clearers, admin commands, and stream sequences.
  - NUL-terminate `/proc/device-tree/model` reads and clear `-Wsign-compare` warnings.
- **`wp5d.c`:**
  - Parse `--poweroff` / `--reboot` *before* PID file checks so shutdown notifications do not kill the running daemon via `SIGINT`.
  - Add async-signal-safe `sigaction()` handling for both `SIGINT` and `SIGTERM`, clean PID file removal on exit, and reuse a single I2C file descriptor.
  - Validate `I2C_FW_ID` reads and guard `cur_model` against transient glitches so errors never clear a connected device or re-run boot sync.
- **`wp5.c` & `wp5ops.c`:**
  - Fix `ADJ_IOUT` 10× display scaling (`/ 1000.0f`), strict `0/1/2` temperature action parsing, and `0666` app lock mode.
  - Report accurate `EIO` diagnostics on mid-stream download or CRC failures instead of `"OK"`.
- **`wp5proto.c`:**
  - Handle large NDJSON responses exceeding `AF_UNIX` `SO_SNDBUF` with bounded `EAGAIN`/`POLLOUT` retries (`10 s` deadline) and `MSG_PEEK` buffered reads.
  - Raise default `log.download` and `log.tail` RPC timeouts to `180 s` (`--timeout` still overrides).

### 2. NDJSON Unix-Socket `wp5d` Architecture & `SO_PEERCRED` Auth
- **`wp5ops.{h,c}`:** UI-free status snapshots, 22-key config table with range/firmware/model/capability gating, CRC-8 file transfers, and named admin operations.
- **`wp5proto.{h,c}`:** Dependency-free RFC 4648 base64, dynamic JSON builder/parser, bounded NDJSON framing (`64 KiB` request / `4 MiB` response), and canonical error codes.
- **`wp5d_api.{h,c}` & `wp5d.c`:** Single-threaded `poll()` Unix-socket server (`/run/wp5d/wp5d.sock`, mode `0666`) with `SO_PEERCRED` write-group authorization (`root` or `wittypi` group; configurable via `--write-group` / `WP5D_WRITE_GROUP`).
- All **31 RPC methods** (12 read-only, 19 mutating) are documented in [docs/API.md](./docs/API.md).

### 3. `wp5ctl` Non-Interactive CLI & Interactive `wp5` RPC Mode
- **`wp5ctl.c`:** Scriptable C11 CLI communicating strictly over `wp5rpc` (zero direct I2C access), covering all 31 RPC methods with `--socket`, `--timeout`, `--json`, and exit codes `0` / `1` / `2`.
- **`wp5.c`:** Routes the interactive menu through `wp5rpc` by default (avoiding direct I2C contention with `wp5d`), with an explicit emergency `sudo wp5 --direct` fallback.
- **`wp5d --poweroff` / `--reboot`:** Uses socket-first `power.notify`, falling back automatically to direct I2C only when the daemon socket is unavailable during late shutdown.

### 4. NTP-Aware RTC Synchronization
- Uses Linux `adjtimex()` (plus host year `2025..2099` guard) to drive:
  - **Boot sync:** `rtc_to_system()` when offline with valid RTC; drift-checked `system_to_rtc()` when already NTP-synced.
  - **Post-NTP catch-up** once `adjtimex()` locks.
  - **Periodic DST-safe drift checks** (`--rtc-sync-interval`, default `21600 s`; `--rtc-drift-threshold`, default `2 s`; `60 s` retry backoff).
  - **Best-effort shutdown/reboot `system_to_rtc()`** before writing `0x47 = 2|3` (warnings never block poweroff/reboot).

### 5. Extended Firmware Auto-Detection (`0x48–0x4F`)
- Automatically probes `I2C_EXT_MAGIC` (`0x48 == 0xA5`) and `I2C_EXT_CAPS` (`0x49`):
  - **Log extensions (`WP5_CAP_LOG_EXT`):** `log.live` (`0xA661` RAM snapshot), `log.tail` (`0xA762` flash tail), and `log.truncate` (`0xA863`).
  - **Transfer extensions (`WP5_CAP_TRANSFER_EXT`):** transparent `0xA964` chunk-resend recovery (up to 3 retries) and length-prefixed `0x4F` burst uploads (up to `32` B/msg).
  - **Telemetry & config extensions (`WP5_CAP_TELEMETRY_EXT`):** `ext_telemetry` (`0x4B–0x4D`: `rpi_3v3_present`, `hw_watchdog_reboot`, `vin_recoverable`, `usb_msc_mounted`, `failover_count`, `watchdog_resets`) plus config keys `low_voltage_debounce` (`0x39`) and `early_power_cut` (`0x3A`).
  - **Live OTA extensions (`WP5_CAP_OTA_EXT`):** `firmware.info` and `firmware.ota_{begin,write_page,verify,apply,commit,abort}` (`0xB065–0xB66B`).
- On stock v1.8 firmware, extended RPCs/config keys cleanly return `ENOSYS`, `ext_telemetry` is `null` / omitted, and transfers use legacy single-attempt downloads and single-byte `0x43` uploads.

### 6. Live Zero-Downtime I2C OTA (`wp5ctl firmware`)
- **Validation & crypto (`wp5ota.{h,c}`):** Dependency-free FIPS 180-4 SHA-256 and IEEE 802.3 CRC-32; `.bin`/`.uf2` loader that accepts contiguous `rp2350-arm-s` (`0xE48BFF59`) payloads (skipping the Pico SDK RP2350-E10 errata dummy block at `0x10FFFF00`), rejects `absolute` (`0xE48BFF57`) factory/partition-table UF2s with USB BOOTSEL guidance, checks Cortex-M33 vector table + RP2350 `IMAGE_DEF` (`0xFFFFDED3`) / TBYB (`0x8000`) flags, and blocks mismatched board images (`"Witty Pi 5 HAT+"` `0x51` vs `"Witty Pi 5 Mini"` `0x52`) before touching flash.
- **Transport & daemon coordination (`wp5ops`, `wp5d_api`, `wp5d`, `wp5rpc`):** Streams 4 KiB pages over raw binary `0x4F` bursts with per-page CRC-32 and up to 3 retries, pauses periodic RTC sync during active OTA (`65 s` inactivity auto-clear), applies a `2 s` background poll grace window across the RP2350 warm reboot, and refreshes cached `fw_version` / `cur_model` immediately when post-OTA `firmware.info` or `firmware.ota_commit` succeeds.
- **CLI workflow:** `wp5ctl firmware {status|update|commit|abort}` supports `--allow-non-tbyb`, `--stage-only`, `--no-commit`, clean `SIGINT`/`SIGTERM` abort, and automatic post-apply polling (`500 ms` initial wait, then `250 ms` up to `10 s`).
- **Hardware verification:** Verified on physical **Raspberry Pi 3 + Witty Pi 5 HAT+** — live `.bin` (`B → A`) and `.uf2` (`A → B`) updates completed in **`15.59 s`** with continuous Pi uptime and zero `dmesg` errors; `--no-commit` triggered glitch-free **`15 s` TBYB auto-rollback** (`B → A`) with zero Pi reboot; board-mismatch (`0x52` on `0x51`) and factory UF2 (`0xE48BFF57`) guards blocked unsafe images prior to flashing.

### 7. Host Test Harness & Debian `arm64` Packaging
- **9-suite ASan/LSan/UBSan test harness (`make test`):** `test_dst`, `test_wp5ota`, `test_wp5lib`, `test_wp5d`, `test_wp5ops`, `test_wp5proto`, `test_wp5rpc`, `test_wp5ctl`, and `test_wp5`, backed by an in-process virtual Witty Pi 5 RP2350 emulator (`tests/mock_wp5.c`). All compile cleanly under `-std=gnu11 -Wall -Wextra -Werror`.
- **Hardened `arm64` `.deb` packaging (`make debpkg`):** Packages `wp5`, `wp5d`, and `wp5ctl` (`0755`, `root/root`), creates the `wittypi` system group in `postinst`, installs `/etc/default/wp5d` and `/etc/logrotate.d/wp5d` as conffiles, adds guarded `prerm`/`postrm` lifecycle scripts, and stages under `/tmp` without mutating tracked `debpkg/DEBIAN/control`.

---

## Companion Repositories

- [Witty-Pi-5-Firmware (`@Plopli` fork)](https://github.com/Plopli/Witty-Pi-5-Firmware) — RP2350 firmware hardening, A/B live I2C OTA (`0xB065–0xB66B`), and backwards-compatible I2C protocol extensions (`0x39–0x3A`, `0x48–0x4F`, `0xA661–0xA964`).
- [witty-pi-5-exporter](https://github.com/Plopli/witty-pi-5-exporter) — Standalone zero-dependency Go Prometheus exporter reading exclusively from `/run/wp5d/wp5d.sock`.

---

## AI-Assisted Development Disclosure

This fork was developed via an **AI-assisted, human-directed workflow** (Gemini / Antigravity) under the technical direction of a human engineer (`@Plopli`):
- **Human-owned:** architecture, protocol design, hardware root-cause analysis, line-by-line review, and live physical testing on Raspberry Pi + Witty Pi 5 hardware.
- **AI-assisted:** implementation drafting, host-side mock/unit test generation, and documentation.
