#!/usr/bin/env bash
# Build and flash the panel over USB, optionally setting Wi-Fi from the CLI.
#
#   scripts/flash.sh                          # build + flash app (keeps settings)
#   scripts/flash.sh --wifi                   # also write Wi-Fi: default SSID, password from macOS keychain
#   scripts/flash.sh --wifi "MySSID"          # ...for another network, password from keychain
#   scripts/flash.sh --wifi "MySSID" "secret" # ...with an explicit password
#   scripts/flash.sh --full                   # flash bootloader+partitions+app (wipes settings)
#   scripts/flash.sh --no-build               # flash the last build as-is
#   scripts/flash.sh -e esp32_4inch -p /dev/cu.usbmodem1101
#
# Why not `pio run -t upload`:
#   - PlatformIO's bundled esptool (v5.2.0) stub crashes on ESP32-P4 rev v3.x
#     ("Guru Meditation Error detected" right after "Changing baud rate").
#     The latest esptool works, so we run it via `uvx`.
#   - Homebrew's `pio` may run on a Python the platform rejects; PlatformIO's
#     own penv is preferred when present.
#
# Env choice: rev v3.x chips need the *_r3 env (see platformio.ini, issue #203).
# The script reads the chip revision and refuses a mismatched env.
#
# --wifi rewrites the whole NVS partition with ONLY the Wi-Fi credentials, so
# any other saved settings (speaker, clock, brightness...) reset to defaults.
set -euo pipefail

ENV="esp32_4inch_r3"
PORT=""
BAUD=460800
BUILD=1
FULL=0
# Default network for --wifi; override with FLASH_WIFI_SSID in your environment.
DEFAULT_WIFI_SSID="${FLASH_WIFI_SSID:-yuvanest}"
WIFI_SSID=""
WIFI_PASS=""
WIFI=0

# Must match include/config.h (NVS_NAMESPACE / NVS_KEY_SSID / NVS_KEY_PASSWORD)
# and the nvs row of the partition table (default_16MB.csv).
NVS_NAMESPACE="sonos_wifi"
NVS_OFFSET=0x9000
NVS_SIZE=0x5000
APP_OFFSET=0x10000

usage() { sed -n '2,10p' "$0" | sed 's/^# \{0,1\}//'; exit "${1:-0}"; }

while [[ $# -gt 0 ]]; do
  case "$1" in
    -e|--env)   ENV="$2"; shift 2 ;;
    -p|--port)  PORT="$2"; shift 2 ;;
    -b|--baud)  BAUD="$2"; shift 2 ;;
    --no-build) BUILD=0; shift ;;
    --full)     FULL=1; shift ;;
    --wifi)
      # Optional SSID and password: positional values that don't look like flags.
      WIFI=1; shift
      if [[ $# -gt 0 && "$1" != -* ]]; then WIFI_SSID="$1"; shift
        if [[ $# -gt 0 && "$1" != -* ]]; then WIFI_PASS="$1"; shift; fi
      fi ;;
    -h|--help)  usage 0 ;;
    *) echo "unknown option: $1" >&2; usage 2 ;;
  esac
done

if [[ $WIFI -eq 1 ]]; then
  WIFI_SSID="${WIFI_SSID:-$DEFAULT_WIFI_SSID}"
  # SSIDs are case-sensitive on the panel, so resolve the exact spelling from the
  # Mac's saved networks ("yuvanest" -> "YuvaNest").
  if command -v networksetup >/dev/null; then
    wifi_if="$(networksetup -listallhardwareports | awk '/Wi-Fi|AirPort/{getline; print $2; exit}')"
    if [[ -n "$wifi_if" ]]; then
      exact="$(networksetup -listpreferredwirelessnetworks "$wifi_if" 2>/dev/null | sed '1d; s/^[[:space:]]*//' \
               | awk -v want="$WIFI_SSID" 'tolower($0) == tolower(want) { print; exit }')"
      if [[ -n "$exact" && "$exact" != "$WIFI_SSID" ]]; then
        echo "==> using saved network name '$exact'"
        WIFI_SSID="$exact"
      fi
    fi
  fi
  if [[ -z "$WIFI_PASS" ]]; then
    command -v security >/dev/null || { echo "no password given and macOS 'security' not available" >&2; exit 1; }
    echo "==> reading password for '$WIFI_SSID' from the macOS keychain (you may get an auth prompt)"
    # Wi-Fi passwords live in the System keychain under the SSID as the account name.
    if ! WIFI_PASS="$(security find-generic-password -wa "$WIFI_SSID")"; then
      echo "couldn't read '$WIFI_SSID' from the keychain (see error above) - pass the password: --wifi \"$WIFI_SSID\" PASSWORD" >&2
      exit 1
    fi
  fi
fi

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

command -v uvx >/dev/null || { echo "uvx not found - install uv: brew install uv" >&2; exit 1; }
ESPTOOL=(uvx --from esptool@latest esptool)

if [[ -x "$HOME/.platformio/penv/bin/pio" ]]; then
  PIO="$HOME/.platformio/penv/bin/pio"
else
  PIO="$(command -v pio || true)"
  [[ -n "$PIO" ]] || { echo "pio not found" >&2; exit 1; }
fi

if [[ -z "$PORT" ]]; then
  ports=(/dev/cu.usbmodem* /dev/cu.usbserial* /dev/cu.wchusbserial* /dev/ttyACM* /dev/ttyUSB*)
  found=()
  for p in "${ports[@]}"; do [[ -e "$p" ]] && found+=("$p"); done
  if [[ ${#found[@]} -eq 0 ]]; then echo "no serial port found - is the board plugged in?" >&2; exit 1; fi
  if [[ ${#found[@]} -gt 1 ]]; then echo "several ports found, pick one with -p: ${found[*]}" >&2; exit 1; fi
  PORT="${found[0]}"
fi
echo "==> port: $PORT  env: $ENV"

# Refuse an env that doesn't match the chip revision (wrong one = blank screen).
rev="$("${ESPTOOL[@]}" --chip esp32p4 --port "$PORT" chip-id 2>&1 | sed -n 's/.*revision v\([0-9]*\)\..*/\1/p' | head -1)"
if [[ -n "$rev" ]]; then
  echo "==> chip revision major: v$rev"
  if [[ "$rev" -ge 3 && "$ENV" != *_r3 ]]; then
    echo "chip is rev v$rev but env '$ENV' is not an _r3 env - it would not boot. Use -e ${ENV}_r3." >&2; exit 1
  fi
  if [[ "$rev" -lt 3 && "$ENV" == *_r3 ]]; then
    echo "chip is rev v$rev but env '$ENV' targets rev3 - it would not boot. Use -e ${ENV%_r3}." >&2; exit 1
  fi
else
  echo "==> could not read chip revision; continuing"
fi

if [[ $BUILD -eq 1 ]]; then
  echo "==> building $ENV"
  "$PIO" run -e "$ENV"
fi

BUILD_DIR=".pio/build/$ENV"
args=()
if [[ $FULL -eq 1 ]]; then
  [[ -f "$BUILD_DIR/firmware.factory.bin" ]] || { echo "missing $BUILD_DIR/firmware.factory.bin - build first" >&2; exit 1; }
  # factory.bin is padded from 0x0 and covers NVS with 0xFF -> settings wiped.
  args+=(0x0 "$BUILD_DIR/firmware.factory.bin")
else
  [[ -f "$BUILD_DIR/firmware.bin" ]] || { echo "missing $BUILD_DIR/firmware.bin - build first" >&2; exit 1; }
  args+=("$APP_OFFSET" "$BUILD_DIR/firmware.bin")
fi

if [[ $WIFI -eq 1 ]]; then
  tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
  # Write the CSV with Python's csv module so commas/quotes in SSID or password survive.
  SSID="$WIFI_SSID" PASS="$WIFI_PASS" NS="$NVS_NAMESPACE" python3 - "$tmp/nvs.csv" <<'PY'
import csv, os, sys
with open(sys.argv[1], "w", newline="") as f:
    w = csv.writer(f)
    w.writerow(["key", "type", "encoding", "value"])
    w.writerow([os.environ["NS"], "namespace", "", ""])
    w.writerow(["ssid", "data", "string", os.environ["SSID"]])
    w.writerow(["pass", "data", "string", os.environ["PASS"]])
PY
  uvx --from esp-idf-nvs-partition-gen python -m esp_idf_nvs_partition_gen generate "$tmp/nvs.csv" "$tmp/nvs.bin" "$NVS_SIZE" >/dev/null
  if [[ $FULL -eq 1 ]]; then
    # Must come after factory.bin so it overwrites the blank NVS region.
    args+=("$NVS_OFFSET" "$tmp/nvs.bin")
  else
    args=("$NVS_OFFSET" "$tmp/nvs.bin" "${args[@]}")
  fi
  echo "==> writing Wi-Fi credentials for '$WIFI_SSID' (other saved settings reset)"
fi

if [[ $FULL -eq 1 && $WIFI -eq 1 ]]; then
  # esptool rejects overlapping regions in one call, so write them separately.
  "${ESPTOOL[@]}" --chip esp32p4 --port "$PORT" -b "$BAUD" --after no-reset write-flash "${args[0]}" "${args[1]}"
  "${ESPTOOL[@]}" --chip esp32p4 --port "$PORT" -b "$BAUD" write-flash "${args[2]}" "${args[3]}"
else
  "${ESPTOOL[@]}" --chip esp32p4 --port "$PORT" -b "$BAUD" write-flash "${args[@]}"
fi

echo "==> done. watch the boot log with: $PIO device monitor -e $ENV"
