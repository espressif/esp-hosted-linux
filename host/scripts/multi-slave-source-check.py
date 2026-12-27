#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Offline source-structure guard for the Hosted multi-adapter implementation.

This catches ownership, lifetime, compatibility and transport-glue regressions.
It is NOT a kernel build, race detector or hardware acceptance test.
"""
from __future__ import annotations

import re
import sys
from pathlib import Path

HOST = Path(__file__).resolve().parents[1]
FILES = {
    "main": "main.c",
    "boot": "esp_boot.c",
    "boot_header": "include/esp_boot.h",
    "ota": "esp_ota.c",
    "dispatch": "esp_transport.c",
    "make": "Makefile",
    "spi": "spi/esp_spi_duplex.c",
    "spi_frontend": "spi/esp_spi.c",
    "sdio": "sdio/esp_sdio.c",
    "usb": "usb/esp_usb.c",
    "spi_hd": "spi_hd/esp_spi_hd.c",
    "stats": "esp_stats.c",
    "bt": "esp_bt.c",
    "cmd": "esp_cmd.c",
    "cfg": "esp_cfg80211.c",
    "rcp": "esp_rcp.c",
    "debugfs": "esp_debugfs.c",
    "utils": "include/utils.h",
    "adapter": "include/esp.h",
    "backends": "include/esp_transport_backend.h",
    "tx": "include/esp_transport_tx.h",
    "if": "include/esp_if.h",
    "spi_common": "include/esp_spi_common.h",
    "kport": "include/esp_kernel_port.h",
}


def require(name: str, condition: bool, reason: str, errors: list[str]) -> None:
    if not condition:
        errors.append(f"{name}: {reason}")


def has_definition(source: str, symbol: str) -> bool:
    return bool(re.search(
        # Keep the match within one function header. The earlier pattern
        # allowed braces/newlines across unrelated code and could turn a
        # forward declaration followed by another function into a PASS.
        r"(?m)^[ \t]*(?:static[ \t]+)?(?:int|void|bool|u8|u16|u32)[ \t]+"
        + re.escape(symbol) + r"[ \t]*\([^;{}]*\)[ \t\n]*\{", source

    ))


def function_body(source: str, symbol: str) -> str:
    """Extract a top-level C definition, never a declaration or call."""
    match = re.search(
        r"(?ms)^(?![ \t])[^\n;{}]*\b" + re.escape(symbol) +
        r"\s*\([^;{}]*\)\s*\{(.*?)^\}", source)
    return match.group(1) if match else ""


def ordered(body: str, *steps: str) -> bool:
    """Check each operation exists after the preceding one."""
    offset = 0
    for step in steps:
        index = body.find(step, offset)
        if index < 0:
            return False
        offset = index + len(step)
    return True


def main() -> int:
    errors: list[str] = []
    src = {}
    for name, filename in FILES.items():
        file = HOST / filename
        if not file.is_file():
            errors.append(f"{name}: missing {file}")
            continue
        src[name] = file.read_text(encoding="utf-8")

    if len(src) != len(FILES):
        for problem in errors:
            print("FAIL:", problem, file=sys.stderr)
        return 1

    # Resolve the binding-release body once before any earlier invariant
    # refers to it (notably adapter log policy reset). This checker must
    # report structural failures rather than crash with UnboundLocalError.
    main_src = src["main"]
    release = re.search(
        r"(?s)void esp_free_binding_adapter\([^;{}]*\)\s*\{"
        r"(.*?)(?=\n\}\n)", main_src)
    release_body = release.group(1) if release else ""

    rx_admission = function_body(main_src, "esp_rx_work_allowed")
    require("RX teardown",
            all(flag in rx_admission for flag in
                ("ESP_TRANSPORT_REMOVING", "ESP_DRIVER_UNLOADING", "ESP_ALLOW_DEINIT")) and
            ordered(function_body(main_src, "esp_process_new_packet_intr"),
                    "esp_rx_work_allowed(adapter)", "queue_work(") and
            ordered(function_body(main_src, "esp_get_packets"),
                    "while (esp_rx_work_allowed(adapter)", "adapter->if_ops->read(adapter)"),
            "removal can continue RX reads or lose final deinit admission", errors)
    boot_metadata = function_body(main_src, "esp_clear_boot_metadata")
    require("binding",
            all(field in boot_metadata for field in
                ("capabilities, 0", "ext_capabilities, 0", "rcp_session_nonce, 0",
                 "radio_service_active, ESP_RADIO_SERVICE_NONE", "radio_service_flags, 0",
                 "chipset, ESP_FIRMWARE_CHIP_UNRECOGNIZED", "tx_aggr_size, 0")) and
            main_src.count("esp_clear_boot_metadata(adapter);") == 1 and
            "adapter = kzalloc(sizeof(*adapter), GFP_KERNEL);" in main_src and
            "esp_free_adapter(adapter);" in release_body,
            "physical rebind can retain suspend state or old BOOT metadata", errors)

    make = src["make"]
    require("Makefile", all(obj in make for obj in ("esp_transport.o", "esp_boot.o", "esp_ota.o")),
            "common dispatcher is not linked", errors)
    require("Makefile",
            "MODULE_NAME := esp_hosted" in make and
            "MODULE_NAME := esp32_$(target)" in make,
            "unified/standalone module naming contract regressed", errors)
    for name in ("spi", "sdio", "usb", "spi_hd"):
        require("Makefile", f"ESP_BUILD_{name.upper()}" in make,
                f"{name} compile guard missing", errors)
        require("Makefile", f"{'spi' if name == 'spi_hd' else name} hosted" in make,
                f"{name} is not included by target=hosted", errors)
    require("SPI-HD",
            "ESP_BUILD_SPI_HD" in make and
            "esp_spi_init_interface_layer" in src["dispatch"] and
            "esp_spi_hd_set_default_clock" in src["dispatch"] and
            "spi/esp_spi_duplex.o" in make and
            src["spi_frontend"].count("spi_register_driver(") == 1 and
            all("spi_register_driver(" not in src[name] for name in ("spi", "spi_hd")) and
            "esp_spi_duplex_probe" in src["spi_frontend"] and
            "esp_spi_hd_probe" in src["spi_frontend"] and
            ".chipset_mask = ESP_SPI_HD_CHIPSET_MASK" in src["spi_hd"] and
            ".adjust_clock = esp_spi_hd_adjust_clock" in src["spi_hd"] and
            ".shutdown = esp_spi_hd_shutdown" in src["spi_hd"] and
            "esp_spi_hd_deinit_module" not in src["dispatch"] and
            "esp_spi_hd_deinit_module" not in src["spi_hd"] and
            "int esp_init_interface_layer(" not in src["spi_hd"] and
            "void esp_deinit_interface_layer(" not in src["spi_hd"] and
            "int esp_validate_chipset(" not in src["spi_hd"] and
            "int esp_adjust_spi_clock(" not in src["spi_hd"] and
            "int esp_deinit_module(" not in src["spi_hd"],
            "SPI-HD bypasses or duplicates the common transport dispatcher",
            errors)

    common = ("esp_init_interface_layer", "esp_deinit_interface_layer",
              "esp_validate_chipset", "esp_adjust_transport_clock",
              "esp_transport_shutdown")
    for fn in common:
        require("dispatcher", has_definition(src["dispatch"], fn),
                f"missing {fn} implementation", errors)
    require("dispatcher", "esp_stop_binding_admission();" in src["dispatch"],
            "failure unwind does not close cross-bus probe admission", errors)
    require("RAW_TP",
            "#if TEST_RAW_TP\nint esp_raw_tp_state_init(" in src["stats"] and
            src["stats"].count("int esp_raw_tp_state_init(") == 2 and
            "esp_raw_tp_tx_failed_run(ctx->adapter," in src["spi_hd"] and
            "esp_raw_tp_queue_resume(adapter)" in src["spi_hd"] and
            "esp_raw_tp_queue_pause(ctx->adapter)" in src["spi_hd"] and
            "spihd_tx_dequeued(ctx)" in src["spi_hd"] and
            "++ctx->rx_retries" in src["spi_hd"] and
            "esp_raw_tp_set_seq(" not in src["spi_hd"] and
            "esp_raw_tp_tx_complete(ctx->adapter," in src["spi_hd"] and
            not re.search(r"esp_raw_tp_queue_resume\s*\(\s*\)", src["spi_hd"]) and
            not re.search(r"esp_raw_tp_tx_seq_get\s*\(\s*\)", src["spi_hd"]),
            "raw-throughput compile guard/API drift regressed in SPI-HD",
            errors)

    # The common control dispatcher used to snapshot if_context but could
    # race a USB context free before calling its vendor-control backend.
    # Keep a binding read reference through every backend invocation, and
    # reject requests once physical removal has started.
    dispatch = src["dispatch"]
    acquire = dispatch.split("static bool esp_transport_acquire(", 1)
    acquire = acquire[1].split("static void esp_transport_release(", 1)[0] if len(acquire) == 2 else ""
    require("dispatcher",
            "down_read(&adapter->binding_sem)" in acquire and
            "up_read(&adapter->binding_sem)" in acquire and
            "ESP_TRANSPORT_REMOVING" in acquire and
            "smp_load_acquire(&adapter->if_context)" in acquire,
            "physical binding is not pinned/revoked across a dispatch", errors)
    require("dispatcher",
            dispatch.count("if (!esp_transport_acquire(adapter, &guard, false))") == 2 and
            dispatch.count("if (!esp_transport_acquire(adapter, &guard, true))") == 1 and
            "ESP_DRIVER_UNLOADING" in acquire and "ESP_ALLOW_DEINIT" in acquire and
            dispatch.count("esp_transport_release(adapter);") == 3,
            "configuration/interrupt/teardown dispatcher loses its binding guard", errors)
    # Queue completion owns per-session counters. USB context memory must
    # remain alive until the adapter binding's write guard drains readers,
    # while physical queues/skb destructors drain before adapter release.
    usb = src["usb"]
    usb_unbind = usb.split("static void esp_usb_disconnect(", 1)
    usb_unbind = usb_unbind[1].split("static const struct usb_device_id", 1)[0] if len(usb_unbind) == 2 else ""
    usb_release = function_body(usb, "esp_usb_release_context")
    usb_failed = usb.split("fail_bound:", 1)[-1].split(
        "static void esp_usb_disconnect(", 1)[0]
    require("USB",
            "esp_usb_release_context(ctx)" in usb_unbind and
            "esp_usb_release_context(ctx)" in usb_failed and
            ordered(usb_release, "esp_mark_transport_removing(adapter)",
                    "esp_stop_adapter_control_work(adapter)",
                    "esp_usb_quiesce_context(ctx)",
                    "esp_drain_adapter_work(adapter)",
                    "esp_remove_card(adapter, false)",
                    "esp_free_binding_adapter(adapter)",
                    "esp_usb_free_context(ctx)"),
            "probe rollback/unplug may free context before guarded binding drains", errors)
    require("USB",
            ".soft_unbind = 1" in usb and
            ordered(usb_unbind, "USB_STATE_NOTATTACHED",
                    "esp_prepare_adapter_for_remove(ctx->adapter)",
                    "esp_usb_release_context(ctx)") and
            ordered(function_body(usb, "esp_usb_quiesce"),
                    "ctx->running = false", "ctx->tx_quiesced = true",
                    "cancel_work_sync(&ctx->tx_work)",
                    "usb_kill_anchored_urbs(&ctx->tx_anchor)",
                    "wait_event(ctx->tx_drain_wait",
                    "usb_kill_urb(ctx->rx_slot[i].urb)",
                    "cancel_work_sync(&ctx->cmd_fail_work)",
                    "ctx->cmd_fail_pending = false;",
                    "if (disconnect)",
                    "cancel_work_sync(&ctx->stateful_fail_work)"),
            "USB soft unbind must retain endpoints for deinit and drain its own URBs", errors)
    spihd_release = function_body(src["spi_hd"], "spihd_release_context")
    require("SPI-HD",
            "bool published = adapter && READ_ONCE(adapter->if_context) == ctx;" in spihd_release and
            ordered(spihd_release, "spihd_set_state(ctx, SPIHD_STOPPED)",
                    "esp_mark_transport_removing(adapter)",
                    "esp_stop_adapter_control_work(adapter)",
                    "devm_free_irq(", "cancel_work_sync(&ctx->reset_work)",
                    "cancel_work_sync(&ctx->work)", "esp_drain_adapter_work(adapter)",
                    "spihd_purge_queues(ctx)", "esp_remove_card(adapter, false)",
                    "destroy_workqueue(ctx->workqueue)", "esp_spi_restore_config(spi,",
                    "esp_free_binding_adapter(adapter)", "kfree(ctx)"),
            "SPI-HD release may retire binding before endpoints or bus resources", errors)
    for name in ("spi", "sdio", "usb", "spi_hd"):
        source = src[name]
        require(name, "esp_alloc_binding_adapter(" in source,
                "per-device adapter arbitration bypassed", errors)
        require(name, "esp_free_binding_adapter(" in source,
                "binding release bypasses the common arbiter", errors)
        singleton = re.search(
            rf"(?m)^\s*static\s+struct\s+esp_{name}_context\s+\w+\s*(?:=|;)",
            source,
        )
        require(name, singleton is None,
                "static physical transport context has returned", errors)
        for symbol in ("esp_init_interface_layer", "esp_deinit_interface_layer",
                       "esp_validate_chipset", "esp_adjust_transport_clock"):
            require(name, not has_definition(source, symbol),
                    f"duplicate generic backend symbol {symbol}", errors)
    require("main", "esp_binding_shutdown" in src["main"] and
            "esp_stop_binding_admission()" in src["main"],
            "module unwind is not fenced against new probes", errors)
    require("main",
            "esp_binding_probe_inflight" in src["main"] and
            "wait_event(esp_binding_probe_waitq" in src["main"] and
            "void esp_binding_probe_complete(struct esp_adapter *adapter)" in src["main"] and
            all("esp_binding_probe_complete(" in src[name]
                for name in ("spi", "sdio", "usb", "spi_hd")),
            "module exit can race an admitted but incomplete physical probe", errors)
    require("management",
            "static bool esp_management_ready_locked(" in src["main"] and
            src["main"].count("esp_management_ready_locked(adapter)") >= 5 and
            "READ_ONCE(adapter->management_ready)" in src["main"] and
            "WRITE_ONCE(adapter->management_ready, false);" in src["main"] and
            "WRITE_ONCE(adapter->management_ready, true);" in src["main"],
            "per-device control can address a partially published binding", errors)
    require("main",
            "void esp_mark_all_adapters_unloading(void)" in src["main"] and
            "list_for_each_entry(entry, &esp_adapter_registry, registry_node)" in src["main"] and
            "set_bit(ESP_DRIVER_UNLOADING, &entry->state_flags);" in src["main"] and
            "void esp_prepare_adapter_for_remove(" in src["main"] and
            "esp_mark_all_adapters_unloading();" in src["main"] and
            all("esp_prepare_adapter_for_remove(" in src[name]
                for name in ("spi", "usb", "spi_hd")) and
            "esp_prepare_adapter_for_remove(" not in src["sdio"] and
            "esp_deinit_interface_layer();" in src["main"] and
            ordered(function_body(src["main"], "esp_prepare_adapter_for_remove"),
                    "esp_cmd_abort_waiters(adapter)", "down_write(&adapter->binding_sem)",
                    "up_write(&adapter->binding_sem)", "esp_stop_adapter_control_work(adapter)",
                    "cmd_deinit_interface(priv)") and
            "READ_ONCE(adapter->fw_publication) == ESP_BOOT_IDLE" in
            function_body(src["main"], "esp_prepare_adapter_for_remove") and
            ordered(function_body(src["dispatch"], "esp_init_interface_layer"),
                    "esp_stop_binding_admission()", "esp_mark_all_adapters_unloading()",
                    "transport_drivers[--i].exit()"),
            "module exit does not fence and gracefully quiesce every live adapter",
            errors)
    # An attached SPI device is modified at boot/firmware negotiation;
    # physical remove must return the controller fields to their pre-bind
    # values. Probe-error-only restoration is insufficient after a rebind.
    spi_release = function_body(src["spi"], "esp_spi_release_published_context")
    spi_cancel = function_body(src["spi"], "esp_spi_cancel_work")
    require("SPI", "cancel_work_sync(&context->spi_work)" in spi_cancel and
            "cancel_work_sync(&context->tx_work)" in spi_cancel,
            "SPI teardown leaves one of the transfer works running", errors)
    require("SPI",
            "esp_spi_release_published_context(context, false)" in src["spi"] and
            "esp_spi_release_published_context(context, true)" in src["spi"] and
            ordered(spi_release, "esp_mark_transport_removing(adapter)",
                    "esp_stop_adapter_control_work(adapter)",
                    "cancel_work_sync(&context->reset_work)",
                    "esp_spi_release_irqs(context, spi)",
                    "esp_spi_cancel_work(context)",
                    "esp_drain_adapter_work(adapter)",
                    "esp_remove_card(adapter, false)",
                    "esp_spi_restore_config(spi,",
                    "esp_spi_release_context(context)") and
            "if (reset_peer)" in spi_release and
            src["spi"].count("esp_spi_restore_config(spi,") == 1 and
            "esp_spi_restore_config(spi," in src["spi_hd"] and
            "ret = spi_setup(spi);" in src["spi_common"] and
            all(field in src["spi_common"] for field in
                ("spi->max_speed_hz = speed;", "spi->mode = mode;",
                 "spi->bits_per_word = bits;")) and
            "context->spi_setup_attempted = true;\n\tstatus = spi_setup(spi);" in src["spi"],
            "SPI probe/remove does not restore original controller settings", errors)
    require("SPI", "cancel_work_sync(&context->spi_work)" in src["spi"] and
            "esp_spi_release_context(context)" in src["spi"],
            "SPI probe cleanup contract missing", errors)
    # A module-level SDIO clock override must be scoped to probe lifetime.
    # The MMC core may change its clock after probe, so restore only when
    # the host still has the exact rate written by this binding.
    sdio_release = function_body(src["sdio"], "esp_sdio_release_context")
    require("SDIO",
            "host->ios.clock == context->applied_host_clock_hz" in src["sdio"] and
            "context->original_host_clock_hz = host->ios.clock" in src["sdio"] and
            "esp_sdio_release_context(context, true)" in function_body(src["sdio"], "esp_remove") and
            "fail_initialized:\n\tesp_sdio_release_context(context, false);" in src["sdio"] and
            "bool close_session = orderly" in sdio_release and
            "esp_snapshot_base_mac(adapter, mac, NULL)" in sdio_release and
            "test_bit(ESP_INIT_DONE, &adapter->state_flags)" in sdio_release and
            ordered(sdio_release, "esp_mark_transport_removing(adapter)",
                    "esp_stop_adapter_control_work(adapter)",
                    "kthread_stop(context->tx_thread)",
                    "sdio_release_irq(context->func)",
                    "cancel_delayed_work_sync(&context->rx_len_retry_work)",
                    "esp_drain_adapter_work(adapter)",
                    "cancel_delayed_work_sync(&context->rx_len_retry_work)",
                    "if (close_session && context->func",
                    "!test_bit(ESP_DUPLICATE_IDENTITY, &adapter->state_flags)",
                    "esp_sdio_generate_slave_intr(context, BIT(ESP_CLOSE_DATA_PATH));",
                    "esp_remove_card(adapter, false)",
                    "esp_sdio_restore_host_clock(context);",
                    "deinit_sdio_func(context)",
                    "esp_sdio_free_dma_bufs(context)",
                    "esp_free_binding_adapter(adapter)"),
            "SDIO release must drain callbacks and restore clock before freeing binding", errors)
    require("SDIO", "esp_sdio_fail_probe(context, ret)" in src["sdio"] and
            "esp_sdio_unclaim_binding(context)" in src["sdio"],
            "SDIO probe cleanup contract missing", errors)
    require("USB", "usb_kill_urb(ctx->rx_slot[i].urb)" in src["usb"] and
            "esp_usb_release_context(ctx)" in src["usb"],
            "USB URB/context teardown missing", errors)
    # Only historical global debugfs files remain; no inode carries an
    # adapter pointer across physical removal. Per-device sysfs is canonical.
    debugfs = src["debugfs"]
    require("debugfs",
            'debugfs_create_file("log_level", 0644' in debugfs and
            'debugfs_create_file("version", 0444' in debugfs and
            debugfs.count("debugfs_create_file(") == 2 and
            "esp_get_single_adapter_firmware_version(" in debugfs and
            "i_private" not in debugfs and "file->private_data" not in debugfs,
            "debugfs must not duplicate per-device management or retain adapter pointers", errors)
    require("compat",
            "esp_ida_alloc(" in src["main"] and "esp_ida_free(" in src["main"] and
            "ida_simple_get" in src["kport"] and "ida_simple_remove" in src["kport"] and
            "KERNEL_VERSION(4, 19, 0)" in src["kport"],
            "Linux 4.9-4.18 IDA compatibility bridge missing", errors)
    require("debugfs",
            "DEBUGFS_TODO" not in debugfs and
            "LOG_BUFFER_SIZE" not in debugfs and
            "write_to_buffer(" not in debugfs,
            "disabled alternate debugfs logger scaffolding returned",
            errors)
    # A userfaultfd stall in copy_from_user() must not hold the adapter
    # lifetime read lock. The writer prepares bytes in a reusable staging
    # buffer and only then reserves credits and enters the transport.
    send = re.search(
        r"(?s)static int esp_rcp_send_chunk\(.*?(?=static ssize_t esp_rcp_write\()",
        src["rcp"],
    )
    writer = re.search(
        r"(?s)static ssize_t esp_rcp_write\(.*?(?=#if \(LINUX_VERSION_CODE)",
        src["rcp"],
    )
    require("RCP", bool(send and writer) and
            "copy_from_user(" not in send.group(0) and
            "down_read(&ref->io_sem)" in send.group(0) and
            "esp_rcp_reserve_tx_slot(file)" in send.group(0) and
            "copy_from_user(staging," in writer.group(0) and
            writer.group(0).index("copy_from_user(staging,") <
            writer.group(0).index("esp_rcp_send_chunk(file, staging,") and
            "kfree(staging)" in writer.group(0),
            "RCP user-address copy may block adapter unplug", errors)
    require("RCP", bool(writer) and
            "result = done ? done : -ENODEV;" in writer.group(0),
            "RCP recovery can discard an already accepted partial write count",
            errors)
    # The mixed core calls one renamed set of C entry points per backend.
    # A missing or duplicate generic implementation breaks modpost/linking;
    # check the definitions rather than trusting only a listed header.
    for name in ("spi", "sdio", "usb"):
        owner = "spi_frontend" if name == "spi" else name
        for suffix in ("init_interface_layer", "deinit_interface_layer"):
            symbol = f"esp_{name}_{suffix}"
            require(name, has_definition(src[owner], symbol),
                    f"missing backend target {symbol}", errors)
            require("header", f"{symbol}(" in src["backends"],
                    f"declaration missing for {symbol}", errors)
    for name, prefix in (("spi", "esp_spi_duplex"), ("spi_hd", "esp_spi_hd")):
        for suffix in ("probe", "remove", "set_default_clock"):
            symbol = f"{prefix}_{suffix}"
            require(name, has_definition(src[name], symbol) and
                    f"{symbol}(" in src["backends"],
                    f"missing per-device SPI engine target {symbol}", errors)
    for name in ("spi", "sdio", "usb", "spi_hd"):
        require(name, all(field in src[name] for field in
                          (".chipset_mask =", ".wlan_cap =",
                           ".tx_aggregate_max =", ".tx_aggregate_align =")),
                "backend BOOT admission policy missing", errors)
        require(name, ".reset_target =" in src[name],
                "backend has no reset operation", errors)
    for name in ("spi", "spi_hd"):
        require(name, f".adjust_clock = esp_{name}_adjust_clock" in src[name],
                "SPI clock negotiation callback missing", errors)
    for name in ("usb", "spi_hd"):
        require(name, f".shutdown = esp_{name}_shutdown" in src[name],
                "graceful shutdown callback missing", errors)
    for name in ("spi", "sdio"):
        require(name, not has_definition(src[name], f"esp_{name}_deinit_module"),
                "obsolete transport-specific module teardown returned", errors)
    require("RCP", "ref->miscdev.mode = 0600;" in src["rcp"],
            "per-session misc endpoint is not explicitly restricted", errors)
    require("RCP", "struct esp_rcp_ref" in src["rcp"] and
            "kref_get(&ref->refs)" in src["rcp"] and
            "down_read(&ref->io_sem)" in src["rcp"],
            "RCP FD/TX lifetime guard missing", errors)
    # These assertions intentionally address different ownership stages.
    # A partial migration must not silently recreate the original singleton.
    for forbidden in ("static struct esp_rcp_ref rcp_", "esp_get_adapter(",
                      "static struct sk_buff_head rcp_rx_q"):
        require("RCP", forbidden not in src["rcp"],
                f"session-global ownership reintroduced: {forbidden}", errors)
    require("RCP", "misc_register(&ref->miscdev)" in src["rcp"] and
            "misc_deregister(&ref->miscdev)" in src["rcp"],
            "RCP misc device is no longer per-session", errors)
    require("RCP", "skb->destructor = esp_rcp_tx_destructor" in src["rcp"]
            and "kref_put(&ref->refs, esp_rcp_ref_release)" in src["rcp"],
            "TX SKB destructor does not hold independent RCP lifetime", errors)
    require("RCP", "atomic_inc(&ref->open_cancel_epoch)" in src["rcp"] and
            "wake_up_all(&ref->session_wait)" in src["rcp"],
            "open nonce waiter may hang during recovery/unplug", errors)
    # Asynchronous TX bookkeeping is a lifetime contract, not merely a
    # queue-depth statistic: an RCP skb must retain its kref until the SPI
    # physical transfer, SDIO aggregate CMD53 or USB URB completion.
    spi_worker = re.search(
        r"(?s)static void esp_spi_transact\(.*?(?=static void spi_release_reset_gpio)",
        src["spi"],
    )
    spi_worker_src = spi_worker.group(0) if spi_worker else ""
    spi_copy = spi_worker_src.find("esp_tx_copy_frame(")
    spi_gate = spi_worker_src.find("if (!spi_accepting_work(context))", spi_copy)
    spi_early_free = spi_worker_src.find("dev_kfree_skb(src_skb)", spi_gate)
    spi_xfer = spi_worker_src.find("spi_sync_transfer(", spi_gate)
    # The pre-transfer rejection branch correctly frees its skb and returns.
    # Both branches after the actual spi_sync_transfer must also release it.
    require("SPI", spi_copy >= 0 and spi_gate > spi_copy and
            spi_early_free > spi_gate and spi_xfer > spi_early_free and
            spi_worker_src[spi_xfer:].count("dev_kfree_skb(src_skb)") >= 2,
            "SPI source/RCP skb must survive an admitted physical transfer",
            errors)
    sdio_tx = re.search(
        r"(?s)static int tx_process\(.*?(?=static struct esp_sdio_context \*init_sdio_func)",
        src["sdio"],
    )
    sdio_tx_src = sdio_tx.group(0) if sdio_tx else ""
    require("SDIO",
            "struct sk_buff *rcp_commit_skb = NULL;" in sdio_tx_src and
            "rcp_commit_skb = tx_skb;" in sdio_tx_src and
            sdio_tx_src.count("dev_kfree_skb(rcp_commit_skb)") >= 2 and
            "tx_skb->len < sizeof(struct esp_payload_header)" in sdio_tx_src,
            "RCP skb must survive CMD53 and truncated skb cannot expose wire header",
            errors)
    require("USB",
            "dev_kfree_skb_any(tx->skb)" in src["usb"] and
            "esp_usb_tx_complete" in src["usb"] and
            "tx->skb = skb;" in src["usb"],
            "USB RCP skb lifetime must be carried through URB completion",
            errors)
    # Shared purge detaches and accounts under the queue lock, then wakes
    # command waiters and releases endpoint-owned skbs outside that lock.
    purge = re.search(
        r"(?s)static inline void esp_purge_tx_queue\([^;{}]*\)\s*\{(.*?)\n\}",
        src["tx"])
    purge_body = purge.group(1) if purge else ""
    require("TX", bool(purge) and
            0 <= purge_body.find("spin_lock_irqsave(&queue->lock") <
            purge_body.find("__skb_dequeue(queue)") <
            purge_body.find("atomic_dec_if_positive(pending)") <
            purge_body.find("atomic_set(items, 0)") <
            purge_body.find("spin_unlock_irqrestore(&queue->lock") <
            purge_body.find("esp_cmd_transport_failed(adapter") <
            purge_body.find("dev_kfree_skb_any(skb)") and
            "skb_headlen(skb) >= sizeof(struct esp_payload_header)" in purge_body and
            purge_body.find("skb_headlen(skb)") <
            purge_body.find("header->if_type == ESP_TEST_IF") and
            all("esp_purge_priority_queues(" in src[name]
                for name in ("spi", "sdio", "spi_hd")),
            "TX purge bypasses safe queue accounting or header validation", errors)
    # The worker must validate dequeued skbs as well as initial TX
    # admission. Recovery may leave an undersized queued skb, and a dropped
    # TX frame must not suppress an unrelated advertised RX transaction.
    spi_rx = re.search(
        r"(?s)static int process_rx_buf\([^;{}]*\)\s*\{(.*?)\n\}",
        src["spi"],
    )
    spi_rx_body = spi_rx.group(0) if spi_rx else ""
    spi_worker_body = spi_worker_src
    require("SPI",
            "skb->len < sizeof(*header)" in spi_rx_body and
            spi_rx_body.find("skb->len < sizeof(*header)") <
            spi_rx_body.find("spi_is_dummy_rx(header)"),
            "SPI RX inspects a truncated Hosted header",
            errors)
    require("SPI",
            "src_skb->len < sizeof(*payload_header)" in spi_worker_body and
            spi_worker_body.find("src_skb->len < sizeof(*payload_header)") <
            spi_worker_body.find("payload_header = (struct esp_payload_header *)src_skb->data"),
            "SPI worker dereferences a short queued TX header",
            errors)
    # All backends validate the wire bounds and command length in one helper.
    require("TX", "esp_host_wire_span_valid(len, offset, available, NULL)" in src["tx"] and
            "len >= sizeof(struct command_header)" in src["tx"],
            "common TX validation is incomplete", errors)
    prepare = function_body(src["tx"], "esp_tx_prepare")
    require("TX", ordered(prepare, "skb->len < sizeof", "skb_linearize(skb)",
                          "esp_tx_frame_valid("),
            "TX must linearize before reading the Hosted header", errors)
    # A backend that copies page fragments keeps them, but checks the same.
    prepare_paged = function_body(src["tx"], "esp_tx_prepare_paged")
    require("TX", ordered(prepare_paged, "skb->len < sizeof", "skb->len > max_len",
                          "skb_linearize(skb)", "esp_tx_frame_valid("),
            "paged TX must be validated like linear TX", errors)
    for transport, writer_name, prepare_name in (
        ("spi", "write_packet", "esp_tx_prepare_paged("),
        ("sdio", "write_packet", "esp_tx_prepare("),
        ("usb", "esp_usb_write", "esp_tx_prepare("),
        ("spi_hd", "spihd_write_packet", "esp_tx_prepare("),
    ):
        writer = re.search(
            r"(?s)static int " + writer_name + r"\([^;{}]*\)\s*\{(.*?)\n\}",
            src[transport],
        )
        body = writer.group(1) if writer else ""
        validation = body.find(prepare_name)
        publish = body.find("skb_queue_tail(")
        require(transport, bool(writer) and 0 <= validation < publish,
                "wire validation must precede TX publication", errors)
    # Context acquisition validates the exact backend and typed owner.
    context_helper = function_body(src["if"], "esp_transport_context")
    require("transport",
            ordered(context_helper, "if (!adapter)", "smp_load_acquire(&adapter->if_context)",
                    "READ_ONCE(adapter->if_type) != type", "READ_ONCE(adapter->if_ops) != ops"),
            "missing acquire-ordered backend identity validation", errors)
    for transport, helper, owner, bus, ops in (
        ("spi", "esp_spi_adapter_context", "context", "SPI", "if_ops"),
        ("sdio", "esp_sdio_adapter_context", "context", "SDIO", "if_ops"),
        ("usb", "esp_usb_adapter_context", "ctx", "USB", "esp_usb_if_ops"),
        ("spi_hd", "spihd_adapter_context", "ctx", "SPI", "spihd_if_ops"),
    ):
        body = function_body(src[transport], helper)
        require(transport,
                "esp_transport_context(adapter, ESP_IF_TYPE_" + bus + ", &" + ops + ")" in body and
                "READ_ONCE(" + owner + "->adapter) == adapter" in body and
                "smp_load_acquire(&adapter->if_context)" not in src[transport],
                "typed context must use shared acquisition and check its owner", errors)
    for transport, callbacks in (
        ("spi", ("read_packet", "write_packet", "esp_spi_recover_transport")),
        ("sdio", ("esp_sdio_quiesce_for_fw_reset", "esp_sdio_reinit_after_fw_reset",
                  "esp_sdio_recover_transport_inner", "read_packet", "write_packet")),
        ("usb", ("esp_usb_read", "esp_usb_write", "esp_usb_recover_transport")),
    ):
        for callback in callbacks:
            body = function_body(src[transport], callback)
            require(transport, body.count("esp_" + transport + "_adapter_context(adapter)") == 1,
                    f"{callback}: missing or repeated typed context acquisition", errors)
    require("SDIO",
            "if (sdio_ret)" in src["sdio"] and
            "*sdio_ret = -ENOMEM;" in src["sdio"] and
            "esp_sdio_free_dma_bufs(context);" in src["sdio"],
            "SDIO probe allocation failure does not preserve -ENOMEM", errors)
    require("SDIO",
            "esp_sdio_claim_reset_request(context, &attempt_id)" in src["sdio"] and
            "esp_sdio_arm_soft_reset(struct esp_sdio_context *context, u32 attempt_id)" in src["sdio"] and
            "esp_reset_attempt_current_locked(adapter, context->reset_request_attempt)" in src["sdio"] and
            "context->soft_reset_attempt_id = adapter->fw_boot_attempt_id" in src["sdio"] and
            "context->hard_reset_attempt_id = attempt_id" in src["sdio"] and
            "esp_complete_reset_attempt(adapter, attempt_id, ret)" in src["sdio"] and
            "esp_complete_reset_attempt(adapter, attempt_id, ret)" in src["usb"] and
            "soft_reset_attempts" not in src["sdio"] and
            "reset_budget_lock" not in src["sdio"] and
            "commit_fw_recovery" not in src["main"],
            "SDIO reset must consume only common attempt tokens", errors)

    # Queued TX command sequence bookkeeping must stay inside the wire
    # header's declared payload, even when skb includes padding bytes.
    require("TX",
            "esp_tx_get_cmd_info(const struct sk_buff *skb" in src["tx"] and
            "!esp_tx_frame_valid(hdr, skb->len)" in src["tx"] and
            "skb_headlen(skb) < sizeof(*hdr)" in src["tx"] and
            "offset + sizeof(*cmd) > skb_headlen(skb)" in src["tx"] and
            all("esp_tx_get_cmd_info(" in src[name]
                for name in ("spi", "sdio", "usb", "spi_hd")),
            "TX command metadata bypasses common wire bounds validation", errors)
    require("RX",
            "if (!len || !ESP_OFFSET_VALID(offset)" in src["main"] and
            "len < ETH_HLEN" in src["main"] and
            "payload_header->packet_type == PACKET_TYPE_EAPOL" in src["main"],
            "common RX must reject zero and truncated Ethernet frames", errors)
    require("SDIO",
            "ESP_SDIO_TX_STALL_RECOVERY_MS" in src["sdio"] and
            "ESP_SDIO_TX_CREDIT_TIMEOUT" in src["sdio"] and
            "ret = -ETIMEDOUT;" in src["sdio"],
            "SDIO credit starvation has no bounded recovery path", errors)
    require("SDIO",
            "wait_event_interruptible_timeout(context->tx_waitq" in src["sdio"] and
            "wake_up(&context->tx_waitq);" in src["sdio"] and
            "if (READ_ONCE(adapter->host_sleep))" in src["sdio"],
            "SDIO suspended TX worker is polling or missing a wake boundary", errors)
    # A secondary-radio-only firmware is allowed to have no Wi-Fi station.
    # Management commands use the adapter-owned pool and retain unbind fencing.
    ota_start = re.search(
        r"(?s)int esp_start_ota\([^;{}]*\)\s*\{(.*?)\n\}",
        src["ota"],
    )
    ota_body = ota_start.group(1) if ota_start else ""
    require("OTA",
            "ESP_DRIVER_UNLOADING" in ota_body and
            "ESP_TRANSPORT_REMOVING" in ota_body and
            "adapter->priv" not in ota_body and
            all(f"cmd_process_ota_{stage}(adapter" in ota_body
                for stage in ("start", "write", "end")) and
            "esp_ota_finish_or_recover(adapter, ret)" in ota_body,
            "OTA may depend on an absent station channel or unbound slave",
            errors)

    # Version writes during BOOT and reads from sysfs/debugfs/unbind
    # must use a single adapter-owned snapshot lock.
    require("version",
            "spin_lock_init(&adapter->firmware_version_lock)" in src["main"] and
            "spin_lock_irqsave(&adapter->firmware_version_lock" in src["main"] and
            "esp_hosted_firmware_version_show" in src["main"] and
            "dev_attr_esp_hosted_firmware_version" in src["main"],
            "firmware version snapshot is shared/torn or lacks sysfs identity",
            errors)
    require("sysfs",
            all(f"static DEVICE_ATTR_RO(esp_hosted_{name});" in src["main"]
                for name in ("firmware_version", "capabilities", "state")),
            "read-only per-device diagnostics are missing", errors)

    # Log overrides belong to a physical binding; sysfs writes are serialized
    # with removal by the management lock.
    require("logging",
            "static int esp_adapter_log_level_set(" in src["main"] and
            "mutex_lock(&esp_management_lock);" in src["main"] and
            "esp_registry_remove(adapter)" in release_body and
            "WRITE_ONCE(adapter->log_level_override, -1);" in src["main"] and
            "esp_adapter_log_level_set(adapter, level)" in src["main"],
            "old per-device logging policy can leak to a new physical binding",
            errors)

    # Per-adapter logging is optional for ordinary module messages but
    # mandatory for targetable error/recovery paths. The default global
    # module level remains in effect unless the adapter override is set.
    log_src = (HOST / "esp_log.c").read_text(encoding="utf-8")
    util_hdr = (HOST / "include/utils.h").read_text(encoding="utf-8")
    require("logging",
            "void esp_logger_adapter(" in log_src and
            "READ_ONCE(adapter->log_level_override)" in log_src and
            "esp_adapter_info(adapter," in src["main"] and
            "static DEVICE_ATTR(esp_hosted_log_level, 0600," in src["main"] and
            "&dev_attr_esp_hosted_log_level" in src["main"] and
            util_hdr.find("struct esp_adapter;") <
            util_hdr.find("void esp_logger_adapter("),
            "adapter-specific logging or targetable verbosity is missing",
            errors)

    # The production radio-policy status interface distinguishes a
    # request being queued from one actually applied by firmware and the
    # secondary endpoint publication worker.
    require("radio-service",
            "radio_service_request_generation" in src["main"] and
            "radio_service_applied_generation" in src["main"] and
            "radio_service_canceled_generation" in src["main"] and
            "radio_service_failed_generation" in src["main"] and
            "esp_hosted_radio_service_status_show" in src["main"] and
            "static DEVICE_ATTR_RO(esp_hosted_radio_service_status);" in src["main"] and
            "adapter->radio_service_applied_generation = request_generation;" in src["main"],
            "radio service request and applied generations are conflated",
            errors)

    # Production controls must not depend on optional debugfs. Every
    # physical bus publishes the same privileged sysfs controls and removes
    # them before freeing/recycling the owning adapter.
    for name, mode in (
        ("esp_hosted_radio_service", "0600"),
        ("esp_hosted_raw_tp_mode", "0600"),
    ):
        require("sysfs",
                f"static DEVICE_ATTR({name}, {mode}," in src["main"],
                f"missing privileged per-device {name} sysfs control", errors)
    require("sysfs",
            "static DEVICE_ATTR_RO(esp_hosted_radio_service_active);" in src["main"] and
            "static DEVICE_ATTR_WO(esp_hosted_ota_path);" in src["main"] and
            "static DEVICE_ATTR_WO(esp_hosted_reset);" in src["main"] and
            "esp_hosted_device_attrs[]" in src["main"] and
            "sysfs_create_group(&dev->kobj, &esp_hosted_device_group)" in src["main"] and
            "sysfs_remove_group(&dev->kobj, &esp_hosted_device_group)" in src["main"] and
            "esp_hosted_sysfs_adapter" in src["main"] and
            "ESP_TRANSPORT_REMOVING" in src["main"],
            "per-device sysfs controls lack cleanup, admission or permissions",
            errors)

    require("main", "esp_register_device_identity" in src["main"] and
            "esp_unregister_device_identity(adapter);" in src["main"] and
            "esp_hosted_instance_show" in src["main"] and
            "esp_hosted_transport_show" in src["main"] and
            "esp_hosted_bus_path_show" in src["main"] and
            "dev_attr_esp_hosted_bus_path" in src["main"],
            "udev-visible per-device identity or removal missing", errors)
    require("main", "get_device(dev)" in src["main"] and
            "put_device(dev)" in src["main"] and
            "adapter->sysfs_identity_dev" in src["main"],
            "sysfs identity not pinned across transport field clearing", errors)

    # Explicitly targeted controls must never rewrite the legacy default
    # inherited by a future, unrelated physical adapter.
    targeted_radio = re.search(
        r"(?s)int esp_radio_service_set_adapter\([^;{}]*\)\s*\{(.*?)\n\}",
        src["main"])
    targeted_raw = re.search(
        r"(?s)int esp_raw_tp_mode_set_adapter\([^;{}]*\)\s*\{(.*?)\n\}",
        src["main"])
    targeted_ota = re.search(
        r"(?s)int esp_queue_adapter_ota\([^;{}]*\)\s*\{(.*?)\n\}",
        src["main"])
    require("policy",
            bool(targeted_radio and targeted_raw and targeted_ota) and
            all("esp_management_ready_locked(adapter)" in match.group(1)
                for match in (targeted_radio, targeted_raw, targeted_ota)) and
            "esp_radio_service_set_locked(adapter, requested)" in targeted_radio.group(1) and
            "esp_raw_tp_mode_set_locked(adapter, mode)" in targeted_raw.group(1) and
            "esp_queue_ota_locked(adapter, &new_path)" in targeted_ota.group(1) and
            not re.search(r"(?m)^\s*radio_service_desired\s*=", targeted_radio.group(1)) and
            not re.search(r"WRITE_ONCE\(\s*raw_tp_mode\s*,", targeted_raw.group(1)),
            "targeted control can address an unbound adapter or leak into a future-device default",
            errors)

    # Destructive/test controls need an operation-time capability check, not
    # filesystem permissions alone. Reset is explicitly per adapter.
    require("authorization",
            "capable(CAP_NET_ADMIN)" in src["main"] and
            "capable(CAP_SYS_RAWIO)" in src["main"] and
            src["main"].count("capable(CAP_SYS_ADMIN)") >= 2 and
            "int esp_reset_adapter(" in src["main"] and
            "esp_schedule_fw_reset_recovery(adapter);" in src["main"] and
            "esp_request_firmware_restart_pinned(adapter, generation);" in src["main"] and
            "static DEVICE_ATTR_WO(esp_hosted_reset);" in src["main"],
            "targeted control authorization/reset surface incomplete", errors)

    require("OTA",
            "static int ota_file_param_set(" in src["main"] and
            "if (!esp_bound_count)" in src["main"] and
            "ret = -EBUSY;" in src["main"] and
            "sole = esp_sole_bound_adapter_locked();" in src["main"] and
            "esp_queue_ota_locked(sole, &new_path)" in src["main"] and
            "*path = xchg(&adapter->ota_path, *path)" in src["main"] and
            "adapter->ota_path = xchg(&ota_file, NULL);" not in src["main"] and
            "static char *ota_file" not in src["main"] and
            ordered(function_body(src["main"], "ota_file_param_set"),
                    "if (!READ_ONCE(esp_module_started)) {",
                    "kfree(new_path);", "return -EINVAL;",
                    "mutex_lock(&esp_management_lock);",
                    "else if (esp_bound_count > 1)", "ret = -EBUSY;",
                    "esp_management_ready_locked(sole)",
                    "esp_queue_ota_locked(sole, &new_path)") and
            "module_param_cb(ota_file, &ota_file_param_ops, NULL, S_IWUSR);" in src["main"] and
            "module_param(ota_file, charp" not in src["main"],
            "compatibility OTA module parameter can target an arbitrary/future adapter",
            errors)
    for name in ("spi", "sdio", "usb", "spi_hd"):
        require(name, "esp_register_device_identity(" in src[name],
                "physical bus does not publish its sysfs identity", errors)
    require("SPI",
            "status = esp_register_device_identity(context->adapter);" in src["spi"] and
            "goto err_clear_dev;" in src["spi"],
            "SPI treats mandatory production sysfs targeting as best-effort",
            errors)
    require("SDIO",
            "ret = esp_register_device_identity(context->adapter);" in src["sdio"] and
            "goto fail_initialized;" in function_body(src["sdio"], "esp_probe"),
            "SDIO treats mandatory production sysfs targeting as best-effort",
            errors)
    require("USB",
            "ret = esp_register_device_identity(adapter);" in src["usb"] and
            "goto fail_bound;" in src["usb"],
            "USB treats mandatory production sysfs targeting as best-effort",
            errors)
    # An allocation in progress must not count as a live physical binding.
    main_src = src["main"]
    claim = re.search(
        r"(?s)struct esp_adapter \*esp_alloc_binding_adapter\([^;{}]*\)\s*\{"
        r"(.*?)(?=\n\}\n)", main_src)
    claim_body = claim.group(1) if claim else ""
    require("policy",
            "esp_registry_count" not in main_src and
            "esp_bound_count" in main_src and
            "esp_sole_bound_adapter_locked()" in main_src and
            "adapter->binding_active = true;" in claim_body and
            "esp_registry_remove(adapter)" in release_body and
            "adapter->binding_active = false;" in main_src,
            "allocation incorrectly counted as a live slave",
            errors)
    require("policy",
            ordered(claim_body, "adapter = esp_alloc_adapter();",
                    "mutex_lock(&esp_management_lock)",
                    "adapter->radio_service_desired = radio_service_desired;",
                    "esp_restore_reprobe_state(adapter)",
                    "adapter->binding_active = true;",
                    "mutex_unlock(&esp_management_lock)") and
            "compat_adapter" not in main_src and
            all("uses_compat_adapter" not in src[name]
                for name in ("spi", "sdio", "usb", "spi_hd")),
            "physical bindings must own fresh adapters", errors)

    # Recovery enqueue must be serialized with a physical driver's
    # REMOVING publication; moving mod_delayed_work outside the lock
    # reintroduces queue-after-cancel UAF on adapter free/unplug.
    schedule = re.search(
        r"(?s)void esp_schedule_recovery\([^;{}]*\)\s*\{"
        r"(.*?)(?=\n\}\n)", main_src,
    )
    scheduled = schedule.group(1) if schedule else ""
    lock_at = scheduled.find(
        "spin_lock_irqsave(&adapter->fw_recovery_lock, flags);"
    )
    unlock_at = scheduled.rfind(
        "spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);"
    )
    schedule_locked = re.search(
        r"(?s)static void esp_schedule_recovery_locked\([^;{}]*\)\s*\{"
        r"(.*?)(?=\n\}\n)", main_src,
    )
    scheduled_locked = schedule_locked.group(1) if schedule_locked else ""
    queue_locked = re.search(
        r"(?s)static void esp_queue_recovery_locked\([^;{}]*\)\s*\{(.*?)\n\}",
        main_src)
    queue_body = queue_locked.group(1) if queue_locked else ""
    enqueue_at = scheduled.find("esp_schedule_recovery_locked(adapter,")
    require("recovery",
            0 <= lock_at < enqueue_at < unlock_at and
            "esp_recovery_allowed(adapter)" in scheduled and
            "esp_queue_recovery_locked(adapter, delay_ms, restart_timer)" in scheduled_locked and
            "mod_delayed_work(system_wq" in queue_body and
            "schedule_delayed_work(&adapter->fw_recovery_work" in queue_body and
            "void esp_mark_transport_removing(struct esp_adapter *adapter)" in main_src and
            "set_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags);" in main_src and
            all("esp_mark_transport_removing(" in src[bus] and
                "set_bit(ESP_TRANSPORT_REMOVING" not in src[bus]
                for bus in ("spi", "sdio", "usb", "spi_hd")),
            "recovery work can be enqueued after transport cancellation/unbind",
            errors)

    recovery_bound = re.search(
        r"(?s)static bool esp_recovery_bound\([^;{}]*\)\s*\{(.*?)\n\}", main_src)
    recovery_allowed = re.search(
        r"(?s)static bool esp_recovery_allowed\([^;{}]*\)\s*\{(.*?)\n\}", main_src)
    require("recovery", bool(recovery_bound and recovery_allowed) and
            all(bit in recovery_bound.group(1) for bit in
                ("ESP_DRIVER_UNLOADING", "ESP_TRANSPORT_REMOVING", "READ_ONCE(adapter->if_context)")) and
            "esp_recovery_bound(adapter)" in recovery_allowed.group(1) and
            "ESP_FW_RECOVERY_EXHAUSTED" in recovery_allowed.group(1),
            "automatic recovery admission bypasses binding or terminal state", errors)
    worker = re.search(
        r"(?s)static void esp_fw_recovery_work\([^;{}]*\)\s*\{(.*?)\n\}", main_src)
    worker_body = worker.group(1) if worker else ""
    require("recovery", bool(worker) and
            0 <= worker_body.find("ret = adapter->if_ops->recover_transport(adapter)") <
            worker_body.find("if (!esp_boot_generation_current_locked(adapter, gen))") <
            worker_body.find("adapter->fw_recovery_backoff_ms =") <
            worker_body.find("clear_bit(ESP_FW_RECOVERY_PENDING") and
            "esp_retry_boot_locked(adapter)" in worker_body,
            "superseded recovery result can update current episode", errors)

    require("recovery",
            "if (!test_bit(ESP_INIT_DONE, &adapter->state_flags) &&\n"
            "\t    !adapter->fw_boot_deadline) {\n"
            "\t\tesp_retry_boot_locked(adapter);\n"
            "\t\tgoto restart;" in worker_body,
            "unpublished session with pending recovery and no deadline must charge a reset",
            errors)

    sdio_reinit = function_body(src["sdio"], "esp_sdio_reinit_after_fw_reset")
    sdio_baseline = function_body(src["sdio"], "get_firmware_data")
    boot_body = function_body(main_src, "process_event_esp_bootup")
    require("sdio",
            "get_firmware_data(context, false)" in sdio_reinit and
            "if (rebase_rx)\n\t\tcontext->rx_byte_count = val;" in sdio_baseline and
            ordered(boot_body, "esp_begin_reconstruction(adapter, generation)",
                    "esp_process_new_packet_intr(adapter)", "esp_add_card(adapter)"),
            "BOOT reconstruction must preserve SDIO RX consumer and repoll unread FIFO",
            errors)

    # Backend watchdog/recovery re-arms must also enter the same locked
    # admission path. An IRQ/reset worker that schedules directly after the
    # remove callback's cancel_delayed_work_sync() can otherwise resurrect
    # a delayed work item on an already freed dynamic adapter.
    recovery_arm = re.search(
        r"(?s)void esp_arm_fw_recovery_work\([^;{}]*\)\s*\{"
        r"(.*?)(?=\n\}\n)", main_src,
    )
    arm_body = recovery_arm.group(1) if recovery_arm else ""
    require("recovery",
            "void esp_arm_fw_recovery_work(" in main_src and
            "esp_recovery_allowed(adapter)" in arm_body and
            arm_body.find("spin_lock_irqsave(&adapter->fw_recovery_lock") <
            arm_body.find("esp_queue_recovery_locked(adapter,") <
            arm_body.rfind("spin_unlock_irqrestore(&adapter->fw_recovery_lock") and
            all("esp_arm_fw_recovery_work(" in src[bus] and
                re.search(r"(?:mod_delayed_work|schedule_delayed_work)\s*\("
                          r"(?:system_wq\s*,\s*)?&"
                          r"(?:context->)?adapter->fw_recovery_work",
                          src[bus]) is None
                for bus in ("spi", "sdio", "usb", "spi_hd")),
            "a backend can schedule recovery after its unbind cancellation",
            errors)

    control_enqueue = re.search(
        r"(?s)void esp_queue_control_work\([^;{}]*\)\s*\{"
        r"(.*?)(?=\n\}\n)", main_src,
    )
    control_body = control_enqueue.group(1) if control_enqueue else ""
    require("recovery",
            0 <= control_body.find("spin_lock_irqsave(&adapter->fw_recovery_lock") <
            control_body.find("esp_queue_control_work_locked(adapter, work)") <
            control_body.find("spin_unlock_irqrestore(&adapter->fw_recovery_lock") and
            "static void esp_queue_control_work_locked(" in main_src and
            ordered(function_body(main_src, "esp_queue_control_work_locked"),
                    "esp_data_session_ready(adapter)", "schedule_work(work)") and
            "esp_radio_service_set_locked(sole, requested)" in main_src and
            "esp_queue_control_work(adapter, &adapter->reg_apply_work)" in src["cfg"] and
            "esp_queue_control_work(adapter, &adapter->radio_service_work)" in main_src and
            "esp_queue_control_work(adapter, &adapter->mac_filter_work)" in main_src and
            re.search(r"schedule_work\(&\w+->(?:radio_service_work|mac_filter_work)\)",
                      main_src) is None,
            "radio or MAC-filter control can enqueue after removal admission closes",
            errors)

    # Physical removal publishes REMOVING, then drains every low-rate
    # operation that already held binding_sem before any bus resource is
    # destroyed. Firmware restart owns that read fence through reset_target().
    removing = re.search(
        r"(?s)void esp_mark_transport_removing\([^;{}]*\)\s*\{"
        r"(.*?)(?=\n\}\n)", main_src,
    )
    removing_body = removing.group(1) if removing else ""
    require("recovery",
            bool(removing) and
            "set_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags);" in removing_body and
            "down_write(&adapter->binding_sem);" in removing_body and
            "up_write(&adapter->binding_sem);" in removing_body and
            removing_body.index("set_bit(ESP_TRANSPORT_REMOVING") <
            removing_body.index("down_write(&adapter->binding_sem)") <
            removing_body.index("up_write(&adapter->binding_sem)"),
            "transport teardown does not drain admitted binding controls before resource destruction",
            errors)

    restart = re.search(
        r"(?s)static void esp_dispatch_restart\([^;{}]*\)\s*\{"
        r"(.*?)(?=\n\}\n)", main_src,
    )
    restart_body = restart.group(1) if restart else ""
    pinned = re.search(
        r"(?s)static void esp_request_firmware_restart_pinned\([^;{}]*\)\s*\{"
        r"(.*?)(?=\n\}\n)", main_src,
    )
    pinned_body = pinned.group(1) if pinned else ""
    restart_lock = pinned_body.find(
        "spin_lock_irqsave(&adapter->fw_recovery_lock, flags);"
    )
    restart_count = pinned_body.find("++adapter->fw_boot_reset_attempts")
    require("recovery",
            bool(restart and pinned) and
            "down_read_trylock(&adapter->binding_sem)" in restart_body and
            "up_read(&adapter->binding_sem);" in restart_body and
            "esp_request_firmware_restart_pinned(adapter, generation);" in restart_body and
            restart_body.index("down_read_trylock(&adapter->binding_sem)") <
            restart_body.index("esp_request_firmware_restart_pinned(adapter, generation)") <
            restart_body.rfind("up_read(&adapter->binding_sem)") and
            restart_lock >= 0 and restart_count > restart_lock and
            restart_lock < pinned_body.find("esp_boot_generation_current_locked(adapter, generation)") <
            restart_count and
            restart_lock < pinned_body.find("esp_restart_pending_locked(adapter)") < restart_count and
            "adapter->if_ops->reset_target(adapter, attempt_id)" in pinned_body and
            "adapter->if_type" not in pinned_body and
            all("esp_reset_attempt_current_locked(adapter, attempt_id)" in src[bus]
                for bus in ("spi", "spi_hd", "sdio", "usb")) and
            ".reset_target = esp_usb_reset_target" in src["usb"] and
            "esp_transport_generate_slave_intr_pinned" not in src["dispatch"],
            "firmware reset is not binding-pinned through backend reset_target",
            errors)

    reset_common = re.search(
        r"(?s)int esp_reset_adapter\([^;{}]*\)\s*\{"
        r"(.*?)(?=\n\}\n)", main_src,
    )
    reset_body = reset_common.group(1) if reset_common else ""
    require("recovery",
            bool(reset_common) and
            "down_read(&adapter->binding_sem);" in reset_body and
            "esp_request_firmware_restart_pinned(adapter, generation);" in reset_body and
            reset_body.index("down_read(&adapter->binding_sem)") <
            reset_body.index("esp_request_firmware_restart_pinned(adapter, generation)") <
            reset_body.index("up_read(&adapter->binding_sem)"),
            "manual reset is not pinned to its exact binding generation",
            errors)

    manual_admit = re.search(
        r"(?s)static int esp_admit_manual_reset\([^;{}]*\)\s*\{"
        r"(.*?)(?=\n\}\n)", main_src,
    )
    manual_body = manual_admit.group(1) if manual_admit else ""
    require("recovery",
            "esp_admit_manual_reset(adapter, &generation)" in reset_body and
            0 <= manual_body.find("spin_lock_irqsave(&adapter->fw_recovery_lock") <
            manual_body.find("esp_recovery_bound(adapter)") <
            manual_body.find("ESP_FW_RECOVERY_PENDING") <
            manual_body.find("esp_reset_boot_recovery_locked(adapter)") <
            manual_body.find("esp_schedule_recovery_locked(adapter,") <
            manual_body.find("spin_unlock_irqrestore(&adapter->fw_recovery_lock") and
            "ESP_FW_RECOVERY_EXHAUSTED" in manual_body and
            "ESP_FW_RESET_EXPECTED" in manual_body and
            "adapter->fw_publication != ESP_BOOT_IDLE" in manual_body,
            "manual reset admission and fresh recovery episode are not atomic",
            errors)

    # The first implementation acquired esp_management_lock before the
    # binding lifetime semaphore on release, but did the reverse on claim.
    # Preserve the common lock order to avoid deadlock during unplug.
    # Only counted reset state and identified-device requested radio policy survive.
    restore = function_body(main_src, "esp_restore_reprobe_state")
    save = function_body(main_src, "esp_save_reprobe_state")
    require("binding",
            "const char *reprobe_key" in main_src and
            "slot->transport_type != entry->transport_type" in restore and
            "strcmp(slot->key, entry->key)" in restore and
            "entry->expires" in restore and "ESP_REPROBE_GRACE_MS" in save and
            "ESP_FW_RESET_EXPECTED" in save and
            "ESP_FW_RECOVERY_EXHAUSTED" in save and
            "adapter->state_flags |= entry->flags;" in restore and
            "!adapter->fw_boot_reset_attempts" in save and
            "!esp_restart_pending_locked(adapter)" in save and
            "!test_bit(ESP_FW_RESET_EXPECTED" not in save and
            "BIT(ESP_FW_RECOVERY_PENDING) | BIT(ESP_FW_RESET_EXPECTED)" in save and
            ordered(claim_body, "esp_restore_reprobe_state(adapter)",
                    "adapter->binding_active = true;") and
            all(field in restore and field in save for field in
                ("fw_boot_deadline", "fw_boot_reset_attempts", "fw_boot_attempt_id")),
            "re-enumeration must preserve counted same-device reset state", errors)
    require("binding",
            "slot->identity_known && entry->identity_known" in restore and
            "if (slot->identity_known)" in save and
            "udev->serial" in src["usb"] and
            all(field in restore and field in save for field in
                ("radio_service_desired", "radio_service_request_generation")) and
            "radio_service_active" not in restore and
            "radio_service_applied_generation" not in restore,
            "only an identified reboot may replay requested radio policy", errors)
    for name, token in (("spi", "ESP_IF_TYPE_SPI"), ("spi_hd", "ESP_IF_TYPE_SPI"),
                        ("sdio", "ESP_IF_TYPE_SDIO"), ("usb", "ESP_IF_TYPE_USB")):
        require(name,
                re.search(r"esp_alloc_binding_adapter\([^;]*" +
                          token + r"\s*,", src[name]) is not None,
                f"new binding does not identify its physical bus ({token})", errors)
    require("binding", "mmc_hostname(func->card->host)" in src["sdio"] and
            "dev_name(&intf->dev)" in src["usb"],
            "re-enumerating backends lack a stable bus-slot key", errors)

    require("binding",
            ordered(release_body, "esp_unregister_device_identity(adapter)",
                    "mutex_lock(&esp_binding_lock)",
                    "down_write(&adapter->binding_sem)",
                    "esp_registry_remove(adapter)",
                    "esp_save_reprobe_state(adapter)",
                    "up_write(&adapter->binding_sem)",
                    "mutex_unlock(&esp_binding_lock)", "esp_free_adapter(adapter)"),
            "physical release must drain controls and remove registry before free", errors)

    # Allocation rollback and physical release retire ownership before
    # freeing private resources; final free must not unpublish twice.
    free_body = function_body(main_src, "esp_free_adapter")
    alloc_body = function_body(main_src, "esp_alloc_adapter")
    endpoint_cancel = function_body(main_src, "esp_cancel_endpoint_control_work")
    require("binding",
            ordered(claim_body, "fail_adapter:", "esp_registry_remove(adapter)",
                    "esp_free_adapter(adapter)", "fail_probe:", "esp_binding_probe_put()") and
            ordered(alloc_body, "fail:", "esp_registry_remove(adapter)",
                    "esp_free_adapter(adapter)") and
            "esp_registry_remove(" not in free_body and
            "esp_unregister_device_identity(" not in free_body and
            ordered(endpoint_cancel, "esp_regulatory_cancel(adapter)",
                    "cancel_work_sync(&adapter->radio_service_work)",
                    "cancel_work_sync(&adapter->mac_filter_work)") and
            all("esp_cancel_endpoint_control_work(adapter)" in function_body(main_src, name)
                for name in ("esp_stop_adapter_control_work", "esp_remove_card", "esp_free_adapter")) and
            "kfree(adapter);" not in free_body and
            free_body.rstrip().endswith("esp_adapter_put(adapter);") and
            "kref_init(&adapter->refs);" in alloc_body,
            "adapter rollback or endpoint cancellation has inconsistent ownership", errors)

    require("main", "esp_alloc_binding_adapter" in src["main"] and
            "esp_binding_shutdown" in src["main"] and
            "esp_free_binding_adapter" in src["main"],
            "cross-bus adapter binding arbiter missing", errors)
    require("USB", "USB_CLASS_VENDOR_SPEC" in src["usb"] and
            "usb_kill_urb(ctx->rx_slot[i].urb)" in src["usb"],
            "composite vendor selection or URB teardown missing", errors)
    require("SPI", "devm_free_irq(" in src["spi"] and
            "esp_spi_release_context(context)" in src["spi"],
            "SPI IRQ/probe error lifetime cleanup missing", errors)
    require("SDIO", "sdio_release_irq(context->func)" in src["sdio"] and
            "esp_sdio_unclaim_binding(context)" in src["sdio"],
            "SDIO IRQ/probe ownership cleanup missing", errors)


    # SDIO recovery callbacks already own a physical context. Loading
    # adapter->if_context again can route a stale callback into a freshly
    # rebound card (or dereference NULL during removal). Each recovery
    # action must verify the exact binding before touching reset flags.
    sdio_src = src["sdio"]
    sdio_binding_guard = re.search(
        r"(?s)static bool esp_sdio_recovery_binding_active\("
        r"[^;{}]*\)\s*\{(.*?)\n\}",
        sdio_src,
    )
    guard_body = sdio_binding_guard.group(1) if sdio_binding_guard else ""
    require("SDIO", bool(sdio_binding_guard) and
            "esp_transport_recovery_bound(adapter, context, ESP_IF_TYPE_SDIO, &if_ops)" in guard_body,
            "recovery helper does not fence its physical binding", errors)
    for action in ("esp_sdio_schedule_transport_guard",
                   "esp_sdio_schedule_fw_guard"):
        require("SDIO",
                re.search(
                    r"static void " + action +
                    r"\(struct esp_sdio_context \*context\)", sdio_src
                ) is not None and
                re.search(r"\b" + action + r"\(adapter\)", sdio_src) is None,
                f"{action} resolves stale adapter context", errors)
    for request in ("esp_sdio_request_transport_recovery",
                    "esp_sdio_request_fw_reset_recovery",
                    "esp_sdio_request_slave_reset"):
        callback = re.search(
            r"(?s)static void " + request + r"\([^;{}]*\)\s*\{(.*?)\n\}",
            sdio_src,
        )
        require("SDIO",
                bool(callback) and
                "esp_sdio_recovery_binding_active(context)" in callback.group(1),
                f"{request} can charge a detached session", errors)

    # An old USB completion may outlive the physical stream that scheduled
    # it. Verify the callback is still bound to the exact adapter context
    # before requesting firmware reset; a retired context must not act.
    usb_binding = re.search(
        r"(?s)static bool esp_usb_binding_active\([^;{}]*\)\s*\{(.*?)\n\}",
        src["usb"],
    )
    binding_body = usb_binding.group(1) if usb_binding else ""
    require("USB",
            bool(usb_binding) and
            "esp_transport_recovery_bound(adapter, ctx, ESP_IF_TYPE_USB, &esp_usb_if_ops)" in binding_body and
            "READ_ONCE(ctx->running)" in binding_body and
            "ESP_CLEANUP_IN_PROGRESS" in binding_body and
            "esp_boot_reconstructing(adapter)" in binding_body,
            "USB stateful recovery may act on a detached binding",
            errors)
    for callback in ("esp_usb_stateful_fail_work",
                     "esp_usb_schedule_stateful_fail"):
        body_match = re.search(
            r"(?s)static void " + callback +
            r"\([^;{}]*\)\s*\{(.*?)\n\}",
            src["usb"],
        )
        require("USB",
                bool(body_match) and
                "esp_usb_binding_active(ctx)" in body_match.group(1),
                f"{callback} fails to verify its physical USB binding",
                errors)

    # SPI stateful errors can race physical unbind. Confirm they only
    # quarantine their original transport rather than a reused legacy ID.
    spi_owner = re.search(
        r"(?s)static bool esp_spi_binding_active\([^;{}]*\)\s*\{(.*?)\n\}",
        src["spi"],
    )
    spi_owner_body = spi_owner.group(1) if spi_owner else ""
    require("SPI", bool(spi_owner) and
            "esp_transport_recovery_bound(adapter, context, ESP_IF_TYPE_SPI, &if_ops)" in spi_owner_body and
            "ESP_CLEANUP_IN_PROGRESS" in spi_owner_body and
            "esp_boot_reconstructing(adapter)" in spi_owner_body,
            "SPI recovery can act on a detached binding or ignore reconstruction loss", errors)
    for callback in ("esp_spi_pause_for_transport_recovery",
                     "spi_notify_tx_lost", "esp_spi_fail_rcp_rx"):
        callback_body = re.search(
            r"(?s)static void " + callback +
            r"\([^;{}]*\)\s*\{(.*?)\n\}",
            src["spi"],
        )
        require("SPI",
                bool(callback_body) and
                "esp_spi_binding_active(context)" in callback_body.group(1),
                f"{callback} bypasses SPI physical binding admission", errors)

    # The asynchronous watchdog can enter a transport's recover_transport
    # after an unplug/rebind. Scheduling-side guards alone are insufficient:
    # the actual entrypoint must verify the exact physical owner too.
    sdio_recover = re.search(
        r"(?s)static int esp_sdio_recover_transport\([^;{}]*\)\s*\{(.*?)\n\}",
        src["sdio"],
    )
    require("SDIO", bool(sdio_recover) and
            "esp_sdio_recovery_binding_active(context)" in sdio_recover.group(1)
            and "esp_sdio_adapter_context(adapter)" in sdio_recover.group(1)
            and "mutex_lock(&context->handshake_mutex)" in sdio_recover.group(1),
            "recovery entrypoint may dereference a stale SDIO binding", errors)
    usb_recover = re.search(
        r"(?s)static int esp_usb_recover_transport\([^;{}]*\)\s*\{(.*?)\n\}",
        src["usb"],
    )
    require("USB", bool(usb_recover) and
            "esp_usb_binding_active(ctx)" in usb_recover.group(1) and
            "esp_usb_adapter_context(adapter)" in usb_recover.group(1),
            "recovery entrypoint may reuse a detached USB binding", errors)

    # The common recovery guard must validate the exact backend, context
    # and removal flags; SPI and SPI-HD share a wire transport ID.
    recovery_guard = function_body(src["if"], "esp_transport_recovery_bound")
    require("transport",
            ordered(recovery_guard, "context && esp_transport_context(adapter, type, ops) == context",
                    "ESP_DRIVER_UNLOADING", "ESP_TRANSPORT_REMOVING"),
            "recovery binding guard omits backend identity or removal admission", errors)
    require("SPI-HD",
            ordered(function_body(src["spi_hd"], "spihd_recover_transport"),
                    "mutex_lock(&ctx->recovery_lock)",
                    "esp_transport_recovery_bound(adapter, ctx, ESP_IF_TYPE_SPI, &spihd_if_ops)",
                    "spihd_recover_transport_locked(ctx)"),
            "SPI-HD recovery may enter a retired binding", errors)
    # Reset/reconstruct callbacks must validate exact binding. USB must
    # permit CLEANUP_IN_PROGRESS during successful reconstruction, unlike
    # background error scheduling that correctly denies teardown.
    for fn in ("esp_sdio_quiesce_for_fw_reset",
               "esp_sdio_reinit_after_fw_reset",
               "esp_sdio_reset_target", "esp_sdio_note_fw_reset"):
        m = re.search(r"(?s)static (?:int|void) " + fn
                      + r"\([^;{}]*\)\s*\{(.*?)\n\}", src["sdio"])
        body = m.group(1) if m else ""
        if fn == "esp_sdio_quiesce_for_fw_reset":
            guarded = (
                "esp_sdio_adapter_context(adapter)" in body and
                "ESP_TRANSPORT_REMOVING" in body and
                "terminal_quarantine" in body
            )
        else:
            guarded = "esp_sdio_recovery_binding_active(context)" in body
        require("SDIO", bool(m) and guarded,
                f"{fn}: missing exact owner / bus guard", errors)
    for fn in ("esp_usb_quiesce_for_fw_reset",
               "esp_usb_reinit_after_fw_reset"):
        m = re.search(r"(?s)static int " + fn
                      + r"\([^;{}]*\)\s*\{(.*?)\n\}", src["usb"])
        require("USB", bool(m) and
                "esp_usb_adapter_context(adapter)" in m.group(1),
                f"{fn}: missing exact owner / bus guard", errors)

    # SPI's normal asynchronous binding guard forbids cleanup. Firmware
    # reconstruction can legitimately set CLEANUP_IN_PROGRESS, so validate
    # exact bus, pointer and physical teardown flags in these synchronous
    # callbacks without incorrectly denying reconstruction.
    for fn in ("esp_spi_quiesce_for_fw_reset",
               "esp_spi_reinit_after_fw_reset"):
        cb = re.search(r"(?s)static (?:int|void) " + fn
                       + r"\([^;{}]*\)\s*\{(.*?)\n\}", src["spi"])
        require("SPI", bool(cb) and
                "esp_spi_adapter_context(adapter)" in cb.group(1)
                and "ESP_TRANSPORT_REMOVING" in cb.group(1),
                f"{fn}: unsafe cross-bus recovery callback", errors)

    require("SPI",
            "soft_reboot_attempts" not in src["spi"] and
            "reboot_budget_lock" not in src["spi"] and
            "esp_spi_reset_target(adapter)" not in src["spi"] and
            "WRITE_ONCE(context->reset_attempt_id, attempt_id)" in src["spi"] and
            "esp_complete_reset_attempt(adapter, attempt_id, ret)" in src["spi"] and
            "esp_complete_reset_attempt(adapter, attempt_id, ret)" in src["spi_hd"] and
            "test_and_clear_bit(ESP_SPI_BOOT_RESCUE" in src["spi"],
            "SPI restart bypasses the common attempt budget", errors)

    require("dispatcher",
            ordered(function_body(src["if"], "esp_publish_transport"),
                    "WRITE_ONCE(adapter->if_type", "WRITE_ONCE(adapter->if_ops",
                    "smp_store_release(&adapter->if_context"),
            "common binding publication must release-publish context last", errors)
    # Mixed probes may run synchronously during driver registration.
    # Bus type/ops must become visible BEFORE the live context pointer;
    # dispatchers acquire that publication before choosing backend ops.
    for transport, type_name in (("spi", "SPI"), ("sdio", "SDIO"),
                                 ("usb", "USB")):
        source = src[transport]
        require(transport.upper(),
                "esp_publish_transport(" in source and
                "ESP_IF_TYPE_" + type_name in source,
                "context publication is not release-ordered", errors)
    require("dispatcher",
            "smp_load_acquire(&adapter->if_context)" in src["dispatch"] and
            "READ_ONCE(adapter->if_context)" not in src["dispatch"],
            "unified dispatcher does not acquire its transport context", errors)
    require("dispatcher",
            "chipset >= 64 || !(guard.ops->chipset_mask & BIT_ULL(chipset))" in src["dispatch"] and
            "meta->capabilities & adapter->if_ops->wlan_cap" in
                function_body(src["boot"], "esp_parse_boot_metadata") and
            "guard.ops->adjust_clock(adapter, mhz)" in src["dispatch"] and
            "guard.ops->shutdown(guard.context)" in
                src["dispatch"] and
            "guard->ops = READ_ONCE(adapter->if_ops)" in src["dispatch"],
            "guarded physical backend dispatch shape changed", errors)

    # Stateful HCI/RCP flush callbacks must not cast a context belonging
    # to a different transport.
    # They may still run during legitimate removal, so the guard MUST NOT
    # reject ESP_TRANSPORT_REMOVING solely on that basis.
    for name, typ in (("spi", "SPI"), ("sdio", "SDIO"),
                      ("usb", "USB")):
        cb = re.search(r"(?s)static void esp_" + name
                       + r"_flush_if_traffic\([^;{}]*\)\s*\{(.*?)\n\}",
                       src[name])
        require(name.upper(), bool(cb) and
                "esp_" + name + "_adapter_context(adapter)" in cb.group(1) and
                "ESP_TRANSPORT_REMOVING" not in cb.group(1),
                "stateful flush can target a different physical binding",
                errors)

    require("transport",
            "void (*flush_if_traffic)(struct esp_adapter *adapter, u8 if_type)" in src["if"] and
            "adapter->if_ops->flush_if_traffic(adapter, if_type)" in src["if"] and
            all(".flush_if_traffic =" in src[name]
                for name in ("spi", "sdio", "usb", "spi_hd")) and
            all("flush_bt_traffic" not in src[name] and
                "flush_rcp_traffic" not in src[name]
                for name in ("if", "spi", "sdio", "usb", "spi_hd", "bt", "rcp")),
            "stateful endpoint flush dispatch is duplicated", errors)

    queue_extract = re.search(
        r"(?s)static inline void esp_queue_extract_if\([^;{}]*\)\s*\{(.*?)\n\}",
        src["tx"])
    extract_body = queue_extract.group(1) if queue_extract else ""
    require("transport",
            bool(queue_extract) and
            0 <= extract_body.find("spin_lock_irqsave(&queue->lock") <
            extract_body.find("__skb_unlink(skb, queue)") <
            extract_body.find("atomic_dec_if_positive(pending)") <
            extract_body.find("__skb_queue_tail(discard, skb)") <
            extract_body.find("spin_unlock_irqrestore(&queue->lock") and
            "atomic_dec(items)" in extract_body and
            "skb_headlen(skb) < sizeof(*header)" in extract_body and
            all("esp_queue_extract_if(" in src[name]
                for name in ("spi", "sdio", "usb", "spi_hd")),
            "interface queue filtering or accounting is not shared", errors)

    # A read may sleep in copy_to_user across a firmware restart, and
    # an outstanding read must not requeue bytes from the prior generation.
    # Match the complete function bodies rather than a global token count.
    for func in ("esp_rcp_file_is_current", "esp_rcp_dequeue_current",
                 "esp_rcp_requeue_current"):
        m = re.search(
            r"(?s)static (?:bool|struct sk_buff\s*\*)\s*" +
            re.escape(func) + r"\([^;{}]*\)\s*\{(.*?)\n\}",
            src["rcp"])
        require("RCP", bool(m) and
                "esp_rcp_current_locked(ref, ctx)" in m.group(1) and
                "esp_rcp_session_ready(ref->adapter)" in src["rcp"],
                f"{func}: stale RCP read/requeue can outlive firmware reset",
                errors)
    rcp_read = re.search(
        r"(?s)static ssize_t esp_rcp_read\([^;{}]*\)\s*\{(.*?)\n\}",
        src["rcp"])
    read_body = rcp_read.group(1) if rcp_read else ""
    require("RCP", bool(rcp_read) and
            "if (!esp_rcp_file_is_current(file))" in read_body and
            read_body.index("copy_to_user(") <
            read_body.index("if (!esp_rcp_file_is_current(file))") <
            read_body.index("skb_pull(skb, n)"),
            "RCP userspace copy can report a stale-generation success",
            errors)

    # BOOT may execute on the events worker while the old RCP opener
    # holds lifecycle_lock waiting for its nonce ACK. Cancel the waiter
    # before taking that mutex; otherwise BOOT itself is blocked until
    # timeout, and the stale opener can spend a duplicate reset attempt.
    rcp_boot = re.search(
        r"(?s)void esp_rcp_note_boot_event\([^;{}]*\)\s*\{(.*?)\n\}",
        src["rcp"])
    boot_body = rcp_boot.group(1) if rcp_boot else ""
    require("RCP",
            bool(rcp_boot) and
            "atomic_inc(&ref->open_cancel_epoch)" in boot_body and
            "wake_up_all(&ref->session_wait)" in boot_body and
            boot_body.index("atomic_inc(&ref->open_cancel_epoch)") <
            boot_body.index("wake_up_all(&ref->session_wait)") <
            boot_body.index("mutex_lock(&ref->lifecycle_lock)"),
            "RCP BOOT waits on old opener before revoking nonce ACK wait",
            errors)

    # A nonce ACK timeout is a recoverable *live* session failure.
    # If recovery/overflow invalidated that session, open() must not
    # misclassify cancellation as timeout and charge a duplicate reset.
    open_match = re.search(
        r"(?s)static int esp_rcp_open\([^;{}]*\)\s*\{(.*?)\n\}",
        src["rcp"])
    open_body = open_match.group(1) if open_match else ""
    require("RCP",
            bool(open_match) and
            "mutex_trylock(&owner->lifecycle_lock)" in open_body and
            "mutex_lock(&owner->lifecycle_lock)" not in open_body and
            "cancelled = atomic_read(&owner->open_cancel_epoch)" in open_body and
            "atomic_read(&owner->open_cancel_epoch) != open_epoch" in open_body and
            "!esp_rcp_current_locked(owner, ctx)" in open_body and
            open_body.index("cancelled = atomic_read") <
            open_body.index("owner->opened = false", open_body.index("cancelled = atomic_read")) <
            open_body.index("if (cancelled)") and
            "ret = -ENODEV;" in open_body and
            "ret = -ETIMEDOUT;" in open_body,
            "RCP cancelled nonce open can consume duplicate reset budget",
            errors)

    require("RCP",
            "opening_first" not in src["rcp"] and
            "if (owner->ever_opened)" in src["rcp"] and
            "if (!ref->ever_opened)" in src["rcp"] and
            "if (ref->ever_opened)" in src["rcp"] and
            "ref->ever_opened = true;" in src["rcp"],
            "first-open ACK and reopen must share one history bit", errors)
    # RCP overflow is a per-session loss of ordered Spinel bytes. Revoke
    # session_active while ref->lock still serializes queue admission, then
    # wake readers, credit writers and nonce open waiters after unlocking.
    rcp_rx = re.search(
        r"(?s)void esp_rcp_rx\([^;{}]*\)\s*\{(.*?)\n\}",
        src["rcp"])
    rcp_rx_body = rcp_rx.group(1) if rcp_rx else ""
    rcp_abort = re.search(
        r"(?s)static void esp_rcp_rx_overflow_locked\([^;{}]*\)"
        r"\s*\{(.*?)\n\}",
        src["rcp"])
    abort_body = rcp_abort.group(1) if rcp_abort else ""
    require("RCP",
            bool(rcp_rx and rcp_abort) and
            "atomic_set(&ref->session_active, 0)" in abort_body and
            "atomic_inc(&ref->open_cancel_epoch)" in abort_body and
            rcp_rx_body.count("esp_rcp_rx_overflow_locked(ref)") == 1 and
            "skb_queue_purge(queue)" in rcp_rx_body and
            "if (adapter->rcp_boot.overflow)" in rcp_rx_body and
            "esp_restart_firmware(adapter)" in rcp_rx_body and
            "wake_up_interruptible(&ref->read_wait)" in rcp_rx_body and
            "wake_up_interruptible(&ref->write_wait)" in rcp_rx_body and
            "wake_up_all(&ref->session_wait)" in rcp_rx_body,
            "RCP RX overflow can refill a failed firmware session",
            errors)

    # A partial RCP read can pass its post-copy check, then lose the
    # generation while trying to requeue its remaining skb. That failure
    # must not be reported as successful consumption of a valid session.
    rc = re.search(
        r"(?s)static ssize_t esp_rcp_read\([^;{}]*\)\s*\{(.*?)\n\}",
        src["rcp"])
    rc_body = rc.group(1) if rc else ""
    require("RCP",
            bool(rc) and
            "if (!esp_rcp_requeue_current(file, skb)) {" in rc_body and
            "result = -ENODEV;" in rc_body and
            rc_body.index("skb_pull(skb, n);") <
            rc_body.index("if (!esp_rcp_requeue_current(file, skb)) {"),
            "partial RCP read can report success after generation revoke",
            errors)

    # A delayed RCP_SESSION nonce ACK cannot reopen a stale firmware
    # generation while reset is pending; no pre-ACK Spinel bytes can be
    # released into the readable queue in that interval.
    ack = re.search(
        r"(?s)void esp_rcp_session_ack\([^;{}]*\)\s*\{(.*?)\n\}",
        src["rcp"])
    ack_body = ack.group(1) if ack else ""
    require("RCP",
            bool(ack) and
            "esp_rcp_session_ready(adapter)" in ack_body and
            ack_body.index("esp_rcp_session_ready(adapter)") <
            ack_body.index("ref->session_acked_nonce = nonce"),
            "stale RCP session nonce ACK can cross reset admission",
            errors)

    # Internal BOOT/control frames belong to one firmware incarnation.
    # Never free an skb after linking it into the adapter's event queue,
    # and never permit an unbounded event storm to consume host memory.
    internal_rx = re.search(
        r"(?s)else if \(payload_header->if_type == ESP_INTERNAL_IF\)"
        r"\s*\{(.*?)\n\t\} else if \(payload_header->if_type == ESP_TEST_IF\)",
        src["main"])
    internal_body = internal_rx.group(1) if internal_rx else ""
    require("CORE",
            "#define ESP_INTERNAL_EVENT_QUEUE_MAX" in src["main"] and
            "if (!adapter->events_wq)" in internal_body and
            "__skb_queue_tail(&adapter->events_skb_q, skb)" in internal_body and
            "skb_queue_len(&adapter->events_skb_q) >=" in internal_body and
            "esp_schedule_fw_reset_recovery(adapter)" in internal_body and
            internal_body.find("if (!adapter->events_wq)") <
            internal_body.find("__skb_queue_tail(&adapter->events_skb_q, skb)"),
            "unbounded or unsafe per-device internal BOOT/event backlog", errors)

    # The STA/AP netdevice is visible from register_netdevice() onward.
    # Its adapter-local IPv4 notifier must be initialized first and
    # retracted if publication fails.
    wlan_registration = re.search(
        r"(?s)int esp_cfg80211_register_iface\([^;{}]*\)\s*\{(.*?)\n\}",
        src["cfg"])
    wlan_body = wlan_registration.group(1) if wlan_registration else ""
    require("cfg80211",
            bool(wlan_registration) and
            "register_inetaddr_notifier(&priv->nb)" in wlan_body and
            "register_netdevice(ndev)" in wlan_body and
            "unregister_inetaddr_notifier(&priv->nb)" in wlan_body and
            wlan_body.index("register_inetaddr_notifier(&priv->nb)") <
            wlan_body.index("register_netdevice(ndev)"),
            "STA/AP notifier publication or rollback is incomplete", errors)

    # An early Bluetooth firmware event can be delivered on the common
    # RX worker before HCI registration finishes. Only publish hcidev
    # after the HCI core has accepted it; failed registration never exposes
    # a partially initialized receiver to another slave's RX path.
    bt_init = re.search(
        r"(?s)int esp_init_bt\([^;{}]*\)\s*\{(.*?)\n\}",
        src["bt"])
    init_body = bt_init.group(1) if bt_init else ""
    require("HCI",
            bool(bt_init) and
            "hci_register_dev(hdev)" in init_body and
            "WRITE_ONCE(adapter->hcidev, hdev)" in init_body and
            init_body.index("hci_register_dev(hdev)") <
            init_body.index("WRITE_ONCE(adapter->hcidev, hdev)") and
            "adapter->hcidev = hdev;" not in init_body,
            "HCI RX pointer published before device registration",
            errors)

    # HCI RX and TX must agree on the physical firmware-incarnation
    # admission gates. Otherwise late USB/SPI/SDIO HCI events can reach
    # hci_recv_frame() after reset was requested but before unregister.
    hci_rx_pos = src["main"].find(
        "} else if (payload_header->if_type == ESP_HCI_IF)")
    hci_end_pos = src["main"].find(
        "} else if (payload_header->if_type == ESP_INTERNAL_IF)",
        hci_rx_pos)
    hci_rx_body = (src["main"][hci_rx_pos:hci_end_pos]
                   if hci_rx_pos >= 0 and hci_end_pos > hci_rx_pos else "")
    cmd_admission = re.search(
        r"(?s)static bool esp_cmd_is_admitted\([^;{}]*\)\s*\{(.*?)\n\}",
        src["cmd"])
    require("recovery",
            bool(cmd_admission) and
            "ESP_FW_RECOVERY_PENDING" in cmd_admission.group(1) and
            "ESP_FW_RESET_EXPECTED" in cmd_admission.group(1) and
            "ESP_CONTEXT_READY" in cmd_admission.group(1) and
            "static inline bool esp_data_session_ready(" in src["adapter"] and
            "if (!esp_data_session_ready(priv->adapter))" in src["main"] and
            "esp_queue_control_work(adapter, &adapter->mac_filter_work)" in src["main"] and
            "if (!esp_tx_session_allowed(adapter))" in src["main"] and
            "atomic_read(&adapter->state) >= ESP_CONTEXT_READY" in
            function_body(src["adapter"], "esp_tx_session_allowed") and
            all(flag in function_body(src["adapter"], "esp_tx_session_allowed")
                for flag in ("ESP_FW_RECOVERY_PENDING", "ESP_FW_RESET_EXPECTED",
                             "ESP_TRANSPORT_REMOVING", "ESP_DRIVER_UNLOADING")),
            "ordinary command/data TX can cross a firmware recovery boundary",
            errors)

    session = re.search(
        r"(?s)static inline bool esp_data_session_ready\([^;{}]*\)\s*\{(.*?)\n\}",
        src["adapter"])
    session_body = session.group(1) if session else ""
    require("recovery",
            bool(session) and
            "test_bit(ESP_INIT_DONE" in session_body and
            "atomic_read(&adapter->state) >= ESP_CONTEXT_READY" in session_body and
            "!esp_boot_reconstructing(adapter)" in session_body and
            all("!test_bit(" + flag in session_body for flag in (
                "ESP_FW_RECOVERY_PENDING", "ESP_FW_RESET_EXPECTED",
                "ESP_CLEANUP_IN_PROGRESS",
                "ESP_TRANSPORT_REMOVING", "ESP_DRIVER_UNLOADING",
            )) and
            all("return esp_data_session_ready(adapter)" in src[name]
                for name in ("bt", "rcp")),
            "normal WLAN/HCI/RCP session admission has diverged", errors)

    require("HCI",
            bool(hci_rx_body) and
            "if (!hdev || !esp_data_session_ready(adapter))" in hci_rx_body and
            hci_rx_body.find("ESP_FW_RECOVERY_PENDING") <
            hci_rx_body.find("esp_hci_rx(hdev, skb)") and
            "hci_recv_frame(hdev, skb)" in src["bt"] and
            "esp_restart_firmware(adapter)" in hci_rx_body and
            "HCI event lost during transport-only recovery" in hci_rx_body,
            "HCI RX loses stateful records without upgrading transport recovery",
            errors)

    # Kernels without Bluetooth have no HCI symbols. Every call into the HCI
    # core belongs in esp_bt.c, which is empty when Bluetooth is out of reach.
    bt_guarded = re.search(r"(?s)#if IS_REACHABLE\(CONFIG_BT\)\n(.*)\n"
                           r"#endif /\* IS_REACHABLE\(CONFIG_BT\) \*/\s*\Z", src["bt"])
    hci_call = r"\bhci_(?!skb_pkt_type\b)\w+\s*\("
    require("HCI",
            bool(bt_guarded) and
            not re.search(hci_call, src["bt"][:bt_guarded.start()]) and
            not any(re.search(hci_call, text) for name, text in src.items()
                    if name not in ("bt", "make")),
            "HCI core is used outside the Bluetooth guard in esp_bt.c", errors)

    # Runtime BT disable can occur without physical card teardown. The
    # common RX worker snapshots hdev, so HCI unregistration must first
    # withdraw that pointer and drain the in-flight RX worker.
    bt_teardown = re.search(
        r"(?s)int esp_deinit_bt\([^;{}]*\)\s*\{(.*?)\n\}",
        src["bt"])
    bt_body = bt_teardown.group(1) if bt_teardown else ""
    require("HCI",
            "xchg(&adapter->hcidev, NULL)" in bt_body and
            "flush_workqueue(adapter->if_rx_workqueue)" in bt_body and
            "hci_unregister_dev(hdev)" in bt_body and
            bt_body.index("xchg(&adapter->hcidev, NULL)") <
            bt_body.index("flush_workqueue(adapter->if_rx_workqueue)") <
            bt_body.index("hci_unregister_dev(hdev)") and
            "READ_ONCE(adapter->hcidev)" in src["main"],
            "runtime HCI deactivation can free a snapshotted RX hdev", errors)

    # A forced-stateful USB loss must upgrade transport-only recovery,
    # including if a failure worker is already running when the request
    # sets FW_RESET_EXPECTED.
    failure_worker = re.search(
        r"(?s)static void esp_usb_stateful_fail_work\([^;{}]*\)"
        r"\s*\{(.*?)\n\}",
        src["usb"])
    failure_body = failure_worker.group(1) if failure_worker else ""
    failure_scheduler = re.search(
        r"(?s)static void esp_usb_schedule_stateful_fail\([^;{}]*\)"
        r"\s*\{(.*?)\n\}",
        src["usb"])
    scheduler_body = failure_scheduler.group(1) if failure_scheduler else ""
    require("USB",
            "ESP_FW_RESET_EXPECTED" in failure_body and
            "esp_schedule_fw_reset_recovery(adapter)" in scheduler_body and
            "ctx->tx_quiesced = true;" in scheduler_body and
            "Even while a transport-only recovery is pending" in scheduler_body,
            "stateful USB failure may downgrade a pending firmware reset",
            errors)

    # Runtime HCI teardown drains RX, revokes drvdata and joins the HCI
    # core's producers before the final transport TX flush. Otherwise an
    # already-running send can enqueue after the flush.
    bt_end = re.search(
        r"(?s)int esp_deinit_bt\([^;{}]*\)\s*\{(.*?)\n\}",
        src["bt"])
    end_body = bt_end.group(1) if bt_end else ""
    require("HCI",
            bool(bt_end) and
            "esp_if_flush_traffic(adapter, ESP_HCI_IF)" in end_body and
            end_body.index("flush_workqueue(adapter->if_rx_workqueue)") <
            end_body.index("hci_set_drvdata(hdev, NULL)") <
            end_body.index("hci_unregister_dev(hdev)") <
            end_body.index("esp_if_flush_traffic(adapter, ESP_HCI_IF)") <
            end_body.index("hci_free_dev(hdev)"),
            "HCI send callback can publish after final stateful TX flush",
            errors)

    # A submitted or dequeued USB command/HCI/RCP packet is no longer
    # owned by its sender. Errors cannot silently free its skb while
    # retaining the firmware incarnation or leave command waiters asleep.
    tx_failed = function_body(src["usb"], "esp_usb_tx_failed")
    require("USB",
            '#include "esp_cmd.h"' in src["usb"] and
            "esp_usb_tx_failed(ctx, tx->skb, tx->if_type, urb->status ? urb->status : -EREMOTEIO, true)" in
            function_body(src["usb"], "esp_usb_tx_complete") and
            "esp_usb_tx_failed(ctx, skb, if_type, ret, false)" in
            function_body(src["usb"], "esp_usb_tx_work") and
            # URB giveback may be hard IRQ; cmd_lock is BH-only. Defer.
            ordered(tx_failed, "if (from_completion) {",
                    "ctx->cmd_fail_generation = generation;",
                    "schedule_work(&ctx->cmd_fail_work);", "} else {",
                    "esp_cmd_transport_failed_generation(ctx->adapter") and
            "esp_cmd_transport_failed_generation(ctx->adapter" in
                function_body(src["usb"], "esp_usb_cmd_fail_work") and
            "generation = ctx->cmd_fail_generation;" in
                function_body(src["usb"], "esp_usb_cmd_fail_work") and
            "adapter->cur_cmd->generation != generation" in
                function_body(src["cmd"], "esp_cmd_transport_failed_common") and
            "cmd_node->generation;" in function_body(src["cmd"], "esp_cmd_work") and
            "PACKET_TYPE_COMMAND_REQUEST" in tx_failed and
            "ESP_RCP_IF" in tx_failed and "ESP_HCI_IF" in tx_failed and
            "esp_schedule_transport_recovery(ctx->adapter)" in tx_failed and
            ordered(tx_failed, "esp_usb_schedule_stateful_fail(ctx, true)",
                    "esp_cmd_transport_failed_generation(ctx->adapter") and
            # A stale command skips new recovery but still fails its waiter.
            ordered(tx_failed, "stale = is_cmd &&", "if (stale)",
                    "stateful = false;", "esp_usb_schedule_stateful_fail(ctx, true)",
                    "if (is_cmd && esp_tx_get_cmd_info(skb, &code, &seq))",
                    "esp_cmd_transport_failed_generation(ctx->adapter") and
            "cmd_incarnation))\n\t\treturn false;" not in tx_failed and
            "esp_schedule_fw_reset_recovery(adapter)" in src["usb"] and
            "ctx->tx_quiesced = true;" in src["usb"],
            "USB completion or submit errors silently lose stateful records",
            errors)

    # A non-cancellation USB RX URB error must fail closed and let
    # recovery own rearming instead of retrying in the completion loop.
    require("USB",
            "esp_usb_quarantine_rx_locked(ctx)" in src["usb"] and
            "USB RX URB failed: %d; quarantining session" in src["usb"],
            "USB URB transport failures can immediately resubmit", errors)

    # Module teardown is owned by transport unregister/remove. Do not
    # reintroduce the old per-backend deinit_module side channel.
    require("SPI",
            "esp_spi_deinit_module" not in src["spi"] and
            "esp_spi_deinit_module" not in src["backends"],
            "obsolete SPI deinit side channel returned", errors)

    # Probe's first RX startup is a publication boundary too, not just
    # firmware recovery rearm. The common RX worker must never ingest a
    # partially armed URB set while initial probe publishes the adapter.
    rx_start_match = re.search(
        r"(?s)static int esp_usb_start_rx\([^;{}]*\)\s*\{(.*?)\n\}",
        src["usb"])
    rx_start_body = rx_start_match.group(1) if rx_start_match else ""
    require("USB",
            bool(rx_start_match) and
            "mutex_lock(&ctx->rx_rearm_lock)" in rx_start_body and
            "WRITE_ONCE(ctx->rx_rearming, true)" in rx_start_body and
            "esp_usb_submit_rx(slot)" in rx_start_body and
            "WRITE_ONCE(ctx->rx_rearming, false)" in rx_start_body and
            "esp_usb_quarantine_rx_locked(ctx)" in rx_start_body and
            rx_start_body.index("WRITE_ONCE(ctx->rx_rearming, true)") <
            rx_start_body.index("esp_usb_submit_rx(slot)") <
            rx_start_body.index("WRITE_ONCE(ctx->rx_rearming, false)"),
            "USB initial probe publishes a partially armed RX session",
            errors)

    # RX quiesce and recovery must own persistent USB slots exclusively.
    # While a multi-slot rearm is in flight, completion callbacks may
    # resubmit but must not publish frames or clear the generation boundary.
    # Firmware reconstruction deliberately sets CLEANUP_IN_PROGRESS, so
    # this rearm gate must not use the ordinary unsolicited-callback guard.
    rearm_match = re.search(
        r"(?s)static int esp_usb_rearm_rx\([^;{}]*\)\s*\{(.*?)\n\}",
        src["usb"])
    rearm_body = rearm_match.group(1) if rearm_match else ""
    rearm_gate = re.search(
        r"(?s)static bool esp_usb_rx_rearm_allowed\([^;{}]*\)\s*\{(.*?)\n\}",
        src["usb"])
    gate_body = rearm_gate.group(1) if rearm_gate else ""
    require("USB",
            bool(rearm_match and rearm_gate) and
            "ESP_CLEANUP_IN_PROGRESS" not in gate_body and
            "ESP_TRANSPORT_REMOVING" in gate_body and
            "mutex_lock(&ctx->rx_rearm_lock)" in rearm_body and
            "mutex_unlock(&ctx->rx_rearm_lock)" in rearm_body and
            "WRITE_ONCE(ctx->rx_rearming, true)" in rearm_body and
            "WRITE_ONCE(ctx->rx_rearming, false)" in rearm_body and
            "esp_usb_submit_rx(slot)" in rearm_body and
            rearm_body.index("WRITE_ONCE(ctx->rx_rearming, true)") <
            rearm_body.index("esp_usb_submit_rx(slot)") <
            rearm_body.index("WRITE_ONCE(ctx->rx_rearming, false)") and
            "esp_usb_quarantine_rx_locked(ctx)" in rearm_body and
            "while (--i >= 0)" in rearm_body,
            "USB RX rearm exposes partially initialized slot generation",
            errors)
    # Every RX slot is (re)armed through one helper: the submission
    # sequence is published first, the URB is anchored before submit, and
    # a rejected URB is unanchored. Callers are sleepable.
    submit_rx = function_body(usb, "esp_usb_submit_rx")
    require("USB",
            ordered(submit_rx, "slot->sequence = ctx->rx_submit_seq++",
                    "usb_anchor_urb(slot->urb, &ctx->rx_anchor)",
                    "usb_submit_urb(slot->urb, GFP_KERNEL)",
                    "usb_unanchor_urb(slot->urb)") and
            usb.count("usb_submit_urb(slot->urb") == 1,
            "USB RX slot submission bypasses the ordered submit helper",
            errors)
    quiesce = function_body(usb, "esp_usb_quiesce")
    complete = function_body(usb, "esp_usb_tx_complete")
    require("USB",
            "ctx->rx_failed || ctx->rx_rearming" in usb and
            ordered(function_body(usb, "esp_usb_rx_complete"),
                    "spin_lock_irqsave(&ctx->rx_lock",
                    "ctx->rx_rearming",
                    "spin_unlock_irqrestore(&ctx->rx_lock") and
            "mutex_init(&ctx->rx_rearm_lock)" in usb and
            "esp_usb_quiesce(ctx, false)" in usb and
            "esp_usb_quiesce(ctx, true)" in usb and
            ordered(quiesce, "ctx->tx_quiesced = true",
                    "cancel_work_sync(&ctx->tx_work)",
                    "usb_kill_anchored_urbs(&ctx->tx_anchor)",
                    "wait_event(ctx->tx_drain_wait, !atomic_read(&ctx->tx_inflight))",
                    "spin_lock_irqsave(&ctx->tx_state_lock",
                    "spin_unlock_irqrestore(&ctx->tx_state_lock",
                    "mutex_lock(&ctx->rx_rearm_lock)",
                    "usb_kill_urb(ctx->rx_slot[i].urb)",
                    "mutex_unlock(&ctx->rx_rearm_lock)") and
            "dev_kfree_skb_any(tx->skb)" in
                function_body(usb, "esp_usb_release_tx_frames") and
            ordered(complete, "esp_usb_release_tx_frames(tx)",
                    "spin_lock_irqsave(&ctx->tx_state_lock",
                    "atomic_dec_and_test(&ctx->tx_inflight)",
                    "wake_up_all(&ctx->tx_drain_wait)",
                    "spin_unlock_irqrestore(&ctx->tx_state_lock") and
            usb.count("atomic_set(&ctx->tx_inflight, 0)") == 1,
            "USB reset/unbind may race RX rearm or dynamic TX completion",
            errors)

    # URB errors (completion), stream loss or resubmission failure (the
    # ordered drain) and partial recovery rearm must all latch the same
    # RX quarantine and prevent old queued frames escaping.
    rx_complete = re.search(
        r"(?s)static void esp_usb_rx_complete\([^;{}]*\)\s*\{(.*?)\n\}",
        src["usb"])
    rx_rearm = re.search(
        r"(?s)static int esp_usb_rearm_rx\([^;{}]*\)\s*\{(.*?)\n\}",
        src["usb"])
    require("USB",
            bool(rx_complete and rx_rearm) and
            "esp_usb_quarantine_rx_locked(ctx)" in rx_complete.group(1) and
            "esp_usb_quarantine_rx_locked(ctx)" in
                function_body(src["usb"], "esp_usb_rx_work") and
            "esp_usb_quarantine_rx_locked(ctx)" in rx_rearm.group(1),
            "partial USB RX resubmission/rearm can leak stale frames", errors)

    # A failed stream must stop RX URB resubmission. Completion never
    # resubmits; the ordered drain rechecks the quarantine after each
    # resubmit, and full re-registration belongs to recovery rearm.
    usb_completion = re.search(
        r"(?s)static void esp_usb_rx_complete\([^;{}]*\)\s*\{(.*?)\n\}",
        src["usb"])
    require("USB",
            bool(usb_completion) and
            ordered(usb_completion.group(1),
                    "spin_lock_irqsave(&ctx->rx_lock", "ctx->rx_failed") and
            "usb_submit_urb(" not in usb_completion.group(1) and
            "esp_usb_submit_rx(" not in usb_completion.group(1) and
            ordered(function_body(src["usb"], "esp_usb_rx_work"),
                    "ctx->rx_failed", "esp_usb_submit_rx(slot)",
                    "ctx->rx_failed"),
            "USB corrupted RX stream can resubmit stale URBs", errors)

    # Framing corruption must quarantine the parser and completed frames
    # instead of continuing shifted-byte header resynchronization or exposing
    # a partly dropped HCI/RCP stream to the common RX worker.
    require("USB",
            "WRITE_ONCE(ctx->rx_failed, true)" in src["usb"] and
            "ctx->rx_failed || ctx->rx_rearming" in
                function_body(src["usb"], "esp_usb_rx_work") and
            "WRITE_ONCE(ctx->rx_failed, false)" in src["usb"] and
            "skb_queue_purge(&ctx->rx_queue)" in src["usb"] and
            "return queued;" in src["usb"],
            "framing loss does not fail the USB stream closed", errors)

    # Each physical USB binding must bound completed frames held while the
    # common RX consumer is stalled or being removed. This is distinct from
    # the already-bounded partial byte-stream reassembly buffer.
    require("USB", "#define ESP_USB_RX_QUEUE_MAX" in src["usb"] and
            "skb_queue_len(&ctx->rx_queue) >= ESP_USB_RX_QUEUE_MAX" in src["usb"] and
            "esp_usb_schedule_stateful_fail(ctx, true)" in src["usb"],
            "USB completed RX frames can grow without a per-device bound", errors)

    # NG .17 optional base-MAC TLV and deployed .16 S31 compatibility must be
    # per-adapter. Stage identity until BOOT metadata/reinit is accepted, then
    # check+publish atomically under the registry lock so concurrent duplicate
    # bindings cannot both pass. A duplicate physical identity is a host-only
    # quarantine: the losing binding must never reset the already-owned chip.
    boot_parse = function_body(src["boot"], "esp_parse_boot_metadata")
    boot_handler = function_body(src["main"], "process_event_esp_bootup")
    require("BOOT",
            "esp_boot_tlv_next(&cursor, &len_left)" in boot_parse and
            "return -EPROTO;" in boot_parse and
            "adapter->capabilities =" not in boot_parse and
            ordered(boot_handler, "esp_parse_boot_metadata(adapter, evt_buf, len, &meta)",
                    "esp_validate_chipset(adapter, meta.boot_chipset)",
                    "adapter->capabilities = meta.capabilities;",
                    "esp_publish_base_mac_identity(adapter, meta.parsed_base_mac,",
                    "esp_begin_reconstruction(adapter, generation)"),
            "BOOT parser must validate a staged snapshot before publication", errors)
    boot_rx = function_body(src["main"], "esp_prepare_boot_rx")
    require("BOOT",
            ordered(boot_rx, "esp_parse_boot_metadata(", "esp_validate_boot_candidate(",
                    "esp_boot_reset_epoch_current_locked(", "esp_boot_duplicate_locked(",
                    "cb->boot_reset_epoch = epoch;", "esp_rcp_note_boot_event(") and
            ordered(boot_handler, "esp_parse_boot_metadata(", "esp_validate_boot_candidate(",
                    "esp_boot_reset_epoch_current_locked(", "esp_boot_duplicate_locked(",
                    "cancel_delayed_work_sync(&adapter->fw_recovery_work)",
                    "esp_admit_boot(", "esp_clear_boot_metadata(adapter);") and
            "((struct esp_skb_cb *)skb->cb)->boot_reset_epoch" in
                function_body(src["main"], "process_esp_bootup_event"),
            "BOOT validation/replay rejection must precede session mutation and watchdog cancellation",
            errors)
    identity_publish = src["main"].find(
        "ret = esp_publish_base_mac_identity(adapter, meta.parsed_base_mac,")
    identity_reconstruct = src["main"].find(
        "esp_begin_reconstruction(adapter, generation)", identity_publish)
    identity_window = (src["main"][identity_publish:identity_reconstruct]
                       if identity_publish >= 0 and identity_reconstruct >= 0
                       else "")
    require("VERSION",
            src["boot"].count("case ESP_BOOTUP_BASE_MAC_INFO:") == 1 and
            "if (strcmp(RELEASE_VERSION, version) != 0) {" in src["main"] and
            "legacy_compatible" not in src["main"] and
            "revision_patch_2 ==" not in src["main"] and
            "ESP_BOOTUP_BASE_MAC_INFO" in src["boot"] and
            "spin_lock_init(&adapter->identity_lock)" in src["main"] and
            "parsed_base_mac[MAC_ADDR_LEN]" in src["boot_header"] and
            "memcpy(meta->parsed_base_mac, pos + 2, MAC_ADDR_LEN);" in src["boot"] and
            "static int esp_publish_base_mac_identity(" in src["main"] and
            "mutex_lock(&esp_management_lock);" in src["main"] and
            "ret = -EEXIST;" in src["main"] and
            "ret = esp_publish_base_mac_identity(adapter, meta.parsed_base_mac," in src["main"] and
            "esp_base_mac_ranges_overlap(base_mac, base_mac_count," in src["main"] and
            "if (ret == -EEXIST) {" in identity_window and
            "ESP_FW_RECOVERY_EXHAUSTED" in identity_window and
            "WRITE_ONCE(adapter->management_ready, false)" in identity_window and
            "esp_mark_transport_removing(adapter);" in identity_window and
            "adapter->if_ops->quiesce_for_fw_reset(adapter)" in identity_window and
            identity_window.index("esp_mark_transport_removing(adapter);") <
            identity_window.index("adapter->if_ops->quiesce_for_fw_reset(adapter)") and
            all("terminal_quarantine" in src[bus] and
                "ESP_FW_RECOVERY_EXHAUSTED" in src[bus]
                for bus in ("spi", "sdio", "usb")) and
            ordered(function_body(src["spi_hd"], "spihd_quiesce_for_fw_reset"),
                    "spihd_adapter_context(adapter)", "ESP_TRANSPORT_REMOVING",
                    "spihd_quiesce(ctx, SPIHD_STOPPED)",
                    "cancel_work_sync(&ctx->reset_work)", "spihd_purge_queues(ctx)") and
            ordered(function_body(src["spi_hd"], "spihd_reset_work"),
                    "esp_reset_attempt_current_locked(adapter, attempt_id)",
                    "READ_ONCE(ctx->state) == SPIHD_STOPPED", "goto out;",
                    "spihd_hw_reset(ctx)") and
            "cancel_work_sync(&context->reset_work);" in src["spi"] and
            "esp_abort_reconstruction_publication(adapter," not in identity_window and
            "esp_registry_remove(adapter)" in release_body and
            "esp_snapshot_base_mac(adapter, base_mac, NULL)" in src["cfg"],
            "legacy compatibility, staged identity, or duplicate-binding quarantine regressed",
            errors)

    bt_service = re.search(
        r"(?s)static bool esp_bt_service_supported\([^;{}]*\)\s*\{(.*?)\n\}",
        src["main"])
    bt_body = bt_service.group(1) if bt_service else ""
    require("BT",
            bool(bt_service) and
            "switch (READ_ONCE(adapter->if_type))" in bt_body and
            "ESP_IF_TYPE_SPI" in bt_body and "ESP_BT_SPI_SUPPORT" in bt_body and
            "ESP_IF_TYPE_SDIO" in bt_body and "ESP_BT_SDIO_SUPPORT" in bt_body and
            "ESP_IF_TYPE_USB" in bt_body and "ESP_BT_USB_SUPPORT" in bt_body and
            "if (esp_bt_service_supported(adapter))" in src["main"],
            "Bluetooth capability is not qualified by the active transport",
            errors)

    cmd_teardown = re.search(
        r"(?s)int esp_commands_teardown\([^;{}]*\)\s*\{(.*?)\n\}",
        src["cmd"])
    cmd_teardown_body = cmd_teardown.group(1) if cmd_teardown else ""
    # Teardown must be bounded: after the timeout it orphans the pool, whose
    # in-use nodes pin both the pool and the adapter until they recycle.
    cmd_get = function_body(src["cmd"], "get_free_cmd_node")
    cmd_recycle = function_body(src["cmd"], "recycle_cmd_node")
    cmd_decode = function_body(src["cmd"], "wait_and_decode_cmd_resp")
    cmd_orphan = function_body(src["cmd"], "esp_cmd_orphan_pool")
    require("CMD",
            bool(cmd_teardown) and
            ordered(cmd_teardown_body, "destroy_cmd_wq(adapter);",
                    "wait_event_timeout(adapter->wait_for_cmd_resp",
                    "esp_cmd_orphan_pool(adapter);", "return -ETIMEDOUT;",
                    "free_esp_cmd_pool(adapter);") and
            "wait_event(adapter->wait_for_cmd_resp" not in cmd_teardown_body and
            "return -EBUSY;" not in cmd_teardown_body and
            ordered(cmd_get, "atomic_inc(&adapter->cmd_nodes_in_use);",
                    "kref_get(&cmd_node->pool->refs);", "esp_adapter_get(adapter);",
                    "spin_unlock_bh(&adapter->cmd_free_queue_lock);") and
            ordered(cmd_recycle, "if (!pool->orphaned) {",
                    "atomic_dec(&adapter->cmd_nodes_in_use);",
                    "kref_put(&pool->refs, esp_cmd_pool_release);",
                    "esp_adapter_put(adapter);") and
            ordered(cmd_orphan, "pool->orphaned = true;",
                    "atomic_set(&adapter->cmd_nodes_in_use, 0);",
                    "free_esp_cmd_pool(adapter);") and
            ordered(cmd_decode, "adapter = cmd_node->pool->adapter;",
                    "spin_lock_bh(&adapter->cmd_lock);",
                    "if (!esp_cmd_node_current(adapter, cmd_node))",
                    "goto unlock_recycle;", "switch (cmd_node->cmd_code)",
                    "unlock_recycle:", "spin_unlock_bh(&adapter->cmd_lock);",
                    "kref_get(&pool->refs);", "esp_adapter_get(adapter);",
                    "recycle_cmd_node(adapter, cmd_node);",
                    "spin_lock_bh(&adapter->cmd_lock);",
                    "adapter->cmd_pool == pool && !pool->orphaned",
                    "queue_work(adapter->cmd_wq, &adapter->cmd_work);",
                    "spin_unlock_bh(&adapter->cmd_lock);",
                    "kref_put(&pool->refs, esp_cmd_pool_release);",
                    "esp_adapter_put(adapter);") and
            "esp_cmd_node_current(adapter, cmd_node)" in
                function_body(src["cmd"], "queue_cmd_node") and
            "esp_cmd_node_current(adapter, cmd_node)" in
                function_body(src["cmd"], "esp_cmd_work") and
            ordered(function_body(src["cmd"], "destroy_cmd_wq"),
                    "spin_lock_bh(&adapter->cmd_lock);",
                    "adapter->cmd_wq = NULL;",
                    "spin_unlock_bh(&adapter->cmd_lock);",
                    "destroy_workqueue(wq);") and
            # Timeout recovery must reject stale command generations under
            # the recovery lock. Physical CMD53 faults use the same helper
            # but cannot be dismissed as stale command completions.
            "esp_restart_firmware_generation_inner(adapter, expected, false);" in
                function_body(src["main"], "esp_restart_firmware_generation") and
            "return esp_restart_firmware_generation_inner(adapter, expected, true);" in
                function_body(src["main"], "esp_restart_firmware_transport_generation") and
            ordered(function_body(src["main"], "esp_restart_firmware_generation_inner"),
                    "spin_lock_irqsave(&adapter->fw_recovery_lock, flags);",
                    "(!transport_fault &&",
                    "expected != (u32)atomic_read(&adapter->cmd_incarnation)",
                    "return false;",
                    "esp_schedule_recovery_locked(adapter, ESP_FW_RECOVERY_QUIET_MS, false, true);") and
            # Transport-only recovery keeps the firmware session: commands are
            # fenced by firmware incarnation, never by fw_recovery_gen.
            "atomic_read(&adapter->cmd_incarnation)" in
                function_body(src["cmd"], "esp_cmd_node_current") and
            "fw_recovery_gen" not in function_body(src["cmd"], "esp_cmd_node_current") and
            ordered(function_body(src["main"], "esp_schedule_recovery_locked"),
                    "if (fw_reset) {", "atomic_inc(&adapter->cmd_incarnation);",
                    "atomic_inc(&adapter->fw_recovery_gen);") and
            "atomic_inc(&adapter->cmd_incarnation);" in
                function_body(src["main"], "esp_admit_boot"),
            "command teardown must be bounded without freeing state under late node holders",
            errors)

    # Exhaustion is terminal for automatic recovery only. Manual reset admits
    # only an IDLE publication, so exhaustion must not strand a phase.
    require("RECOVERY",
            ordered(function_body(src["main"], "esp_request_firmware_restart_pinned"),
                    "set_bit(ESP_FW_RECOVERY_EXHAUSTED, &adapter->state_flags);",
                    "if (adapter->fw_publication == ESP_BOOT_RADIO)",
                    "WRITE_ONCE(adapter->fw_publication, ESP_BOOT_IDLE);") and
            ordered(function_body(src["main"], "esp_wait_ota_boot"),
                    "WRITE_ONCE(adapter->fw_publication, ESP_BOOT_IDLE);",
                    "if (esp_recovery_allowed(adapter)) {"),
            "recovery exhaustion can permanently block operator reset",
            errors)

    # Monitor ownership is published before registration; a failed register
    # must drain RX readers before freeing, like del_iface/detach do.
    add_mon = function_body(src["cfg"], "esp_cfg80211_add_monitor_iface")
    require("MONITOR",
            ordered(add_mon, "WRITE_ONCE(adapter->monitor, mon);",
                    "WRITE_ONCE(adapter->monitor, NULL);",
                    "flush_workqueue(adapter->if_rx_workqueue);",
                    "adapter->monitor_present = was_present;",
                    "free_netdev(ndev);"),
            "failed monitor registration can free a netdev under RX", errors)
    raw_set = function_body(src["main"], "esp_raw_tp_mode_set_locked")
    require("RAW_TP",
            ordered(raw_set, "spin_lock_irqsave(&adapter->fw_recovery_lock, flags);",
                    "adapter->fw_publication != ESP_BOOT_IDLE",
                    "WRITE_ONCE(adapter->raw_tp_mode, mode);",
                    "spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);"),
            "raw throughput mode can change within one reconstruction", errors)

    raw_run = function_body(src["stats"], "esp_raw_tp_alloc_run_id")
    require("RAW_TP",
            "get_random_bytes(&run_id, sizeof(run_id))" in raw_run and
            "!run_id || run_id == READ_ONCE(tp->host_raw_tp_run_id)" in raw_run and
            "tp->host_raw_tp_run_id = run_id;" in raw_run,
            "raw run ID must fence stale packets across adapter allocations",
            errors)

    # Raw mode is a bitmask: bidirectional must use the same H2E queue
    # resume, immutable producer sequence and completion accounting as TX-only.
    for bus, uses in (("spi", 4), ("sdio", 3)):
        require("RAW_TP",
                not re.search(r"esp_" + bus +
                              r"_raw_tp_mode\(context\)\s*==\s*ESP_TEST_RAW_TP_HOST_TO_ESP",
                              src[bus]) and
                src[bus].count("esp_" + bus + "_raw_tp_mode(context) & ESP_TEST_RAW_TP_HOST_TO_ESP") == uses,
                f"{bus} H2E queue/accounting must also support bidirectional mode",
                errors)
    require("RAW_TP",
            "atomic_t raw_tp_tx_seq;" in src["stats"] and
            "atomic_long_t raw_tp_tx_failed_frames;" in src["stats"] and
            "atomic_long_t raw_tp_tx_enqueue_failed;" in src["stats"] and
            "atomic_add(frame_count, &tp->raw_tp_tx_seq);" in src["stats"] and
            "atomic_long_add(frame_count, &tp->raw_tp_tx_failed_frames);" in src["stats"] and
            "atomic_long_inc(&tp->raw_tp_tx_enqueue_failed);" in src["stats"] and
            "atomic_read(&tp->raw_tp_tx_seq)" in src["stats"] and
            "atomic_long_read(&tp->raw_tp_tx_failed_frames)" in src["stats"],
            "USB-concurrent raw-throughput completions can lose qualification counters",
            errors)

    require("wiphy",
            "esp_cfg80211_wiphy_matches(" in src["cfg"] and
            "wiphy->max_scan_ie_len != esp_wiphy_scan_ie_len(adapter)" in src["cfg"] and
            "wiphy->max_scan_ie_len = esp_wiphy_scan_ie_len(adapter)" in src["cfg"] and
            "!esp_cfg80211_wiphy_matches(adapter)" in src["main"] and
            "wiphy->cipher_suites == esp_cipher_suites_gcmp" in src["cfg"] and
            "wiphy->bands[NL80211_BAND_5GHZ]" in src["cfg"],
            "preserved wiphy can retain stale firmware-visible properties", errors)

    # A recovery request arriving while BOOT reconstruction is in progress
    # supersedes that publisher. It must not register netdev/wiphy objects
    # from the stale generation before the newer recovery episode runs.
    require("recovery",
            "static bool esp_commit_reconstruction(" in src["main"] and
            "esp_admit_boot(adapter, epoch, &generation, &meta, &reinitializing)" in src["main"] and
            "esp_boot_generation_current_locked(adapter, generation)" in src["main"] and
            "static bool esp_reconstruction_publication_current(" in src["main"] and
            "static void esp_abort_reconstruction_publication(" in src["main"] and
            "Recovery request superseded reconstruction before publication" in src["main"] and
            "Recovery request superseded reconstruction during network publication" in src["main"] and
            src["main"].count("esp_reconstruction_publication_current(adapter, generation)") >= 2 and
            "if (!esp_commit_reconstruction(adapter, generation)) {" in src["main"] and
            "test_raw_tp_cleanup(adapter);" in src["main"] and
            "esp_remove_card(adapter, false);" in src["main"] and
            src["main"].find("if (!esp_commit_reconstruction(adapter, generation)) {") <
            src["main"].find("ret = esp_publish_network_ifaces(adapter);"),
            "superseded BOOT reconstruction can publish stale network interfaces",
            errors)

    finish_reconstruction = re.search(
        r"(?s)static bool esp_finish_reconstruction\([^;{}]*\)\s*\{(.*?)\n\}",
        src["main"])
    require("recovery",
            bool(finish_reconstruction) and
            "Discarding BOOT after terminal recovery exhaustion" in src["main"] and
            "return -EHOSTDOWN;" in src["main"] and
            "eventually successful late boot may heal" not in src["main"] and
            "clear_bit(ESP_FW_RECOVERY_EXHAUSTED" not in finish_reconstruction.group(1),
            "terminal recovery exhaustion can be revived by a delayed BOOT",
            errors)

    initial_radio = re.search(
        r"(?s)static bool esp_start_initial_radio\([^;{}]*\)\s*\{(.*?)\n\}",
        main_src)
    radio_body = initial_radio.group(1) if initial_radio else ""
    finish_body = finish_reconstruction.group(1) if finish_reconstruction else ""
    require("recovery",
            bool(initial_radio and finish_reconstruction) and
            0 <= radio_body.find("spin_lock_irqsave(&adapter->fw_recovery_lock") <
            radio_body.find("esp_publication_current_locked(adapter, generation)") <
            radio_body.find("WRITE_ONCE(adapter->fw_publication, ESP_BOOT_RADIO") <
            radio_body.find("esp_queue_control_work_locked(adapter,") <
            radio_body.find("spin_unlock_irqrestore(&adapter->fw_recovery_lock") and
            radio_body.find("esp_queue_control_work_locked(adapter,") <
            radio_body.find("esp_queue_recovery_locked(adapter, ESP_FW_RECOVERY_WATCHDOG_MS") <
            radio_body.find("spin_unlock_irqrestore(&adapter->fw_recovery_lock") and
            "esp_publication_current_locked(adapter, generation)" in finish_body and
            "generation == adapter->fw_reconstruct_gen" in main_src and
            "WRITE_ONCE(adapter->fw_publication, ESP_BOOT_IDLE" in finish_body and
            "ESP_FW_RADIO_INIT_PENDING" not in main_src and
            "adapter->fw_publication == phase" in finish_body and
            "WRITE_ONCE(adapter->fw_publication, ESP_BOOT_WLAN)" in main_src and
            "esp_finish_reconstruction(adapter, generation, ESP_BOOT_RADIO)" in main_src and
            "if (!publishing && test_bit(ESP_INIT_DONE" in main_src,
            "secondary-radio publication can lose its generation or watchdog", errors)

    require("SPI_HD",
            ".name = \"spi_hd\"" in src["spi_hd"] and
            "ESP_DUPLICATE_IDENTITY" in src["spi"] and
            "ESP_FW_RESTART_DEFERRED" not in src["main"] and
            "ESP_FW_RESTART_DEFERRED" not in src["adapter"] and
            "esp_restart_pending_locked(adapter)" in src["main"] and
            "static struct esp_spi_hd_context spi_hd;" not in src["spi_hd"] and
            "ctx = kzalloc(sizeof(*ctx), GFP_KERNEL)" in src["spi_hd"] and
            "esp_alloc_binding_adapter(ESP_IF_TYPE_SPI" in src["spi_hd"] and
            "esp_publish_transport(ctx->adapter, ESP_IF_TYPE_SPI" in src["spi_hd"] and
            "esp_binding_probe_complete(ctx->adapter)" in src["spi_hd"] and
            "esp_mark_transport_removing(adapter)" in src["spi_hd"] and
            all("esp_drain_adapter_work(adapter)" in src[name] and
                "esp_stop_adapter_control_work(adapter)" in src[name]
                for name in ("spi", "sdio", "usb", "spi_hd")) and
            "devm_free_irq(&spi->dev, ctx->data_ready_irq, ctx)" in src["spi_hd"] and
            "esp_free_binding_adapter(adapter)" in src["spi_hd"] and
            "esp_transport_context(adapter, ESP_IF_TYPE_SPI, &spihd_if_ops)" in src["spi_hd"] and
            "spi_driver_registered" not in src["spi"] and
            "spi_hd_driver_registered" not in src["spi_hd"] and
            "spihd_read_peer_control(ctx, &new_lo, &new_hi, &ctrl)" in src["spi_hd"] and
            "atomic_read(&adapter->fw_recovery_gen) != generation" in src["spi_hd"] and
            "SPIHD_TX_PAUSE_WIFI" in src["spi_hd"] and
            "spihd_resume_tx_locked(ctx)" in src["spi_hd"] and
            "!ctrl && (lo != new_lo || hi != new_hi)" in src["spi_hd"],
            "SPI-HD probe, ownership or teardown is not per-device",
            errors)

    require("logging",
            "#define esp_adapter_verbose(" in src["utils"],
            "adapter-qualified verbose logging call has no API definition",
            errors)

    require("cleanup",
            "esp_is_tx_queue_paused" not in src["main"] and
            "esp_deinit_module(" not in src["dispatch"] and
            "esp_spi_deinit_module" not in src["spi"] and
            "esp_sdio_deinit_module" not in src["sdio"] and
            "esp_spi_hd_deinit_module" not in src["spi_hd"] and
            "static const struct esp_if_ops" in src["spi"] and
            "static const struct esp_if_ops" in src["sdio"] and
            "static const struct esp_if_ops" in src["usb"] and
            "static const struct esp_if_ops" in src["spi_hd"],
            "dead transport API or mutable ops table reintroduced",
            errors)

    # Legacy WPA2 APs rely on hostapd's repeated beacon update being
    # idempotent. Redundant zero-length UNSET_IE commands are rejected by
    # some firmware, even though nothing actually changed.
    cfg_src = src["cfg"]
    ap_change = re.search(
        r"(?s)static int esp_change_ap_ies\([^;{}]*\)\s*\{(.*?)\n\}",
        cfg_src,
    )
    ap_change_body = ap_change.group(1) if ap_change else ""
    require("AP_SECURITY",
            bool(ap_change) and
            "priv->ap_ie_len[i] == new_len[i]" in ap_change_body and
            "update[i] = false;" in ap_change_body and
            "memcmp(priv->ap_ie_buf[i], new_buf[i], new_len[i])" in ap_change_body and
            ap_change_body.index("update[i] = false;") <
            ap_change_body.index("ret = cmd_set_ie("),
            "WPA2 beacon update no longer filters unchanged or empty IE slots",
            errors)

    if errors:
        for problem in errors:
            print("FAIL:", problem, file=sys.stderr)
        return 1
    print("PASS: multi-adapter transport source-structure invariants")
    print("NOTE: this is not compilation, race qualification or hardware proof")
    return 0


if __name__ == "__main__":
    sys.exit(main())
