"""Regression for adapter-owned command admission in radio-only firmware."""
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[2]

class RadioCommandLifetime(unittest.TestCase):
    def test_command_transport_does_not_depend_on_wlan(self):
        cmd = (ROOT / "host/esp_cmd.c").read_text()
        wlan = (ROOT / "host/esp_cfg80211.c").read_text()
        main = (ROOT / "host/main.c").read_text()
        setup = cmd.split("int esp_commands_setup(", 1)[1].split("int cmd_set_radio_service(", 1)[0]
        teardown = cmd.split("int esp_commands_teardown(", 1)[1].split("void esp_cmd_abort_waiters(", 1)[0]
        self.assertIn("set_bit(ESP_DRIVER_ACTIVE, &adapter->state_flags)", setup)
        self.assertIn("clear_bit(ESP_DRIVER_ACTIVE, &adapter->state_flags)", teardown)
        self.assertNotIn("ESP_DRIVER_ACTIVE", wlan)
        add = main.split("static int esp_add_card(struct esp_adapter *adapter)\n{", 1)[1]
        self.assertLess(add.index("esp_commands_setup(adapter)"), add.index("adapter->if_ops->wlan_cap"))

    def test_adapter_owned_ota_and_raw_tp_without_sta(self):
        cmd = (ROOT / "host/esp_cmd.c").read_text()
        ota = (ROOT / "host/esp_ota.c").read_text()
        main = (ROOT / "host/main.c").read_text()
        allow = cmd.split("static bool esp_cmd_adapter_owned(", 1)[1].split("\n}\n", 1)[0]
        allowed = {"CMD_SET_RADIO_SERVICE", "CMD_GET_RADIO_SERVICE",
                   "CMD_START_OTA_UPDATE", "CMD_START_OTA_WRITE", "CMD_START_OTA_END",
                   "CMD_RAW_TP_ESP_TO_HOST", "CMD_RAW_TP_HOST_TO_ESP", "CMD_RAW_TP_BIDIRECTIONAL"}
        import re
        self.assertEqual(set(re.findall(r"case (CMD_[A-Z_]+):", allow)), allowed)
        self.assertIn("!priv && !esp_cmd_adapter_owned(cmd_node->cmd_code)", cmd)
        self.assertIn("prepare_command_request_for_if(adapter, ESP_STA_IF, cmd_code, len)", cmd)
        self.assertNotIn("adapter->priv", ota)
        for name in ("cmd_process_ota_start", "cmd_process_ota_write", "cmd_process_ota_end",
                     "cmd_init_raw_tp_task_timer"):
            body = cmd.split("int " + name + "(struct esp_adapter *adapter", 1)[1].split("\n}\n", 1)[0]
            self.assertNotIn("priv", body)
            self.assertIn("wait_and_decode_cmd_resp(NULL, cmd_node)", body)
        self.assertIn("cmd_init_raw_tp_task_timer(adapter)", main)
        self.assertIn("esp_ota_finish_or_recover(adapter, ret)", ota)

    def test_lp_uart_clock_matches_selected_port(self):
        uart = (ROOT / "esp/esp_driver/network_adapter/main/thread_rcp_uart.c").read_text()
        self.assertIn("#if SOC_UART_LP_NUM >= 1 && CONFIG_ESP_THREAD_RCP_UART_PORT >= SOC_UART_HP_NUM", uart)
        self.assertIn(".lp_source_clk = LP_UART_SCLK_XTAL_D2,", uart)
        self.assertIn("#else\n                        .source_clk = UART_SCLK_DEFAULT,", uart)

    def test_shared_uart_validation_has_single_diagnostic(self):
        root = ROOT / "esp/esp_driver/network_adapter/main"
        uart = (root / "thread_rcp_uart.c").read_text()
        app = (root / "app_main.c").read_text()
        validator = (root / "include/esp_hosted_pin_validate.h").read_text()
        cmake = (root / "CMakeLists.txt").read_text()
        self.assertNotIn("Bluetooth HCI UART and Thread RCP UART must use different UART ports", uart)
        self.assertIn('#include "esp_hosted_pin_validate.h"', app)
        self.assertIn('set(COMPONENT_SRCS "app_main.c"', cmake)
        self.assertIn('_Static_assert(BLUETOOTH_UART != CONFIG_ESP_THREAD_RCP_UART_PORT,', validator)
        self.assertIn("Bluetooth HCI UART and Thread RCP UART must use different UART controllers", validator)

if __name__ == "__main__":
    unittest.main()
