#!/usr/bin/env bash
set -euo pipefail

IDF_TARGET="${1:?Usage: build-firmware.sh <idf-target> <sdio|spi|spi_hd|usb>}"
TRANSPORT="${2:?Usage: build-firmware.sh <idf-target> <sdio|spi|spi_hd|usb>}"
PROFILE="${3:-}"

[[ "$TRANSPORT" == "sdio" || "$TRANSPORT" == "spi" || "$TRANSPORT" == "spi_hd" || "$TRANSPORT" == "usb" ]] || {
    echo "ERROR: transport must be sdio, spi, spi_hd or usb" >&2
    exit 2
}

# Slave-HD/QIO requires v2 silicon support. ESP32 lacks that peripheral;
# all other listed Wi-Fi targets in the pinned IDF support the v2 block.
if [[ "$TRANSPORT" == "spi_hd" ]]; then
    case "$IDF_TARGET" in
        esp32s2|esp32s3|esp32c2|esp32c3|esp32c5|esp32c6|esp32c61|esp32s31) ;;
        *) echo "ERROR: SPI-HD is not supported for $IDF_TARGET" >&2; exit 2 ;;
    esac
fi

if [[ "$TRANSPORT" == "usb" && "$IDF_TARGET" != "esp32s31" ]]; then
    echo "ERROR: USB transport is supported only for esp32s31" >&2
    exit 2
fi

PROJECT_ROOT="${CI_PROJECT_DIR:-$(pwd)}"
DRIVER_ROOT="${PROJECT_ROOT}/esp/esp_driver"
APP_ROOT="${DRIVER_ROOT}/network_adapter"
ARTIFACT_DIR="${PROJECT_ROOT}/build-artifacts/firmware/${IDF_TARGET}/${TRANSPORT}"
if [[ -n "$PROFILE" ]]; then
    [[ "$PROFILE" =~ ^[a-z0-9-]+$ ]] || {
        echo "ERROR: invalid firmware profile '$PROFILE'" >&2
        exit 2
    }
    ARTIFACT_DIR="${ARTIFACT_DIR}/${PROFILE}"
fi

: "${IDF_PATH:?IDF_PATH is not set by firmware CI image}"

# Read the IDF revision required by this repository.
# shellcheck disable=SC1091
source "${DRIVER_ROOT}/.env"

echo "=== Verifying CI image ==="

ACTUAL_IDF_COMMIT="$(git -C "$IDF_PATH" rev-parse HEAD)"

echo "Expected IDF commit: ${IDF_COMMIT}"
echo "Image IDF commit:    ${ACTUAL_IDF_COMMIT}"

if [[ "$ACTUAL_IDF_COMMIT" != "$IDF_COMMIT" ]]; then
    echo "ERROR: firmware CI image contains the wrong ESP-IDF revision"
    exit 1
fi

# setup.sh normally applies this patch. It must already exist in the CI image.
if ! git -C "$IDF_PATH" apply --reverse --check \
        "${DRIVER_ROOT}/lib/rom.patch"; then
    echo "ERROR: ESP-Hosted ROM patch is not applied in the firmware CI image"
    exit 1
fi

# The Hosted OpenThread RCP backend needs the custom RCP transport. The pinned
# IDF lacks it and the CI image carries only rom.patch, so apply the same
# backport setup.sh uses. Skip it when the IDF already provides the transport.
CUSTOM_RCP_PATCH="${DRIVER_ROOT}/lib/idf-openthread-custom-rcp-v6.1.patch"
if grep -q "config OPENTHREAD_RCP_CUSTOM" "$IDF_PATH/components/openthread/Kconfig"; then
    echo "ESP-IDF provides the OpenThread custom RCP transport"
else
    git -C "$IDF_PATH" apply --recount --check "$CUSTOM_RCP_PATCH" || {
        echo "ERROR: OpenThread custom RCP patch does not apply to the firmware CI image" >&2
        exit 1
    }
    git -C "$IDF_PATH" apply --recount "$CUSTOM_RCP_PATCH"
    echo "Applied OpenThread custom RCP patch"
fi

echo "ESP-IDF image validation passed"

#
# Only this part remains dynamic.
# Libraries must always come from the MR/branch being tested.
#
echo "=== Installing ESP-Hosted wireless libraries ==="

mkdir -p "$IDF_PATH/components/esp_wifi/lib"
rm -rf "$IDF_PATH/components/esp_wifi/lib/"*
cp -a "${DRIVER_ROOT}/lib/." "$IDF_PATH/components/esp_wifi/lib/"

#
# Use runner-provided persistent ccache.
#
export IDF_CCACHE_ENABLE=1
export CCACHE_NOHASHDIR=true

# shellcheck disable=SC1091
source "$IDF_PATH/export.sh" >/dev/null

cd "$APP_ROOT"

rm -rf build sdkconfig sdkconfig.old

SDK_DEFAULTS="sdkconfig.defaults"
IDF_PREVIEW_ARGS=()

# ESP32-S31 is still a preview target in the pinned ESP-IDF v6.1 revision.
# Keep the flag scoped to S31 so stable targets retain their normal behavior.
if [[ "$IDF_TARGET" == "esp32s31" ]]; then
    IDF_PREVIEW_ARGS=(--preview)
fi

if [[ "$TRANSPORT" == "spi" ]]; then
    [[ -f sdkconfig.ci ]] || {
        echo "ERROR: sdkconfig.ci is required for SPI CI" >&2
        exit 1
    }

    if [[ "$IDF_TARGET" == "esp32s31" ]]; then
        [[ -f sdkconfig.defaults.esp32s31 ]] || {
            echo "ERROR: sdkconfig.defaults.esp32s31 is required for ESP32-S31 SPI" >&2
            exit 1
        }
        SDK_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.esp32s31;sdkconfig.ci"
    else
        SDK_DEFAULTS="sdkconfig.defaults;sdkconfig.ci"
    fi
elif [[ "$TRANSPORT" == "spi_hd" ]]; then
    # Check against the *pinned* ESP-IDF's silicon capabilities, not a
    # blanket assumption that every SPI peripheral supports quad slave mode.
    caps="$IDF_PATH/components/soc/$IDF_TARGET/include/soc/soc_caps.h"
    [[ -s "$caps" ]] && grep -Eq '^#define[[:space:]]+SOC_SPI_SUPPORT_SLAVE_HD_VER2[[:space:]]+1' "$caps" || {
        echo "ERROR: pinned IDF lacks Slave-HD v2 for $IDF_TARGET" >&2
        exit 1
    }
    [[ -s sdkconfig.ci.spi_hd ]] || {
        echo "ERROR: missing common SPI-HD Kconfig profile" >&2
        exit 1
    }
    SDK_DEFAULTS="sdkconfig.defaults;sdkconfig.ci.spi_hd"
    if [[ "$IDF_TARGET" == "esp32c5" ]]; then
        # Preserve the already physically tested Pi5/C5 pin and DMA profile.
        [[ -s sdkconfig.ci.spi_hd.esp32c5 ]] || {
            echo "ERROR: missing C5 hardware-qualified SPI-HD profile" >&2
            exit 1
        }
        SDK_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.esp32c5;sdkconfig.ci.spi_hd;sdkconfig.ci.spi_hd.esp32c5"
    elif [[ "$IDF_TARGET" == "esp32s31" ]]; then
        [[ -s sdkconfig.defaults.esp32s31 ]] || {
            echo "ERROR: missing ESP32-S31 base defaults" >&2
            exit 1
        }
        SDK_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.esp32s31;sdkconfig.ci.spi_hd"
    fi
elif [[ "$TRANSPORT" == "usb" ]]; then
    [[ -f sdkconfig.defaults.esp32s31_usb ]] || {
        echo "ERROR: sdkconfig.defaults.esp32s31_usb is required for USB" >&2
        exit 1
    }

    [[ -f sdkconfig.defaults.esp32s31 ]] || {
        echo "ERROR: sdkconfig.defaults.esp32s31 is required for USB" >&2
        exit 1
    }

    SDK_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.esp32s31;sdkconfig.defaults.esp32s31_usb"
fi

if [[ -n "$PROFILE" ]]; then
    python3 "${PROJECT_ROOT}/tests/software/radio_firmware_profiles.py" write "$IDF_TARGET" "$TRANSPORT" "$PROFILE" > sdkconfig.radio-profile
    SDK_DEFAULTS="${SDK_DEFAULTS};sdkconfig.radio-profile"
fi

printf '%s\n' \
    "=== ESP firmware build ===" \
    "IDF          : $(idf.py --version)" \
    "IDF commit   : ${ACTUAL_IDF_COMMIT}" \
    "target       : ${IDF_TARGET}" \
    "transport    : ${TRANSPORT}" \
    "sdk defaults : ${SDK_DEFAULTS}"

idf.py "${IDF_PREVIEW_ARGS[@]}" \
    -D "SDKCONFIG_DEFAULTS=${SDK_DEFAULTS}" \
    set-target "$IDF_TARGET"

# Negative profiles must reach the actual compiler and fail the intended
# pin/controller assertion, not pass because dependency setup failed.
if [[ "$PROFILE" == invalid-* ]]; then
    mkdir -p "$ARTIFACT_DIR"
    build_log="$ARTIFACT_DIR/expected-failure.log"
    case "$PROFILE" in
        invalid-bt-4wire) diagnostic='Bluetooth HCI UART (RTS must be a valid output GPIO|CTS must be a valid GPIO)' ;;
        invalid-thread-pins) diagnostic='Thread RCP UART TX and RX must use different GPIOs' ;;
        invalid-shared-uart) diagnostic='Bluetooth HCI UART and Thread RCP UART must use different UART controllers' ;;
        *) echo "ERROR: unknown negative profile '$PROFILE'" >&2; exit 2 ;;
    esac
    if idf.py "${IDF_PREVIEW_ARGS[@]}" -D "SDKCONFIG_DEFAULTS=${SDK_DEFAULTS}" build >"$build_log" 2>&1; then
        echo "ERROR: negative profile unexpectedly compiled: $PROFILE" >&2
        exit 1
    fi
    tail -n 80 "$build_log"
    python3 "${PROJECT_ROOT}/tests/software/radio_firmware_profiles.py" verify "$IDF_TARGET" "$TRANSPORT" "$PROFILE" sdkconfig
    if ! grep -Eq "error: static assertion failed:.*${diagnostic}" "$build_log"; then
        echo "ERROR: negative profile failed without its expected pin assertion: $PROFILE" >&2
        exit 1
    fi
    cp sdkconfig "$ARTIFACT_DIR/"
    echo "Expected compile-time rejection verified: $PROFILE"
    exit 0
fi

idf.py "${IDF_PREVIEW_ARGS[@]}" \
    -D "SDKCONFIG_DEFAULTS=${SDK_DEFAULTS}" \
    build

test -s build/network_adapter.bin

if [[ -n "$PROFILE" ]]; then
    python3 "${PROJECT_ROOT}/tests/software/radio_firmware_profiles.py" verify "$IDF_TARGET" "$TRANSPORT" "$PROFILE" sdkconfig
fi

if [[ "$TRANSPORT" == "spi_hd" ]]; then
    grep -qx "CONFIG_ESP_SPI_HD_HOST_INTERFACE=y" sdkconfig || {
        echo "ERROR: $IDF_TARGET firmware build did not select SPI-HD transport" >&2
        exit 1
    }
    if [[ "$IDF_TARGET" == "esp32c5" ]]; then
        grep -qx "CONFIG_ESP_SPI_HD_RX_SEGMENT_SIZE=3200" sdkconfig || {
            echo "ERROR: C5 Pi5-qualified SPI-HD segment configuration not applied" >&2
            exit 1
        }
    fi
fi

mkdir -p "$ARTIFACT_DIR"

cp build/network_adapter.bin "$ARTIFACT_DIR/"
[[ -f build/network_adapter.elf ]] && cp build/network_adapter.elf "$ARTIFACT_DIR/"
[[ -f build/network_adapter.map ]] && cp build/network_adapter.map "$ARTIFACT_DIR/"
cp sdkconfig "$ARTIFACT_DIR/"

BIN_SIZE="$(wc -c < build/network_adapter.bin | tr -d ' ')"
MAX_BIN_BYTES="$(python3 -c '
import sys
sys.path.insert(0, sys.argv[1] + "/components/partition_table")
from gen_esp32part import APP_TYPE, PartitionTable
table = PartitionTable.from_binary(open(sys.argv[2], "rb").read())
apps = [p.size for p in table if p.type == APP_TYPE]
if not apps:
    raise SystemExit("no app partition in table")
print(min(apps))
' "$IDF_PATH" build/partition_table/partition-table.bin)"

{
    echo "target=${IDF_TARGET}"
    echo "transport=${TRANSPORT}"
    echo "profile=${PROFILE:-default}"
    echo "commit=${CI_COMMIT_SHA:-unknown}"
    echo "idf_commit=${ACTUAL_IDF_COMMIT}"
    echo "idf_version=$(idf.py --version)"
    echo "bin_size=${BIN_SIZE}"
    echo "app_partition_bytes=${MAX_BIN_BYTES}"
    echo "bin_sha256=$(sha256sum build/network_adapter.bin | awk '{print $1}')"
} > "$ARTIFACT_DIR/build-info.txt"

cat "$ARTIFACT_DIR/build-info.txt"

echo "network_adapter.bin: ${BIN_SIZE} bytes (app partition ${MAX_BIN_BYTES} bytes)"
if (( BIN_SIZE >= MAX_BIN_BYTES )); then
    echo "ERROR: ${IDF_TARGET}/${TRANSPORT} network_adapter.bin is ${BIN_SIZE} bytes; must be < ${MAX_BIN_BYTES} (smallest app partition)" >&2
    exit 1
fi

echo "=== PASS: ${IDF_TARGET}/${TRANSPORT} ==="
