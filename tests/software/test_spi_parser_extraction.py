"""Actual production SPI classification function extraction contracts."""
from pathlib import Path
import sys
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / ".gitlab/ci/software"))
from run_usb_parser import extract_function, extract_typed_function


class SpiParserExtractionTests(unittest.TestCase):
    def test_real_spi_parser_and_stateful_paths_extracted(self):
        source = (ROOT / "host/spi/esp_spi_duplex.c").read_text()
        functions = {x: extract_function(source, x) for x in
                     ("esp_spi_bootstrap_frame_valid",
                      "spi_is_dummy_rx",
                      "spi_is_unadvertised_idle_rx")}
        common = (ROOT / "host/include/esp_transport_tx.h").read_text()
        functions["esp_tx_get_cmd_info"] = extract_typed_function(
            common, "esp_tx_get_cmd_info", "inline bool")
        functions["esp_tx_is_stateful_packet"] = extract_typed_function(
            common, "esp_tx_is_stateful_packet", "inline bool")
        rx_buf = extract_typed_function(source, "process_rx_buf", "int")
        self.assertIn("PACKET_TYPE_EVENT", functions["esp_spi_bootstrap_frame_valid"])
        self.assertIn("PACKET_TYPE_DATA", functions["esp_spi_bootstrap_frame_valid"])
        self.assertIn("hdr->if_num != 0", functions["esp_spi_bootstrap_frame_valid"])
        self.assertIn("evt->header.len", functions["esp_spi_bootstrap_frame_valid"])
        self.assertIn("esp_spi_bootstrap_frame_valid(", rx_buf)
        self.assertIn("header->if_num != 0", rx_buf)
        self.assertIn("PACKET_TYPE_COMMAND_REQUEST", functions["esp_tx_get_cmd_info"])
        self.assertIn("ESP_HCI_IF", functions["esp_tx_is_stateful_packet"])
        self.assertIn("ESP_RCP_IF", functions["esp_tx_is_stateful_packet"])
        self.assertIn("header->if_type == 0xF", functions["spi_is_dummy_rx"])
        self.assertIn("spi_is_dummy_rx(", source)
        self.assertIn("esp_tx_get_cmd_info(", (ROOT / "host/spi/esp_spi_common.c").read_text())
        self.assertIn("esp_tx_frame_valid(", functions["esp_tx_get_cmd_info"])

    def test_firmware_spi_two_stage_data_ready_contract(self):
        fw_source = (
            ROOT / "esp/esp_driver/network_adapter/main/spi_slave_api.c"
        ).read_text()
        validate_gpio = extract_typed_function(
            fw_source, "spi_validate_output_gpio", "esp_err_t"
        )
        tx_pending = extract_function(fw_source, "spi_tx_queues_pending")
        sync_dummy = extract_function(fw_source, "spi_sync_dummy_slot_data_ready")
        post_setup = extract_typed_function(
            fw_source, "spi_post_setup_cb", "void IRAM_ATTR"
        )
        queue_next = extract_typed_function(
            fw_source, "queue_next_transaction", "void"
        )
        spi_write = extract_typed_function(
            fw_source, "esp_spi_write", "int32_t"
        )
        spi_init = extract_typed_function(
            fw_source, "esp_spi_init", "interface_handle_t *"
        )
        boot_fn = fw_source.split(
            "esp_err_t hosted_spi_boot_event(", 1
        )[1].split("\n}\n", 1)[0]
        # Valid output GPIO checks precede raw register writes and bitmasks
        self.assertIn("GPIO_IS_VALID_OUTPUT_GPIO(gpio)", validate_gpio)
        for bus_pin in ("GPIO_MOSI", "GPIO_MISO", "GPIO_SCLK", "GPIO_CS"):
            self.assertIn(bus_pin, validate_gpio)
        self.assertLess(
            spi_init.index("spi_validate_output_gpio(CONFIG_ESP_SPI_GPIO_HANDSHAKE"),
            spi_init.index("spi_gpio_set_low(gpio_handshake);"),
        )
        self.assertLess(
            spi_init.index("spi_validate_output_gpio(CONFIG_ESP_SPI_GPIO_DATA_READY"),
            spi_init.index("1ULL << gpio_handshake"),
        )
        # Firmware SPI mode must come from Kconfig, not hardcoded SPI_MODE_2
        self.assertIn(".mode = CONFIG_ESP_SPI_MODE", spi_init)
        # Boot event marks PACKET_TYPE_EVENT and defers data_ready to post_setup_cb
        serializer = (
            ROOT / "esp/esp_driver/network_adapter/main/hosted_boot_event.c"
        ).read_text()
        self.assertIn("esp_hosted_build_boot_event(", boot_fn)
        self.assertIn("header->packet_type = PACKET_TYPE_EVENT;", serializer)
        self.assertIn("header->checksum = htole16(compute_checksum(", boot_fn)
        self.assertNotIn("gpio_data_ready", boot_fn)
        # Current-slot TX readiness is asserted inside spi_post_setup_cb() with handshake
        self.assertIn("slot->has_tx", post_setup)
        self.assertIn("gpio_data_ready", post_setup)
        self.assertIn("gpio_handshake", post_setup)
        # Dummy-slot DATA_READY clear must happen before rechecking spi_tx_queues_pending()
        self.assertIn("PRIO_Q_HIGH", tx_pending)
        self.assertLess(
            sync_dummy.index("spi_gpio_set_low(gpio_data_ready);"),
            sync_dummy.index("if (spi_tx_queues_pending())"),
        )
        self.assertIn("spi_gpio_set_high(gpio_data_ready);", sync_dummy)
        # queue_next_transaction() records slot->has_tx and uses spi_sync_dummy_slot_data_ready()
        self.assertIn("slot->has_tx = has_tx;", queue_next)
        self.assertIn("spi_sync_dummy_slot_data_ready()", queue_next)
        # esp_spi_write() raises data_ready after enqueue so host clocks any armed dummy slot
        self.assertIn("spi_gpio_set_high(gpio_data_ready);", spi_write)

    def test_firmware_spi_mode_kconfig_contract(self):
        kconfig = (
            ROOT / "esp/esp_driver/network_adapter/main/Kconfig.projbuild"
        ).read_text()
        spi_menu = kconfig.split('menu "SPI Configuration"', 1)[1].split("endmenu", 1)[0]
        self.assertIn("config ESP_SPI_MODE", spi_menu)
        mode_block = spi_menu.split("config ESP_SPI_MODE", 1)[1].split("config ", 1)[0]
        self.assertIn("range 0 3", mode_block)
        self.assertIn("default 2", mode_block)
        self.assertIn("spi-cpol", mode_block)
        self.assertIn("spi-cpha", mode_block)
        for mapping in (
            "Mode 0: CPOL=0, CPHA=0",
            "Mode 1: CPOL=0, CPHA=1",
            "Mode 2: CPOL=1, CPHA=0",
            "Mode 3: CPOL=1, CPHA=1",
        ):
            self.assertIn(mapping, mode_block)

        fw_source = (
            ROOT / "esp/esp_driver/network_adapter/main/spi_slave_api.c"
        ).read_text()
        self.assertNotIn("g_spi_mode", fw_source)
        self.assertNotIn(".mode = SPI_MODE_2", fw_source)
        self.assertIn("CONFIG_ESP_SPI_MODE < SPI_MODE_0 || CONFIG_ESP_SPI_MODE > SPI_MODE_3", fw_source)

        # CPHA=1 MISO pull-down option must remain gated to Mode 1/3 and apply after spi_slave_initialize()
        self.assertIn("config ESP_SPI_MISO_PULLDOWN", spi_menu)
        miso_pd_block = spi_menu.split("config ESP_SPI_MISO_PULLDOWN", 1)[1].split("config ", 1)[0]
        self.assertIn("depends on ESP_SPI_MODE = 1 || ESP_SPI_MODE = 3", miso_pd_block)
        self.assertIn("default y", miso_pd_block)

        spi_init = extract_typed_function(
            fw_source, "esp_spi_init", "interface_handle_t *"
        )
        self.assertIn("CONFIG_ESP_SPI_MISO_PULLDOWN", spi_init)
        self.assertIn("CONFIG_ESP_SPI_MODE == SPI_MODE_1 || CONFIG_ESP_SPI_MODE == SPI_MODE_3", spi_init)
        self.assertIn("gpio_set_pull_mode(GPIO_MISO, GPIO_PULLDOWN_ONLY)", spi_init)
        self.assertLess(
            spi_init.index("spi_slave_initialize("),
            spi_init.index("gpio_set_pull_mode(GPIO_MISO, GPIO_PULLDOWN_ONLY)"),
        )

    def test_fd_spi_clock_changes_reach_setup_only_controllers(self):
        source = (ROOT / "host/spi/esp_spi_duplex.c").read_text()
        set_hz = extract_typed_function(source, "esp_spi_set_hz", "int")
        self.assertIn("spi_setup(", set_hz)
        self.assertEqual(source.count("= spi_setup("), set_hz.count("= spi_setup("))
        # No transfer is in flight then: every caller has the transfer lock.
        common = (ROOT / "host/spi/esp_spi_common.c").read_text()
        for name, hook in (("esp_spi_open", "open"), ("esp_spi_reset_work", "restart"),
                           ("esp_spi_transfer", "transfer")):
            body = extract_typed_function(common, name, "int" if name == "esp_spi_open" else "void")
            with self.subTest(function=name):
                self.assertLess(body.index("mutex_lock(&esp->transfer_lock);"),
                                body.index(f"esp->protocol->{hook}("))
                self.assertLess(body.index(f"esp->protocol->{hook}("),
                                body.index("mutex_unlock(&esp->transfer_lock);"))
        for hook in ("set_clock", "resume", "shutdown"):
            before = common.split(f"esp->protocol->{hook}(esp)", 1)[0]
            self.assertTrue(before.rstrip().endswith("ret ="))
            self.assertIn("mutex_lock(&esp->transfer_lock);", before[-120:])

    def test_fd_spi_handshake_credit_is_per_binding(self):
        source = (ROOT / "host/spi/esp_spi_duplex.c").read_text()
        clock = extract_typed_function(source, "esp_spi_clock_slot", "int")
        self.assertLess(clock.index("WRITE_ONCE(context->consumed_handshake_generation, generation);"),
                        clock.index("spi_sync_transfer("))
        self.assertEqual(source.count("spi_sync_transfer("), 1)
        for name, kind in (("esp_spi_transact", "void"), ("esp_spi_bootstrap", "int")):
            body = extract_typed_function(source, name, kind)
            with self.subTest(function=name):
                self.assertLess(body.index("esp_spi_next_slot_ready("),
                                body.index("esp_spi_clock_slot("))
        work = extract_typed_function(source, "esp_spi_transact", "void")
        self.assertLess(work.index("esp_spi_next_slot_ready("), work.index("esp_spi_fill_tx("))
        context = source.split("struct esp_spi_duplex {", 1)[1].split("\n};", 1)[0]
        self.assertIn("consumed_handshake_generation", context)

    def test_spi_clocks_only_what_it_sends_when_nothing_is_received(self):
        source = (ROOT / "host/spi/esp_spi_duplex.c").read_text()
        work = extract_typed_function(source, "esp_spi_transact", "void")
        # DATA_READY means "this slot carries data" only once HANDSHAKE is up.
        self.assertLess(work.index("esp_spi_line(esp, esp->handshake)"),
                        work.index("esp_spi_line(esp, esp->data_ready)"))
        # Firmware that does not pack expects whole transactions.
        self.assertIn("tx_only = packed && !rx_pending;", work)
        # Some controllers end a transfer without a receive buffer by polling.
        self.assertIn("rx_buf = rx_skb ? skb_put(rx_skb, SPI_BUF_SIZE) : context->rx_idle;", work)

        fw = (ROOT / "esp/esp_driver/network_adapter/main/spi_slave_api.c").read_text()
        ready = fw[fw.index("void IRAM_ATTR spi_post_setup_cb"):]
        self.assertLess(ready.index("spi_gpio_set_high(gpio_data_ready);"),
                        ready.index("spi_gpio_set_high(gpio_handshake);"))

    def test_spi_firmware_workers_leave_idle_windows(self):
        fw = ROOT / "esp/esp_driver/network_adapter/main"
        helper = (fw / "include/hosted_spi_common.h").read_text()
        self.assertIn("(TickType_t)(now - *last) >= pdMS_TO_TICKS(100)", helper)
        self.assertIn("vTaskDelay(1);", helper)
        for path, name in (
            ("spi_slave_api.c", "spi_transaction_post_process_task"),
            ("spi_hd_slave_api.c", "spi_hd_rx_task"),
            ("spi_hd_slave_api.c", "spi_hd_tx_done_task"),
            ("spi_hd_slave_api.c", "spi_hd_tx_batch_task"),
            ("stats.c", "raw_tp_tx_task"),
            ("app_main.c", "send_task"),
            ("app_main.c", "recv_task"),
        ):
            with self.subTest(path=path, task=name):
                source = (fw / path).read_text()
                # The common app workers are externally visible, unlike
                # the transport-local workers handled by the extractor.
                if path == "app_main.c":
                    source = source.replace(f"\nvoid {name}(", f"\nstatic void {name}(", 1)
                body = extract_typed_function(source, name, "void")
                self.assertIn("esp_hosted_spi_idle_window(&last_idle_window);", body)

    def test_missing_source_path_fails_extraction(self):
        with self.assertRaises(ValueError):
            extract_function("static bool spi_foo(void) { return true; }",
                             "spi_is_dummy_rx")


if __name__ == "__main__":
    unittest.main()
