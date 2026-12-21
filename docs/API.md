# Witty Pi 5 Daemon (`wp5d`) — NDJSON Unix-Socket API (`docs/API.md`)

Phase 3A adds a dependency-free **Newline-Delimited JSON (NDJSON)** RPC server directly into `wp5d` over a POSIX `AF_UNIX` `SOCK_STREAM` socket, backed by `SO_PEERCRED` write-group authorization. All hardware access (`wp5ops`, `wp5lib`, `wp5dst`) stays serialized inside the single-threaded `poll()` loop of `wp5d`.

---

## 1. Transport, Socket Path & Limits

| Setting | Default / Value | Override |
| :--- | :--- | :--- |
| **Socket path** | `/run/wp5d/wp5d.sock` | CLI `--socket <path>` > env `WP5D_SOCKET` |
| **Socket type** | `AF_UNIX`, `SOCK_STREAM` | — |
| **Socket file mode** | `0666` (all local users may connect) | — |
| **Parent directory** | Created best-effort (`0755`) if missing | — |
| **Framing** | One UTF-8 JSON object per line, terminated by `\n` | — |
| **Max request line** | `65536` bytes (`64 KiB`, `WP5_PROTO_MAX_REQ_BYTES`) | Oversized line returns `EMSGSIZE` and closes client |
| **Max response line** | `4194304` bytes (`4 MiB`, `WP5_PROTO_MAX_RESP_BYTES`) | — |
| **Max concurrent clients** | `16` (`WP5D_MAX_CLIENTS`) | Extra clients receive `EBUSY` and are closed |
| **Idle client timeout** | `30000` ms (`WP5D_CLIENT_IDLE_TIMEOUT_MS`) | Closed cleanly |
| **Non-blocking write timeout** | `10000` ms (`WP5_PROTO_WRITE_TIMEOUT_MS`) | Retries `EAGAIN`/`EWOULDBLOCK` via `poll(POLLOUT)` for responses larger than `SO_SNDBUF` (verified with `256 KiB` raw / `~350 KiB` base64 JSON) |
| **Default RPC client timeout** | `5000` ms (`WP5RPC_DEFAULT_TIMEOUT_MS`); `180000` ms for `log.download` and `log.tail` (`WP5RPC_LOG_DOWNLOAD_TIMEOUT_MS`) | `timeout_ms` argument to `wp5rpc_call()` |

On clean shutdown (`SIGINT` or `SIGTERM`), `wp5d` closes all client connections, closes the listening socket, unlinks the socket file, and removes `/run/wp5d.pid` only if it still contains its own PID. When replacing an existing instance on startup, `wp5d` waits up to `2000` ms (`50` ms `nanosleep` poll) for the signalled prior process to exit before writing the new PID file.

---

## 2. Access Control (`SO_PEERCRED` + Write Group)

Because the socket file mode is `0666`, every local user can connect and invoke **read-only** methods. **Mutating** methods are authorized per connection via kernel `SO_PEERCRED` (`uid`, `gid`, `pid`):

1. **`uid == 0` (`root`)** is always allowed.
2. Otherwise, if a write group is enabled, the peer is allowed if:
   - Peer's primary `gid == write_gid`, **or**
   - Peer's `uid` belongs to `write_gid` as a **supplementary group** (checked via `getpwuid_r()` + `getgrouplist()`).
3. Otherwise the request is rejected with `EACCES` (`"Write permission denied"`).

### Write-Group Resolution Precedence

`wp5d` resolves the write group at startup before opening the socket (`wp5d_auth_resolve_write_group()`):

1. CLI flag `--write-group <spec>` (highest priority)
2. Environment variable `WP5D_WRITE_GROUP=<spec>`
3. If neither is set: auto-detect Linux group `wittypi` if it exists; otherwise **root-only**
4. Special values:
   - `none` or `root` (case-insensitive) — disable non-root writes (root-only)
   - Digits only (e.g., `1234`) — numeric GID (accepted directly)
   - Any other string — resolved via `getgrnam()`. **Fails fast on startup** (`ENOENT`, non-zero exit) if the explicitly configured group name does not exist.

---

## 3. Envelopes & Error Codes

### Request Envelope

```json
{"id":1,"method":"status.get","params":{"fresh":true}}
```

- `id` (optional): any JSON value (number, string, null); echoed verbatim in the response.
- `method` (required): string naming one of the 31 RPC methods below.
- `params` (optional): JSON object (or `null` / omitted, treated as `{}`).

### Success Response

```json
{"id":1,"ok":true,"result":{...}}
```

### Error Response

```json
{"id":1,"ok":false,"error":{"code":"EACCES","message":"Write permission denied"}}
```

### Canonical Error Codes (`wp5proto.c`)

| Code | Errno | Meaning |
| :--- | :--- | :--- |
| `EINVAL` | `EINVAL` | Malformed JSON, missing/invalid parameters, invalid base64, invalid filename/packet |
| `EACCES` | `EACCES` / `EPERM` | Mutating method rejected by `SO_PEERCRED` write-group policy |
| `ENOENT` | `ENOENT` | Unknown config key, unknown admin op, or remote file not found |
| `EBUSY` | `EBUSY` | Too many concurrent clients (`> 16`) or cannot delete active schedule script |
| `ENOSYS` | `ENOSYS` / `ENOTSUP` | Unknown RPC `method`, or extended firmware capability/config key not supported by the attached device/firmware (e.g., stock v1.8) |
| `EMSGSIZE` | `EMSGSIZE` | Request line exceeds `64 KiB` or uploaded file exceeds firmware limit (`4000` bytes) |
| `ETIMEDOUT` | `ETIMEDOUT` | Admin command busy wait timed out (`8000` ms) |
| `EIO` | `EIO` | I2C error, RTC sync failure, or other device/OS I/O error |

---

## 4. Method Reference (31 Methods)

### 4.1 Read-Only Methods (`requires_write = false`, 11 methods)

| Method | `params` | `result` |
| :--- | :--- | :--- |
| `daemon.ping` | `{}` | `{"version":"5.4.0","pid":123,"connected":true,"model":"Witty Pi 5","fw_version":"1.8","ext_caps":7,"ntp_synced":true,"last_rtc_sync_epoch":1797764400}` (`fw_version` and `last_rtc_sync_epoch` may be `null`; additive `ext_caps` is `0` on stock v1.8) |
| `status.get` | `{"fresh":bool}` (default `false`; returns cached 1 s snapshot unless `true`) | Full `Wp5StatusSnapshot` object including additive `ext_caps` and `ext_telemetry` (`null` on stock v1.8; see example below) |
| `rtc.get` | `{}` | `{"valid":bool,"rtc_time":{"year":2026,"month":12,"day":20,"hour":10,"minute":0,"second":0,"wday":0}}` |
| `alarm.get` | `{}` | `{"startup":{"valid":bool,"day":int,"hour":int,"minute":int,"second":int},"shutdown":{...}}` |
| `config.get` | `{}` or `{"key":"<name>"}` | Without `key`: object mapping all readable keys to values (omits unsupported keys). With `key`: `{"key":"<name>","value":<int\|float>}` |
| `dst.get` | `{}` | `{"enabled":bool,"offset_minutes":int,"fixed_date":bool,"applied":bool,"begin":{...},"end":{...}}` |
| `schedule.list` | `{}` | `{"files":["foo.wpi",...]}` |
| `schedule.download` | `{"filename":"foo.wpi"}` | `{"filename":"foo.wpi","bytes":int,"content_base64":"..."}` |
| `log.download` | `{"filename":"WittyPi5.log"}` (optional; defaults to `"WittyPi5.log"`) | `{"filename":"WittyPi5.log","bytes":int,"content_base64":"..."}` |
| `log.live` | `{}` | `{"bytes":int,"content_base64":"..."}` (RAM ring-buffer snapshot via `0xA661`; requires `WP5_CAP_LOG_EXT`, `ENOSYS` on stock v1.8; default timeout `20000` ms) |
| `log.tail` | `{"kb":0..255}` (optional; defaults to `8` KiB) | `{"kb":int,"bytes":int,"content_base64":"..."}` (flash log tail via `0xA762`; requires `WP5_CAP_LOG_EXT`, `ENOSYS` on stock v1.8; default timeout `180000` ms) |

### 4.2 Mutating Methods (`requires_write = true`, 13 methods)

| Method | `params` | `result` |
| :--- | :--- | :--- |
| `rtc.sync` | `{"direction":"to-rtc"\|"to-sys"\|"network"}` | `{"synced":true}` |
| `alarm.set` | `{"which":"startup"\|"shutdown","day":1..31,"hour":0..23,"minute":0..59,"second":0..59}` | `{"set":true}` |
| `alarm.clear` | `{"which":"startup"\|"shutdown"\|"both"}` | `{"cleared":true}` |
| `config.set` | `{"key":"<name>","value":<int\|float>}` | `{"key":"<name>","value":<int\|float>}` |
| `dst.set` | `{"preset":"cet"\|"wet"\|"eet"\|"us"}` **or** `{"offset_minutes":1..127,"fixed_date":bool,"begin":{...},"end":{...}}` | `{"enabled":true}` |
| `dst.disable` | `{}` | `{"enabled":false}` |
| `schedule.upload` | `{"filename":"foo.wpi","content_base64":"..."}` (ext `.wpi`/`.act`/`.skd`, `<= 4000` bytes, no `<`/`\|`/`>`/`\0`; auto-uses `0x4F` burst upload on extended firmware, falls back to legacy `0x43` on stock v1.8) | `{"filename":"foo.wpi","bytes":int}` |
| `schedule.activate` | `{"filename":"foo.wpi"}` | `{"activated":"foo.wpi"}` |
| `schedule.delete` | `{"filename":"foo.wpi"}` | `{"deleted":"foo.wpi"}` |
| `schedule.purge` | `{}` | `{"purged":true}` |
| `log.truncate` | `{}` | `{"truncated":true}` (truncates `/log/WittyPi5.log` and removes `.1` via `0xA863`; requires `WP5_CAP_LOG_EXT`, `ENOSYS` on stock v1.8; default timeout `20000` ms) |
| `admin.exec` | `{"op":"<op_name>"}` (see table below) | `{"op":"<op_name>","admin_status":int}` |
| `power.notify` | `{"action":"poweroff"\|"reboot"}` | `{"action":"poweroff"\|"reboot","code":2\|3}` |

For `dst.set` custom rules:
- When `fixed_date == false`: `begin`/`end` use `{"month":1..12,"week":0..5,"weekday":0..6,"hour":0..23,"minute":0..59}` (`week=0` means last week).
- When `fixed_date == true`: `begin`/`end` use `{"month":1..12,"date":1..31,"hour":0..23,"minute":0..59}`.

*(Every mutating method that affects device state invalidates `wp5d`'s cached status snapshot so the next `status.get` refreshes from hardware.)*

### 4.3 Canonical Config Keys (`wp5ops.c`, 22 keys)

| Key | Register | Type | Range | Gating |
| :--- | :--- | :--- | :--- | :--- |
| `default_state` | `I2C_CONF_DEFAULT_ON_DELAY` | int | `0..255` | — |
| `power_cut_delay` | `I2C_CONF_POWER_CUT_DELAY` | int | `0..255` | — |
| `pulse_interval` | `I2C_CONF_PULSE_INTERVAL` | int | `0..255` | — |
| `led_pulse_width` | `I2C_CONF_BLINK_LED` | int | `0..255` | — |
| `dummy_load_width` | `I2C_CONF_DUMMY_LOAD` | int | `0..255` | — |
| `adj_vusb` | `I2C_CONF_ADJ_VUSB` | int (signed) | `-127..127` | — |
| `adj_vin` | `I2C_CONF_ADJ_VIN` | int (signed) | `-127..127` | — |
| `adj_vout` | `I2C_CONF_ADJ_VOUT` | int (signed) | `-127..127` | — |
| `adj_iout` | `I2C_CONF_ADJ_IOUT` | int (signed) | `-127..127` | — |
| `ps_priority` | `I2C_CONF_PS_PRIORITY` | int | `0..1` | — |
| `watchdog` | `I2C_CONF_WATCHDOG` | int | `0..255` | — |
| `log_to_file` | `I2C_CONF_LOG_TO_FILE` | int | `0..1` | — |
| `low_voltage_threshold` | `I2C_CONF_LOW_VOLTAGE` | float | `0.0..25.0` (raw `0..250`) | Model-checked in `wp5ops.c` |
| `recovery_voltage_threshold` | `I2C_CONF_RECOVERY_VOLTAGE` | float | `0.0..25.0` (raw `0..250`) | Model-checked in `wp5ops.c` |
| `over_temp_action` | `I2C_CONF_OVER_TEMP_ACTION` | int | `0..2` | `0=None, 1=Startup, 2=Shutdown` |
| `over_temp_point` | `I2C_CONF_OVER_TEMP_POINT` | int (signed) | `-30..80` | — |
| `below_temp_action` | `I2C_CONF_BELOW_TEMP_ACTION` | int | `0..2` | `0=None, 1=Startup, 2=Shutdown` |
| `below_temp_point` | `I2C_CONF_BELOW_TEMP_POINT` | int (signed) | `-30..80` | — |
| `vin_hot_standby` | `I2C_CONF_VIN_HOT_STANDBY` | int | `0..1` | fw `>= 1.5`, non-Mini |
| `voltage_confirm_count` | `I2C_CONF_VOLTAGE_CONFIRM_COUNT` | int | `0..5` | fw `>= 1.8` |
| `low_voltage_debounce` | `I2C_CONF_LOW_VOLTAGE_DEBOUNCE` (`0x39`) | int | `0..60` | `WP5_CAP_TELEMETRY_EXT` (`ENOSYS` & omitted from `config.get {}` on stock v1.8) |
| `early_power_cut` | `I2C_CONF_EARLY_POWER_CUT` (`0x3A`) | int | `0..1` | `WP5_CAP_TELEMETRY_EXT` (`ENOSYS` & omitted from `config.get {}` on stock v1.8) |

### 4.4 `admin.exec` Operation Names (10 ops)

`sync_conf`, `save_log`, `reset_conf`, `reset_rtc`, `purge_script`, `eeprom_wp_on`, `eeprom_wp_off`, `format_disk`, `load_script`, `print_product_info`.

---

## 5. `socat` / `jq` Examples

### Ping Daemon
```bash
echo '{"id":1,"method":"daemon.ping"}' | socat - UNIX-CONNECT:/run/wp5d/wp5d.sock | jq
```
```json
{
  "id": 1,
  "ok": true,
  "result": {
    "version": "5.4.0",
    "pid": 842,
    "connected": true,
    "model": "Witty Pi 5",
    "fw_version": "1.8",
    "ext_caps": 7,
    "ntp_synced": true,
    "last_rtc_sync_epoch": 1797764400
  }
}
```

### Read Fresh Status Snapshot
```bash
echo '{"id":2,"method":"status.get","params":{"fresh":true}}' | socat - UNIX-CONNECT:/run/wp5d/wp5d.sock | jq
```
```json
{
  "id": 2,
  "ok": true,
  "result": {
    "model": "Witty Pi 5",
    "model_id": 1,
    "fw_version": "1.8",
    "temperature_c": 24.500,
    "power_mode": 0,
    "vusb_v": 5.020,
    "vin_v": 12.010,
    "vout_v": 5.050,
    "iout_a": 0.480,
    "rpi_state": 1,
    "startup_reason": "Button",
    "shutdown_reason": "None",
    "script_in_use": false,
    "rtc_valid": true,
    "rtc_time": {"year":2026,"month":12,"day":20,"hour":10,"minute":0,"second":0,"wday":0},
    "dst": {"enabled":true,"offset_minutes":60,"fixed_date":false,"applied":false,"begin":{"month":3,"week":0,"weekday":0,"hour":2,"minute":0},"end":{"month":10,"week":0,"weekday":0,"hour":3,"minute":0}},
    "startup_alarm": {"valid":false,"day":0,"hour":0,"minute":0,"second":0},
    "shutdown_alarm": {"valid":false,"day":0,"hour":0,"minute":0,"second":0},
    "ext_caps": 7,
    "ext_telemetry": {
      "rpi_3v3_present": true,
      "hw_watchdog_reboot": false,
      "vin_recoverable": false,
      "usb_msc_mounted": false,
      "failover_count": 0,
      "watchdog_resets": 0
    }
  }
}
```

### Set Config Key (requires root or write-group membership)
```bash
echo '{"id":3,"method":"config.set","params":{"key":"power_cut_delay","value":5}}' \
  | socat - UNIX-CONNECT:/run/wp5d/wp5d.sock | jq
```
```json
{"id":3,"ok":true,"result":{"key":"power_cut_delay","value":5}}
```

### Upload & Activate Schedule Script
```bash
B64="$(base64 -w0 my_schedule.wpi)"
printf '{"id":4,"method":"schedule.upload","params":{"filename":"my_schedule.wpi","content_base64":"%s"}}\n' "$B64" \
  | socat - UNIX-CONNECT:/run/wp5d/wp5d.sock | jq
echo '{"id":5,"method":"schedule.activate","params":{"filename":"my_schedule.wpi"}}' \
  | socat - UNIX-CONNECT:/run/wp5d/wp5d.sock | jq
```

### Download Log File
```bash
echo '{"id":6,"method":"log.download"}' \
  | socat - UNIX-CONNECT:/run/wp5d/wp5d.sock \
  | jq -r '.result.content_base64' | base64 -d > WittyPi5.log
```

### Unprivileged Write Rejection
```bash
echo '{"id":7,"method":"alarm.clear","params":{"which":"both"}}' \
  | socat - UNIX-CONNECT:/run/wp5d/wp5d.sock | jq
```
```json
{"id":7,"ok":false,"error":{"code":"EACCES","message":"Write permission denied"}}
```

---

## 6. Poweroff / Reboot Socket-First Behavior

`wp5d --poweroff` and `wp5d --reboot`:
1. First attempt `wp5rpc_notify_power()` over the configured socket path (`--socket` / `WP5D_SOCKET` / `/run/wp5d/wp5d.sock`) so a live `wp5d` serializes the `0x47 = 2|3` write cleanly.
2. Only on a **transport error** (socket missing, refused, or daemon unavailable during late systemd shutdown), fall back automatically to direct I2C `i2c_set(-1, I2C_ADMIN_SHUTDOWN, 2|3)` (performing a best-effort `system_to_rtc()` first if NTP-synced).

---

## 7. `wp5d` NTP-Aware RTC Sync (Phase 3B)

`wp5d` checks system clock synchronization with Linux `adjtimex()` (`rc >= 0 && rc != TIME_ERROR && (tx.status & STA_UNSYNC) == 0`) **and** verifies host year is in `2025..2099`.

### Configuration Options

| CLI Flag | Env Var | Default | Notes |
| :--- | :--- | :--- | :--- |
| `--rtc-sync-interval <sec>` | `WP5D_RTC_SYNC_INTERVAL` | `21600` (6 h) | `0` disables periodic drift checks |
| `--rtc-drift-threshold <sec>` | `WP5D_RTC_DRIFT_THRESHOLD` | `2` | Must be `>= 1` |

Precedence: CLI flag > env var > default. Failed `system_to_rtc()` writes or ambiguous DST/I/O windows apply a `60` s retry backoff (`WP5D_RTC_SYNC_RETRY_BACKOFF_MS`).

### Lifecycle Policy
- **Boot (`MODEL_UNKNOWN → connected`):**
  - Valid RTC + NOT NTP-synced → `rtc_to_system()` (offline boot recovery).
  - Valid RTC + NTP already synced → never clobbers NTP; compares UTC drift and calls `system_to_rtc()` if `|sys - rtc| >= threshold`.
  - Invalid RTC + NTP synced → immediate `system_to_rtc()`.
  - Invalid RTC + NOT NTP-synced → defers sync until NTP locks.
- **Post-NTP catch-up:** Once `adjtimex()` reports synced, runs `system_to_rtc()` if RTC is invalid or drifted `>= threshold`.
- **Periodic drift check:** Every `rtc_sync_interval` seconds while NTP-synced, reads RTC + `DST_APPLIED` (`0x35`) safely (skipping ±60 s around DST boundaries, mid-read flips, or ambiguous fall-back hours) and calls `system_to_rtc()` if drifted `>= threshold`.
- **Shutdown / reboot:** Both `power.notify` and the direct-I2C `--poweroff`/`--reboot` fallback run a best-effort `system_to_rtc()` when NTP-synced before writing `0x47 = 2|3`. Failures log a warning and **never** block writing `0x47`.

---

## 8. `wp5ctl` Non-Interactive CLI (Phase 3B)

`wp5ctl` is a scriptable C11 CLI communicating strictly over `wp5rpc` (zero direct I2C access).

### Global Flags & Exit Codes
- Flags (accepted before or after subcommand): `--socket <path>`, `--timeout <ms>` (default `5000` ms fast / `20000` ms slow ops including `log.live` & `log.truncate` / `180000` ms `log.download` & `log.tail`), `--json`, `-h`/`--help`, `-V`/`--version`.
- Exit codes: **`0`** success, **`1`** RPC/I/O/permission error (`[<CODE>] <message>` on `stderr`, or JSON error with `--json`), **`2`** invalid CLI arguments/usage.

### Subcommands (All 31 RPC Methods)
- `wp5ctl ping` → `daemon.ping`
- `wp5ctl status [--fresh]` → `status.get` (prints `Telemetry: 3v3=... hw_wdt_reboot=... vin_recoverable=... usb_msc=... failovers=... wdt_resets=...` when `ext_telemetry` is present; omitted on stock v1.8)
- `wp5ctl rtc get` → `rtc.get`
- `wp5ctl rtc sync {to-rtc|to-sys|network}` → `rtc.sync`
- `wp5ctl alarm get` → `alarm.get`
- `wp5ctl alarm set {startup|shutdown} <day> <HH:MM:SS|hour min sec>` → `alarm.set`
- `wp5ctl alarm clear {startup|shutdown|both}` → `alarm.clear`
- `wp5ctl config get [<key>]` → `config.get`
- `wp5ctl config set <key> <value>` → `config.set`
- `wp5ctl dst get` → `dst.get`
- `wp5ctl dst disable` → `dst.disable`
- `wp5ctl dst set preset {cet|wet|eet|us}` → `dst.set`
- `wp5ctl dst set custom --offset <1..127> --begin <spec> --end <spec> [--fixed-date]` → `dst.set`
  - Week spec: `M:W:D:HH:MM` (`W`: `0`=last, `1..5`=nth; `D`: `0`=Sun..`6`=Sat)
  - Fixed-date spec (`--fixed-date`): `M:DD:HH:MM`
- `wp5ctl schedule list` → `schedule.list`
- `wp5ctl schedule upload <local-path> [--name <remote-name>] [--activate]` → `schedule.upload` (+ `schedule.activate`)
- `wp5ctl schedule activate <filename>` → `schedule.activate`
- `wp5ctl schedule download <filename> [-o <path>]` → `schedule.download` (raw bytes to file or `stdout`)
- `wp5ctl schedule delete <filename>` → `schedule.delete`
- `wp5ctl schedule purge` → `schedule.purge`
- `wp5ctl log download [<filename>] [-o <path>]` → `log.download` (defaults to `WittyPi5.log`, `180000` ms timeout unless `--timeout` is passed)
- `wp5ctl log live [-o <path>]` → `log.live` (RAM ring-buffer snapshot, raw bytes to file or `stdout`, `20000` ms default timeout)
- `wp5ctl log tail [--kb <1..255>] [-o <path>]` → `log.tail` (defaults to `8` KiB, raw bytes to file or `stdout`, `180000` ms default timeout)
- `wp5ctl log truncate` → `log.truncate` (truncates `/log/WittyPi5.log` and removes `.1`; requires write permission)
- `wp5ctl admin <op>` → `admin.exec` (validates against the 10 ops above)
- `wp5ctl power notify {poweroff|reboot}` → `power.notify`
- `wp5ctl firmware status` → `firmware.info` (plus `daemon.ping` for fw version)
- `wp5ctl firmware update <image.bin|image.uf2> [--allow-non-tbyb] [--stage-only] [--no-commit]` → validates `.bin`/`.uf2` (rejects `absolute` factory/partition-table UF2s, skips RP2350-E10 dummy block, checks `IMAGE_DEF`/TBYB bit and embedded product string vs target board), streams 4 KiB pages via `firmware.ota_begin` → `firmware.ota_write_page` (auto-aborts cleanly on `SIGINT`/`SIGTERM` or error) → `firmware.ota_verify` → `firmware.ota_apply` → polls target slot → `firmware.ota_commit`
- `wp5ctl firmware commit` → `firmware.ota_commit` (permanent commit via BootROM `explicit_buy`; idempotent)
- `wp5ctl firmware abort` → `firmware.ota_abort` (cancels active OTA session)

### Examples
```bash
wp5ctl --json status --fresh | jq '.temperature_c, .vout_v'
wp5ctl config set power_cut_delay 5
wp5ctl alarm set startup 15 08:30:00
wp5ctl dst set custom --offset 60 --begin 3:0:0:02:00 --end 10:0:0:03:00
wp5ctl schedule upload ./night.wpi --activate
wp5ctl log download -o ./WittyPi5.log
wp5ctl firmware status
wp5ctl firmware update ./wp5fw_hat_plus_ota.uf2
```

### Live A/B I2C OTA RPC Methods (`firmware.*`, Requires `WP5_CAP_OTA_EXT` = `0x08`)

On stock v1.8 or pre-OTA extended firmware (`ext_caps = 0x07`), all 7 `firmware.*` methods return `ENOSYS`.

| Method | Auth | Params | Result / Notes |
| :--- | :--- | :--- | :--- |
| `firmware.info` | RO | `{}` | `{"partitioned":bool,"active_slot":int,"target_slot":int,"tbyb_pending":bool,"slot_size":int,"product_id":int,"ota_state":str,"written_pages":int,"total_pages":int,"ext_caps":int}` |
| `firmware.ota_begin` | RW | `{"product_id":0..255,"image_size":256..1011712,"sha256":"<64-hex>","require_tbyb":bool}` | `{"started":true}`. Pauses periodic background RTC sync (`ota_active`, auto-cleared after `65` s inactivity). |
| `firmware.ota_write_page` | RW | `{"page_index":0..255,"data_b64":"<base64>"}` | `{"page_index":int,"bytes":int}`. Decoded length `1..4096`; up to 3 burst-upload retries per page in `wp5ops`. |
| `firmware.ota_verify` | RW | `{}` | `{"verified":true}` (`15000` ms default client timeout). |
| `firmware.ota_apply` | RW | `{}` | `{"applied":true}`. Clears `ota_active` and arms a `2000` ms background-poll grace window across the RP2350 BootROM warm reboot. |
| `firmware.ota_commit` | RW | `{}` | Updated `firmware.info` JSON (refreshes cached status). |
| `firmware.ota_abort` | RW | `{}` | `{"aborted":true}`. Clears `ota_active`. |

---

## 9. Interactive `wp5` RPC Mode & Emergency `--direct` Fallback (Phase 3C)

As of Phase 3C, the interactive `wp5` menu routes all operations through `wp5rpc` by default:

- **Default RPC mode:** connects to `WP5D_SOCKET` / `/run/wp5d/wp5d.sock` (or `--socket <path>`), does **not** take `/var/lock/wittypi5_app.lock`, and verifies connectivity via `daemon.ping`. If `wp5d` is unreachable, `wp5` exits non-zero with an actionable error instead of silently touching `/dev/i2c-1`.
- **Write authorization:** mutating menu actions that fail with `EACCES` print a clear permission message (requiring `root` or `wittypi` group membership) and return to the menu safely.
- **Emergency `--direct` mode:** `sudo wp5 --direct` bypasses `wp5d` and accesses `/dev/i2c-1` directly via `wp5lib`, acquiring `/var/lock/wittypi5_app.lock` (`0666`) and `/var/lock/wittypi5_i2c.lock`.
- **Other flags:** `--debug`, `-h`/`--help`, `-V`/`--version`.
