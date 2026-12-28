# SPI transport

ESP-Hosted-Linux uses full-duplex SPI plus two required ESP-to-host GPIOs to coordinate transfers between Linux and ESP firmware.

For half-duplex SPI with quad data lines, see [SPI-HD/QSPI](spi-hd.md). Both use `make target=spi` and `esp32_spi.ko`: the existing Device Tree compatible selects the full-duplex or half-duplex engine at probe. The firmware transport must match the board configuration.

For a host without Handshake and Data Ready, chips with SDIO can use [card SPI](spi-card.md) instead.

## Source files

| File in `host/spi/` | Contents |
|---|---|
| `esp_spi.c` | The SPI driver. It selects the protocol from the compatible string |
| `esp_spi_common.c` | What full and half duplex share: queues, flow control, the worker, the interrupts, reset and recovery |
| `esp_spi_duplex.c` | The full-duplex protocol |
| `esp_spi_half_duplex.c` | The half-duplex protocol, on one, two or four data lines |
| `esp_spi_card.c` | The card protocol |
| `esp_spi_card_host.c` | The MMC host for the card protocol. The SDIO driver runs on it and has the rest |

The files of the protocols have no queues, threads or interrupts of their own. `struct esp_spi_protocol` in `esp_spi_common.h` lists the functions which full and half duplex provide.

## Signals

Along with MOSI, MISO, SCLK, chip select, reset, and ground, ESP-Hosted SPI requires:

**Handshake** — ESP is ready for a transaction.

**Data Ready** — ESP has a packet waiting for Linux. The canonical GPIO is shared with SPI-HD/QSPI. For new boards, use the [shared SPI/QSPI wiring](../getting-started/hardware-setup.md#spi-hd-qspi), including D2/D3 and Handshake, so either transport can be selected without rewiring.

Use the default ESP pin assignments in [Hardware setup](../getting-started/hardware-setup.md#spi). Both signals must be assigned in the ESP firmware and Linux host configuration and physically connected between the ESP and host. They are required for normal SPI operation.

Linux can start a transfer when it has data to send, but it waits for ESP readiness before clocking the bus.

A Linux platform maps the SPI controller, chip select, reset GPIO, Handshake, and Data Ready through Device Tree.

## Device Tree integration

The SPI host driver binds to an `espressif,esp32-spi` Device Tree node rather than using hard-coded GPIO numbers or kernel module parameters (`resetpin=` has been removed from the driver). The Device Tree node specifies:

- `compatible = "espressif,esp32-spi"`: matches the Linux SPI driver
- `reg`: SPI chip-select index on the controller
- `spi-max-frequency`: controller and board safety maximum frequency (e.g. 30 MHz)
- `spi-cpol`, `spi-cpha`: standard Device Tree properties selecting the SPI clock polarity/phase mode; must match firmware `CONFIG_ESP_SPI_MODE` (default Mode 2, `spi-cpol` only):
  - Mode 0 (`CONFIG_ESP_SPI_MODE=0`): CPOL=0, CPHA=0 (neither `spi-cpol` nor `spi-cpha`)
  - Mode 1 (`CONFIG_ESP_SPI_MODE=1`): CPOL=0, CPHA=1 (`spi-cpha`)
  - Mode 2 (`CONFIG_ESP_SPI_MODE=2`, default): CPOL=1, CPHA=0 (`spi-cpol`)
  - Mode 3 (`CONFIG_ESP_SPI_MODE=3`): CPOL=1, CPHA=1 (`spi-cpol` and `spi-cpha`)
- chip select: see [Chip select polarity](#chip-select-polarity) below
- `reset-gpios`: GPIO descriptor for ESP EN/reset (active-low). Recommended for board-level reset and recovery; optional for runtime operation
- `handshake-gpios`: required GPIO descriptor for Handshake interrupt input (active-high)
- `data-ready-gpios`: required GPIO descriptor for Data Ready interrupt input (active-high)

Example Device Tree snippet (shared Raspberry Pi SPI/QSPI reference sidebands; adapt to your board):

```dts
&spi0 {
    status = "okay";

    esp32_spi: esp32_spi@0 {
        compatible = "espressif,esp32-spi";
        reg = <0>;
        spi-max-frequency = <30000000>;
        spi-cpol;
        reset-gpios = <&gpio 6 GPIO_ACTIVE_LOW>;
        handshake-gpios = <&gpio 22 GPIO_ACTIVE_HIGH>;
        data-ready-gpios = <&gpio 12 GPIO_ACTIVE_HIGH>;
    };
};
```

### Chip select polarity

ESP-Hosted firmware uses the [ESP-IDF SPI Slave driver](https://docs.espressif.com/projects/esp-idf/en/stable/api-reference/peripherals/spi_slave.html) on every supported SoC. The same SPI Slave guide is also published per chip (for example `.../stable/esp32c6/api-reference/peripherals/spi_slave.html`); chip-specific pages add target notes, but CS timing follows the same assert/idle model. ESP-IDF documents the usual SPI convention: a transaction starts when the **host asserts** chip select and ends when CS returns to **idle** (de-assertion). The `peripherals/spi_slave/receiver` example states that the master begins a transfer **by pulling CS low** and clocking SCLK; the example also enables an internal pull-up on the CS GPIO so the line stays **high when unselected**.

Hosted `network_adapter` firmware configures `spi_slave_interface_config_t.spics_io_num` and does **not** flip CS polarity in software. The ESP slave therefore expects the Linux master to drive **active-low CS on the wire**: idle high, asserted low while clocking.

Linux Device Tree must match that electrical behavior:

- Do **not** set `spi-cs-high` on the ESP node (the Hosted driver rejects it).
- When chip select is GPIO-backed, describe the line with the platform **active-low** (inverted) GPIO flag so CS idles high and drives low during a transfer. On Raspberry Pi overlays this is `cs-gpios = <&gpio N 1>` (`GPIO_ACTIVE_LOW`).

The SPI core may set an internal `SPI_CS_HIGH` mode bit for GPIO-backed CS while gpiolib performs the electrical inversion. That is **not** the same as declaring active-high CS in Device Tree via `spi-cs-high`.

The driver queries these pins via the standard Linux GPIO descriptor API and requests edge-triggered interrupts for Handshake and Data Ready based on the descriptor polarities. When `reset-gpios` is present, recovery can perform an authoritative physical ESP reset. When it is absent, matching firmware uses the sequence-ACKed `CMD_HOST_REBOOT` control transaction; the host accepts that reboot only after the ACK has crossed the SPI wire.

## Transfer size, mode, and clock

A transfer is 1600 bytes unless both sides pack frames (see [Frame packing](#frame-packing)). The default is SPI mode 2 (`CONFIG_ESP_SPI_MODE=2` on firmware paired with `spi-cpol` in Device Tree). Modes `0`–`3` are configurable when supported by both controllers and matched identically via Device Tree `spi-cpol`/`spi-cpha` and firmware `CONFIG_ESP_SPI_MODE`; Mode 2 is the default. For `CPHA=1` modes (Mode 1 and Mode 3), firmware also enables `CONFIG_ESP_SPI_MISO_PULLDOWN` by default so MISO stays pulled low while tri-stated between `CS` assertion and the first driving clock edge. Hosted frames include the 12-byte common header plus any alignment padding.

Linux clocks the boot-first/recovery exchange at a conservative 1 MHz. After a valid boot event, firmware's optional clock TLV selects the steady-state SPI rate subject to the Device Tree/protocol maximum. Compatible older firmware that omits the TLV falls back to the configured `clockspeed` value or the historical 10 MHz default.

## Frame packing

Every transaction has a fixed cost besides its time on the wire: the ESP must arm the next slot and Linux must react to Handshake. Firmware built with a transaction size above 1600 bytes offers frame packing in its boot event. The host then sends one configuration frame, and from the next transaction on both sides put several Wi-Fi data frames into one transaction. Commands, events, HCI and RCP frames still travel one per transaction.

- `CONFIG_ESP_SPI_BUF_SIZE` (**Example Configuration**, default 1600, up to 8192, a multiple of 4) sets the transaction size. With 1600 packing is off and nothing changes; 3200 bytes hold two full-size frames and 4800 three. The firmware allocates `CONFIG_ESP_SPI_RX_Q_SIZE + 7` buffers of this size from internal RAM, so check the free heap before raising it.
- Keep `CONFIG_ESP_SPI_RX_Q_SIZE` at 2 or more. With 1, a host that does not pack sends about a third slower.
- A transaction is only as long as it has to be. When **Data Ready** is low, the host clocks only the bytes it sends. Otherwise it clocks what it sends or what the ESP may have for it, whichever is longer. The ESP announces that limit one transaction ahead, after its last frame: 1600 bytes while frames come one at a time, the full size during a stream. If the host got no announcement, for example after a transfer error, it clocks the full size.
- An idle slot that the host clocks only because **Data Ready** rose after the slot was armed holds just its header and the announcement, and the host clocks just those bytes. It knows the slot is idle because **Data Ready** was low at that slot's **Handshake** edge.
- The host module parameter `spi_pack=0` turns packing off.

An older host or an older firmware needs no change: the pair then uses one frame per 1600-byte transaction.

## Transfer sequence

1. ESP prepares RX storage for the next full-duplex transfer.
2. When the armed SPI slot carries an ESP-to-host (E2H) packet (including the initial boot up event), ESP asserts both **Data Ready** and **Handshake** from `spi_post_setup_cb()` only after the slot's DMA descriptor is loaded into the SPI peripheral.
3. When ESP has no E2H packet at slot-arming time, it arms an idle dummy slot (`if_type = 0xF, if_num = 0xF`), clears **Data Ready** (rechecking the TX queues afterwards so a concurrent producer cannot lose its wakeup), and asserts **Handshake** so Linux can still initiate host-to-ESP (H2E) transfers.
4. If an E2H packet is enqueued via `esp_spi_write()` while an idle dummy slot is already armed, ESP asserts **Data Ready** ("TX pending behind armed dummy"). Linux clocks and discards the armed `0xF` dummy slot, which advances `queue_next_transaction()` to arm the queued E2H packet in the next slot.
5. Both sides inspect the received header:
   - Linux treats only the canonical `if_type = 0xF, if_num = 0xF` dummy header (or an all-zero frame when **Data Ready** was not asserted) as idle from ESP; any other zero-length RX frame is dropped as a protocol error.
   - ESP treats an all-zero H2E buffer (`len == 0`) from Linux as idle when the host only clocked the bus to service an E2H frame.
6. ESP deasserts **Handshake** for the completed slot, prepares the next transaction, and asserts **Handshake** again only after that next DMA slot is armed.
7. Linux does not treat a lingering high **Handshake** level from the just-completed slot as permission to clock again. Immediate requeue requires a fresh Handshake rising-edge generation; otherwise the Handshake interrupt for the newly armed slot schedules the next transfer. This prevents the master from clocking the bus in the interval between slave transaction completion and next-slot DMA setup.

Linux keeps control traffic, hosted Bluetooth HCI, OpenThread RCP, and normal Wi-Fi data in the ESP-Hosted priority queues before sending them over SPI.

## Sideband interrupts

Linux registers interrupts for Handshake and Data Ready. Either signal can schedule SPI work, so the driver does not need to poll the bus continuously.

SPI work runs on a kernel thread of its own, `esp_spi<N>`. For full duplex it has nice -5 (host module parameter `spi_worker_nice`, -20 to 19, read at probe). That gives it about three times the CPU share of an ordinary task, so it usually runs as soon as there is work, but on a busy CPU not for every single frame: the ESP packs what arrives meanwhile, and the tasks that read the data keep running. Data frames that tasks send are clocked from a normal-priority workqueue instead.

If the first boot event never arrives, check GPIO assignment, direction, active level, pinmux, physical wiring, and interrupt delivery before debugging higher layers.

## Chip-select timing

Some SPI controllers keep chip select asserted after the data phase. Firmware option `ESP_SPI_DEASSERT_HS_ON_CS` under **Example Configuration → SPI Configuration** handles hosts where Handshake must follow the real CS deassertion rather than transfer completion.

Enable it only when the host controller needs that timing behavior.

## Clock and signal quality

Raise SPI speed only after repeated error-free transfers. Maximum stable speed depends on ESP target, Linux SPI controller, board routing, and wiring.

With jumper wires, shorten connections and reduce clock speed before treating corruption as a hosted-protocol problem.

## Hosted payload

Wi-Fi data, hosted Bluetooth HCI, OpenThread RCP, commands, responses, and events use the common ESP-Hosted framing on SPI. Bluetooth and RCP traffic are present only when their runtime services are active.

SPI uses the common header described in [Architecture overview](overview.md#transport-payload).

[Hardware setup](../getting-started/hardware-setup.md#spi) has the required signals and ESP pin assignments. [SPI troubleshooting](../troubleshooting.md#spi-does-not-receive-the-boot-event) covers bring-up failures.
