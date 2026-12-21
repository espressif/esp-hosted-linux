#!/usr/bin/env python3
"""Extract production SPI-HD host ACK/batching functions and firmware E2H TX
tracking; compile and run each against its C oracle."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import sys

from run_usb_parser import extract_function, extract_typed_function

ROOT = Path(__file__).resolve().parents[3]
SOURCE = ROOT / "host/spi_hd/esp_spi_hd.c"
HARNESS = ROOT / "tests/software/spi_hd_batch_harness.c"
FW_SOURCE = ROOT / "esp/esp_driver/network_adapter/main/spi_hd_slave_api.c"
FW_HARNESS = ROOT / "tests/software/spi_hd_fw_tx_track_harness.c"
FW_FUNCTIONS = (
    ("spi_hd_data_ready_next", "bool IRAM_ATTR"),
    ("spi_hd_tx_track_start", "void"),
    ("spi_hd_tx_track_sample", "bool IRAM_ATTR"),
    ("spi_hd_tx_track_unread", "bool IRAM_ATTR"),
    ("spi_hd_tx_track_done", "bool IRAM_ATTR"),
    ("spi_hd_cs_high", "bool IRAM_ATTR"),
    ("spi_hd_cs_intr_disable", "void IRAM_ATTR"),
    ("spi_hd_data_ready_apply_locked", "void IRAM_ATTR"),
    ("spi_hd_tx_poll_locked", "void IRAM_ATTR"),
)


def extract_typedef(text, name):
    """Extract one `typedef struct { ... } name;` definition."""
    end_marker = "\n} " + name + ";"
    if text.count(end_marker) != 1:
        raise ValueError("missing or ambiguous typedef: " + name)
    end = text.index(end_marker) + len(end_marker)
    start = text.rfind("\ntypedef struct {\n", 0, end)
    if start < 0 or "}" in text[start:end - len(end_marker)]:
        raise ValueError("unexpected typedef layout: " + name)
    return text[start + 1:end]


def firmware_harness():
    code = FW_SOURCE.read_text()
    harness = FW_HARNESS.read_text()
    for marker in ("/* GENERATED_SPIHD_FW_TYPES */", "/* GENERATED_SPIHD_FW_FUNCTIONS */"):
        if harness.count(marker) != 1:
            raise ValueError("SPI-HD firmware harness marker changed: " + marker)
    harness = harness.replace("/* GENERATED_SPIHD_FW_TYPES */",
                              extract_typedef(code, "spi_hd_tx_track_t"))
    functions = [extract_typed_function(code, n, t) for n, t in FW_FUNCTIONS]
    return harness.replace("/* GENERATED_SPIHD_FW_FUNCTIONS */", "\n\n".join(functions))


def build_and_run(source, exe):
    sanitizer = os.environ.get("SOFTWARE_SANITIZERS", "undefined")
    if sanitizer not in ("none", "undefined", "address,undefined"):
        raise ValueError("unsupported sanitizer")
    cmd = shlex.split(os.environ.get("CC", "gcc")) + [
        "-std=c11", "-g", "-O1", "-Wall", "-Wextra", "-Werror",
        "-fno-omit-frame-pointer", "-I", str(ROOT / "host/include"),
        str(source), "-o", str(exe),
    ]
    if sanitizer != "none":
        cmd += ["-fsanitize=" + sanitizer]
    for stage, argv in (("compile", cmd), ("execute", [str(exe)])):
        result = subprocess.run(argv, cwd=ROOT, text=True, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, timeout=90, check=False)
        print(stage.upper() + ": " + " ".join(argv))
        print(result.stdout)
        if result.returncode:
            return result.returncode
    return 0
FUNCTIONS = (
    "spihd_batch_fits",
    "spihd_combined_wrdma",
    "spihd_rx_ack_required",
    "spihd_sio_frame_fits",
    "spihd_wide_payload_fits",
    "spihd_tx_has_room",
    "spihd_cancel_is_expected",
)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", type=Path, required=True)
    args = ap.parse_args()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    code = SOURCE.read_text()
    harness = HARNESS.read_text()
    marker = "/* GENERATED_SPIDH_FUNCTIONS */"
    if harness.count(marker) != 1:
        raise ValueError("SPI-HD harness marker changed")
    extracted = [extract_function(code, n) for n in FUNCTIONS]
    extracted.append(extract_typed_function(code, "spihd_effective_tx_segment", "u32"))
    extracted.append(extract_typed_function(code, "spihd_select_data_lines", "u8"))
    extracted.append(extract_typed_function(code, "spihd_phase_lane_supported", "bool"))
    extracted.append(extract_typed_function(code, "spihd_validate_rx_batch", "int"))
    extracted.append(extract_typed_function(code, "spihd_credit_delta", "u32"))
    extracted.append(extract_typed_function(code, "spihd_payload_lines", "u8"))
    harness = harness.replace(marker, "\n\n".join(extracted))
    source = out / "spi-hd-production-ack.c"
    source.write_text(harness)
    ret = build_and_run(source, out / "spi-hd-production-ack")
    if ret:
        return ret
    fw_source = out / "spi-hd-fw-tx-track.c"
    fw_source.write_text(firmware_harness())
    return build_and_run(fw_source, out / "spi-hd-fw-tx-track")


if __name__ == "__main__":
    sys.exit(main())
