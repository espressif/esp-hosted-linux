# SPDX-License-Identifier: Apache-2.0
"""No-hardware tests for the RP1 UART preflight in the Pi bring-up helper."""
import pathlib
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
SCRIPT = (ROOT / "host/rpi_init.sh").read_text()
FUNCTIONS = SCRIPT[SCRIPT.index("bt_rp1_uart_device()\n"):SCRIPT.index("\nusage()\n")]


class Rp1UartTests(unittest.TestCase):
    def shell(self, body, *args):
        return subprocess.run(
            ["bash", "-c", "set -e\n" + FUNCTIONS + "\n" + body, "test", *map(str, args)],
            text=True, capture_output=True, check=False)

    def check_preflight(self, mode, states, device="/dev/ttyAMA0"):
        result = self.shell(
            '''
BT_INIT_SET="$1"
die() { echo "$*" >&2; exit 1; }
run_root() {
    [ "$1" = pinctrl ] && [ "$2" = get ] || exit 99
    case "$3" in
        14) echo "14: a4 pn | hi // GPIO14 = $TX" ;;
        15) echo "15: a4 pu | hi // GPIO15 = $RX" ;;
        16) echo "16: a4 pu | hi // GPIO16 = $CTS" ;;
        17) echo "17: a4 pn | hi // GPIO17 = $RTS" ;;
        *) exit 99 ;;
    esac
}
TX="$2"; RX="$3"; CTS="$4"; RTS="$5"; DEV="$6"
bt_rp1_uart_device() { [ -n "$DEV" ] && printf '%s\\n' "$DEV"; }
bt_rp1_uart_preflight
''',
            mode, *states, device)
        return result

    def test_four_wire(self):
        r = self.check_preflight("4", ("TXD0", "RXD0", "CTS0", "RTS0"))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("/dev/ttyAMA0", r.stdout)

    def test_two_wire_ignores_unused_flow_pins(self):
        r = self.check_preflight("2", ("TXD0", "RXD0", "input", "none"))
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_wrong_mux_fails(self):
        for i, wrong in enumerate(("PWM0_CHAN2", "none", "input", "RTS4")):
            states = ["TXD0", "RXD0", "CTS0", "RTS0"]
            states[i] = wrong
            with self.subTest(pin=14 + i):
                r = self.check_preflight("4", states)
                self.assertNotEqual(r.returncode, 0)
                self.assertIn("dtoverlay=uart0-pi5", r.stderr)

    def test_missing_device_fails(self):
        r = self.check_preflight("4", ("TXD0", "RXD0", "CTS0", "RTS0"), "")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("tty is unavailable", r.stderr)

    def test_device_resolution_rejects_debug_and_ambiguity(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            tree, tty, dev = (root / p for p in ("dt", "tty", "dev"))
            (tree / "aliases").mkdir(parents=True)
            tty.mkdir()
            dev.mkdir()
            header = tree / "axi/rp1/serial@30000"
            debug = tree / "soc/serial@7d001000"
            header.mkdir(parents=True)
            debug.mkdir(parents=True)
            (tree / "aliases/serial0").write_bytes(b"/axi/rp1/serial@30000\0")
            def add(name, node):
                parent = root / "devices" / name
                child = parent / "serial/port"
                child.mkdir(parents=True)
                (parent / "of_node").symlink_to(node)
                (tty / name).mkdir()
                (tty / name / "device").symlink_to(child)
                (dev / name).symlink_to("/dev/null")
            add("ttyAMA10", debug)
            (dev / "serial0").symlink_to("ttyAMA10")
            cmd = 'bt_rp1_uart_device "$1" "$2" "$3"'
            self.assertNotEqual(self.shell(cmd, tree, tty, dev).returncode, 0)
            add("ttyAMA3", header)
            r = self.shell(cmd, tree, tty, dev)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(r.stdout.strip(), str(dev / "ttyAMA3"))
            add("ttyAMA4", header)
            self.assertNotEqual(self.shell(cmd, tree, tty, dev).returncode, 0)

    def test_no_rp1_pin_writes_and_legacy_preserved(self):
        body = '''
BT_INIT_SET=4
run_root() { echo "$*"; }
rpi_compatible_has() { [ "$1" = brcm,bcm2712 ]; }
bt_init
rpi_compatible_has() { return 1; }
bt_init
'''
        r = self.shell(body)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout.splitlines(), [
            "pinctrl set 15 a0 pu", "pinctrl set 14 a0 pu",
            "pinctrl set 16 a3 pu", "pinctrl set 17 a3 pu"])

    def test_preflight_before_transport_mutation(self):
        main = SCRIPT[SCRIPT.index('ORIGINAL_ARGS=("$@")'):]
        self.assertLess(main.index("bt_rp1_uart_preflight"), main.index("run_root modprobe bluetooth"))
        self.assertLess(main.index("bt_rp1_uart_preflight"), main.index("wlan_init"))


if __name__ == "__main__":
    unittest.main()
