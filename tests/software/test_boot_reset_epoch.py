"""Native execution of the production BOOT epoch and reprobe helpers."""
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]

def fn(source, name):
    match = re.search(r"(?m)^(?:static )?(?:bool|void) " + name +
                      r"\([^;{}]*\)\s*\{.*?^\}", source, re.S | re.M)
    if not match:
        raise AssertionError(name)
    return match.group(0)

class BootResetEpoch(unittest.TestCase):
    def test_production_epoch_and_reprobe_helpers(self):
        main = (ROOT / "host/main.c").read_text()
        boot = (ROOT / "host/esp_boot.c").read_text()
        code = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
typedef uint64_t u64;
typedef uint32_t u32;
#define ARRAY_SIZE(a) (sizeof(a)/sizeof((a)[0]))
#define WRITE_ONCE(x, v) ((x) = (v))
struct esp_adapter {
    u64 boot_nonce_history[4], boot_pending_nonce[4], boot_current_nonce;
    unsigned int boot_nonce_next;
    u32 boot_reset_epoch, boot_current_epoch, fw_recovery_gen;
    bool allowed;
};
struct esp_reprobe_state {
    u64 boot_nonce_history[4];
    unsigned int boot_nonce_next;
};
static bool esp_recovery_allowed(struct esp_adapter *a) { return a->allowed; }
"""
        code += "\n".join(fn(boot, name) for name in
                           ("esp_boot_nonce_seen", "esp_boot_nonce_duplicate"))
        code += "\n".join(fn(main, name) for name in (
            "esp_boot_reset_epoch_current_locked", "esp_boot_remember_nonce_locked",
            "esp_boot_advance_reset_epoch_locked", "esp_boot_reserve_nonce_locked",
            "esp_boot_release_nonce_locked", "esp_boot_copy_reprobe_history_locked"))
        code += r"""
int main(void)
{
    struct esp_adapter a = {.allowed = true}, peer = {.allowed = true};
    struct esp_reprobe_state slot = {0};
    u32 stamp = a.boot_reset_epoch;
    assert(esp_boot_reserve_nonce_locked(&a, 11));
    assert(esp_boot_reserve_nonce_locked(&a, 12));
    assert(esp_boot_nonce_seen(a.boot_pending_nonce, 4, 11));
    a.fw_recovery_gen++;
    assert(esp_boot_reset_epoch_current_locked(&a, stamp));
    esp_boot_release_nonce_locked(&a, 11);
    esp_boot_remember_nonce_locked(&a, 11);
    a.boot_current_nonce = 11;
    a.boot_current_epoch = stamp;
    esp_boot_copy_reprobe_history_locked(&a, &slot);
    assert(!esp_boot_nonce_seen(slot.boot_nonce_history, 4, 11));
    esp_boot_advance_reset_epoch_locked(&a);
    assert(!esp_boot_reset_epoch_current_locked(&a, stamp));
    assert(esp_boot_reset_epoch_current_locked(&peer, stamp));
    assert(esp_boot_nonce_seen(a.boot_nonce_history, 4, 12));
    assert(!esp_boot_nonce_seen(a.boot_pending_nonce, 4, 12));
    assert(esp_boot_reserve_nonce_locked(&a, 13));
    assert(esp_boot_reserve_nonce_locked(&a, 14));
    assert(esp_boot_reserve_nonce_locked(&a, 15));
    assert(esp_boot_reserve_nonce_locked(&a, 16));
    assert(!esp_boot_reserve_nonce_locked(&a, 17));
    esp_boot_advance_reset_epoch_locked(&a);
    assert(esp_boot_nonce_duplicate(a.boot_nonce_history, 4, 11, 11, false));
    esp_boot_copy_reprobe_history_locked(&a, &slot);
    assert(esp_boot_nonce_seen(slot.boot_nonce_history, 4, 11));
    assert(!esp_boot_nonce_seen(peer.boot_nonce_history, 4, 11));
    a.allowed = false;
    assert(!esp_boot_reset_epoch_current_locked(&a, a.boot_reset_epoch));
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "epoch.c"
            exe = Path(tmp) / "epoch"
            src.write_text(code)
            subprocess.run(shlex.split(os.environ.get("CC", "gcc")) +
                           ["-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                            str(src), "-o", str(exe)], check=True, capture_output=True, text=True)
            subprocess.run([str(exe)], check=True)
