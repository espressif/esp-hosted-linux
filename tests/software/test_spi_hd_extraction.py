"""Ensure the SPI-HD runtime C checks actually execute extracted driver code."""
from pathlib import Path
import importlib.util
import sys
import unittest

ROOT = Path(__file__).resolve().parents[2]
SCRIPTS = ROOT / ".gitlab/ci/software"
sys.path.insert(0, str(SCRIPTS))
from run_usb_parser import extract_function, extract_typed_function

class SpiHdExtractionTests(unittest.TestCase):
    def test_batch_and_ack_paths_are_real_functions(self):
        source = (ROOT / "host/spi_hd/esp_spi_hd.c").read_text()
        for name in ("spihd_batch_fits", "spihd_combined_wrdma", "spihd_rx_ack_required"):
            with self.subTest(name=name):
                body = extract_function(source, name)
                self.assertIn("return ", body)
        self.assertIn("spihd_combined_wrdma(ctx, len, wr_lines)", source)
        self.assertIn("spihd_rx_ack_required(ctx, status, pending)", source)

    def test_peer_restart_requires_negotiated_new_session(self):
        source = (ROOT / "host/spi_hd/esp_spi_hd.c").read_text()
        restart = extract_typed_function(source, "spihd_request_peer_restart", "int")
        firmware = (
            ROOT / "esp/esp_driver/network_adapter/main/spi_hd_slave_api.c"
        ).read_text()
        self.assertIn("SPIHD_CAP_PEER_RESTART", restart)
        self.assertIn("SPIHD_CTRL_RESTART", restart)
        self.assertIn("!ctrl && (lo != new_lo || hi != new_hi)", restart)
        self.assertIn("SPIHD_CAP_PEER_RESTART", firmware)
        self.assertIn("spi_hd_check_restart();", firmware)

    def test_command_reserve_is_used_by_write_path(self):
        source = (ROOT / "host/spi_hd/esp_spi_hd.c").read_text()
        write = extract_typed_function(source, "spihd_write_packet", "int")
        self.assertIn("command = header->packet_type == PACKET_TYPE_COMMAND_REQUEST;", write)
        self.assertIn("prio = command ? PRIO_Q_HIGH", write)
        self.assertIn("spihd_tx_has_room(atomic_read(&ctx->tx_pending), command)", write)
        self.assertIn("!command && !spihd_tx_has_room(atomic_read(&ctx->tx_pending), false)", write)
        self.assertLess(write.index("spin_lock_irqsave"), write.index("spihd_tx_has_room"))
        self.assertLess(write.index("spihd_tx_has_room"), write.index("atomic_inc(&ctx->tx_pending)"))

    def test_firmware_rx_frame_pool_ownership_and_credit_backpressure(self):
        fw = (ROOT / "esp/esp_driver/network_adapter/main/spi_hd_slave_api.c").read_text()
        consume = extract_typed_function(fw, "spi_hd_consume_segment", "void")
        validate = extract_typed_function(fw, "spi_hd_validate_complete_frame", "bool")
        release = extract_typed_function(fw, "spi_hd_release_rx_frame", "void")
        reset = extract_typed_function(fw, "spi_hd_reset_assembly", "void")
        worker = extract_typed_function(fw, "spi_hd_rx_task", "void")
        cleanup = extract_typed_function(fw, "spi_hd_cleanup_resources", "void")
        self.assertNotIn("heap_caps_malloc", consume)
        self.assertIn("spi_hd_wait_queue_receive(s_rx_free_frames, &s_frame_buf)", consume)
        self.assertIn("out->free_buf_handle = spi_hd_release_rx_frame;", validate)
        self.assertIn("xQueueSend(s_rx_free_frames, &frame, 0)", release)
        self.assertIn("spi_hd_release_rx_frame(s_frame_buf)", reset)
        self.assertLess(consume.index("s_frame_buf = NULL;"), consume.index("spi_hd_queue_rx_frame(&frame)"))
        self.assertLess(worker.index("spi_hd_consume_segment("), worker.index("ret_trans->trans_len = 0;"))
        self.assertLess(cleanup.index("esp_hosted_spi_queues_destroy(spi_hd_rx_queue)"),
                        cleanup.index("uxQueueMessagesWaiting(s_rx_free_frames)"))
        self.assertLess(cleanup.index("uxQueueMessagesWaiting(s_rx_free_frames)"),
                        cleanup.index("vQueueDelete(s_rx_free_frames)"))
        self.assertLess(cleanup.index("vQueueDelete(s_rx_free_frames)"),
                        cleanup.index("heap_caps_free(s_rx_frame_pool[n])"))

    def test_local_cancellation_does_not_mask_controller_failure(self):
        source = (ROOT / "host/spi_hd/esp_spi_hd.c").read_text()
        worker = extract_typed_function(source, "spihd_work", "void")
        credit = extract_typed_function(source, "spihd_wait_tx_credit", "int")
        send = extract_typed_function(source, "spihd_send_frame", "int")
        self.assertEqual(credit.count("*cancelled = true;"), 3)
        self.assertIn("cancelled = false;", worker)
        self.assertIn("spihd_wait_tx_credit(ctx, cancelled)", send)
        self.assertIn("ctx->tx_inflight = true;", send)
        self.assertLess(worker.index("esp_cmd_transport_failed("),
                        worker.index("if (spihd_cancel_is_expected(ctx, cancelled))"))
        self.assertLess(worker.index("if (spihd_cancel_is_expected(ctx, cancelled))"),
                        worker.index("SPI-HD transmit failed"))
        policy = extract_typed_function(source, "spihd_cancel_is_expected", "bool")
        self.assertIn("!ctx->tx_inflight && !ctx->rx_inflight", policy)
        self.assertIn("return -ETIMEDOUT;", credit)

    def test_short_spi_message_is_not_success(self):
        source = (ROOT / "host/spi_hd/esp_spi_hd.c").read_text()
        sync = extract_typed_function(source, "spihd_sync_transfer", "int")
        self.assertIn("msg.actual_length != total", sync)
        self.assertLess(sync.index("ret = -EIO;"), sync.index("if (!ret)"))
        firmware = (ROOT / "esp/esp_driver/network_adapter/main/spi_hd_slave_api.c").read_text()
        consume = extract_typed_function(firmware, "spi_hd_consume_segment", "void")
        self.assertIn('spi_hd_transport_fatal("unaligned RX DMA segment"', consume)
        self.assertLess(consume.index("unaligned RX DMA segment"), consume.index("while (data && len)"))

    def test_firmware_e2h_slot_waits_for_host_read(self):
        fw = (ROOT / "esp/esp_driver/network_adapter/main/spi_hd_slave_api.c").read_text()
        done = extract_typed_function(fw, "spi_hd_tx_done_task", "void")
        queue = extract_typed_function(fw, "spi_hd_queue_dma", "esp_err_t")
        wait = extract_typed_function(fw, "spi_hd_wait_tx_consumed", "bool")
        isr = extract_typed_function(fw, "spi_hd_data_ready_cs_isr", "void IRAM_ATTR")
        # The slot and descriptor are released only after the host's read.
        self.assertLess(done.index("spi_hd_wait_tx_consumed()"),
                        done.index("spi_hd_release_tx_owner(desc)"))
        self.assertLess(done.index("spi_hd_wait_tx_consumed()"),
                        done.index("xSemaphoreGive(spi_hd_tx_sem)"))
        # Publication must not read the descriptor after the append.
        self.assertLess(queue.index("spi_slave_hd_data_t published = *trans;"),
                        queue.index("spi_slave_hd_append_trans("))
        self.assertIn(".trans = &published", queue)
        self.assertLess(queue.index("spi_hd_tx_track_begin()"),
                        queue.index("spi_slave_hd_append_trans("))
        # Notifications are hints: every wakeup re-polls the tracked state.
        self.assertLess(wait.index("spi_hd_tx_poll_locked()"), wait.index("ulTaskNotifyTake("))
        self.assertIn("spi_hd_tx_track_done(&s_tx_track)", wait)
        self.assertIn("spi_hd_check_restart()", wait)
        self.assertLess(isr.index("vTaskNotifyGiveFromISR"), isr.index("portEXIT_CRITICAL_ISR"))
        # Append mode has no EOF callback lowering Data Ready, and the weak
        # Data Ready drive is limited to append mode.
        self.assertNotIn(".cb_sent", fw)
        drive = fw.index("GPIO_DRIVE_CAP_0")
        guard = fw.rindex("#if", 0, drive)
        self.assertTrue(fw.startswith("#ifdef CONFIG_ESP_SPI_HD_DMA_APPEND", guard))
        self.assertNotIn("#endif", fw[guard:drive])

    def test_firmware_cs_isr_path_is_cache_safe(self):
        fw = (ROOT / "esp/esp_driver/network_adapter/main/spi_hd_slave_api.c").read_text()
        # The CS interrupt also runs during flash writes, which disable the
        # cache: it and everything it calls stay in IRAM and use the inline
        # GPIO LL. gpio_intr_enable() is task-only (the harness checks it).
        self.assertIn("ret = gpio_install_isr_service(ESP_INTR_FLAG_IRAM);", fw)
        self.assertNotIn("gpio_install_isr_service(0)", fw)
        for name, rtype in (("spi_hd_data_ready_cs_isr", "void"),
                            ("spi_hd_tx_poll_locked", "void"),
                            ("spi_hd_data_ready_apply_locked", "void"),
                            ("spi_hd_tx_track_sample", "bool"),
                            ("spi_hd_tx_track_unread", "bool"),
                            ("spi_hd_tx_track_done", "bool"),
                            ("spi_hd_data_ready_next", "bool"),
                            ("spi_hd_cs_high", "bool"),
                            ("spi_hd_cs_intr_disable", "void")):
            with self.subTest(name=name):
                body = extract_typed_function(fw, name, rtype + " IRAM_ATTR")
                for call in ("gpio_get_level(", "gpio_set_level(", "gpio_intr_disable(", "ESP_LOG"):
                    self.assertNotIn(call, body)

    def test_missing_ack_fails_extractor(self):
        with self.assertRaises(ValueError):
            extract_function("static bool spihd_other(void) { return true; }",
                             "spihd_rx_ack_required")


if __name__ == "__main__":
    unittest.main()
