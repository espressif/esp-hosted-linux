# Hardware setup

Use the default pin assignments below for new SDIO, SPI, SPI-HD/QSPI and USB designs. Use the recommended GPIOs, EN/reset, additional GPIO connections and electrical requirements for the selected target. Qualify any custom pin assignments against the board schematic.

Choose a target and transport from [Supported hardware](../reference/supported-hardware.md). All pin numbers below are ESP GPIO numbers, not module pad numbers or Linux host GPIO numbers.

## Common requirements

- Connect host and ESP ground. Supply the ESP from a stable power source rated for the selected module and its peak radio current. Follow the module's decoupling, power-up and reset circuit requirements.
- Connect ESP EN (CHIP_PU/CHIP_EN, sometimes labelled RST) to a host-controlled, active-low reset output. Retain the module's EN pull-up and power-on reset circuit.
- Route the additional GPIOs listed below for future requirements to the host GPIOs or board strap-control circuit. Where a boot strap shares a bus or sideband signal, use host pinctrl or a strap circuit to establish its reset level without driving against the ESP.
- Use compatible IO voltages. The listed GPIOs normally use 3.3 V; check the module and supply domains before connecting. Do not connect 5 V logic directly. ESP32-S31 GPIO20–25 use a switchable IO domain: it is 3.3 V after reset and can be switched to 1.8 V by firmware. Design for the reset-time voltage, not only the application voltage; a 1.8 V-only host needs suitable level translation.
- Keep bus traces short, provide a continuous ground return and follow the controller and module routing requirements. Use a PCB or suitable interconnect for high-speed buses.
- Keep the host outputs high-impedance while either device is unpowered. Do not drive ESP output signals. If a pin is shared between boot selection and the runtime bus, provide a way to set its reset-time level and release it before the ESP drives the pin.
- Check the exact module schematic for flash/PSRAM connections, strapping pins, external 32 kHz crystal, USB, JTAG and other peripheral reservations. Preserve the module's flash-voltage and debug-selection straps listed below. Provide test points for EN and the additional GPIO connections.

For a bare SoC, implement the power, flash, crystal and RF reference circuitry. See the [ESP Hardware Design Guidelines](https://docs.espressif.com/projects/esp-hardware-design-guidelines/en/latest/) for power, reset and layout requirements.

### Local strap circuits

These are board-level requirements, not additional host transport signals. Follow the exact module or SoC reference schematic and eFuse configuration. Provide defined reset-time bias on SDIO-related strapping pins (ESP32 GPIO15/5, C5 GPIO25/3, C6 GPIO4/5, C61 GPIO3/4) as specified by the datasheet; no additional host GPIO connections are needed for these bias circuits. Runtime SDIO timing is configured by firmware.

| ESP target | Flash-voltage selection | Other strap considerations |
|---|---|---|
| ESP32 | GPIO12 (MTDI), also SDIO DAT2; check the flash supply before fitting a pull-up | Preserve GPIO15 and GPIO5 reset-time bias |
| ESP32-C2/C3 | Follow the package and module flash supply circuit | Follow the target datasheet's reset-time bias |
| ESP32-C5 | Follow the package and module flash supply circuit | Preserve the GPIO7 JTAG-selection strap (also SDIO DAT1); the DAT1 pull-up provides its high reset level |
| ESP32-C6 | Follow the package and module flash supply circuit | GPIO15 selects JTAG source; preserve the selected debug configuration |
| ESP32-C61 | Follow the package and module flash supply circuit | GPIO7 selects JTAG source; provide external bias if strap selection is enabled |
| ESP32-S2 | GPIO45 selects VDD_SPI voltage unless overridden | Preserve the module's strap circuit |
| ESP32-S3 | GPIO45 selects VDD_SPI voltage unless overridden | GPIO3 selects JTAG source; preserve the module's strap circuit |
| ESP32-S31 | GPIO36 selects flash voltage (0 = 1.8 V, 1 = 3.3 V) unless overridden by eFuse; WROOM-1/1U and WROOM-3/3U already pull it high | GPIO37 selects JTAG source when enabled; provide the required bias |

Fit the normal flash-boot bias on GPIO0, GPIO9, GPIO28 or GPIO61, as applicable, to the correct ESP IO supply to ensure normal flash boot when the host is unpowered or resetting. Use the module's specified resistor values and retain the EN power-on reset circuit. Do not hard-wire a strap to a rail if it is also a runtime signal or requires selectable bias.

## Additional GPIO connections

Route the following GPIOs on new boards for future requirements. They are not required by the current runtime transport unless they also serve a bus or sideband function. Connect EN on every target.

| ESP target | GPIOs to route (in addition to EN) | Normal-boot bias | Reference |
|---|---|---|---|
| ESP32 | GPIO0, GPIO2 | GPIO0 high | [Datasheet](https://documentation.espressif.com/esp32_datasheet_en.pdf) |
| ESP32-C2 (ESP8684) | GPIO8, GPIO9, GPIO3 | GPIO9 high | [Datasheet](https://documentation.espressif.com/esp8684_datasheet_en.pdf) |
| ESP32-C3 | GPIO8, GPIO9, GPIO3, GPIO2 | GPIO9 high | [Datasheet](https://documentation.espressif.com/esp32-c3_datasheet_en.pdf) |
| ESP32-C5 | GPIO26, GPIO27, GPIO28 | GPIO28 high | [Datasheet](https://documentation.espressif.com/esp32-c5_datasheet_en.pdf) |
| ESP32-C6 | GPIO8, GPIO9 | GPIO9 high | [Datasheet](https://documentation.espressif.com/esp32-c6_datasheet_en.pdf) |
| ESP32-C61 | GPIO8, GPIO9 | GPIO9 high | [Datasheet](https://documentation.espressif.com/esp32-c61_datasheet_en.pdf) |
| ESP32-S2 | GPIO0, GPIO46 | GPIO0 high | [Datasheet](https://documentation.espressif.com/esp32-s2_datasheet_en.pdf) |
| ESP32-S3 (SPI/QSPI) | GPIO0, GPIO46, GPIO1, GPIO2 | GPIO0 high | [Datasheet](https://documentation.espressif.com/esp32-s3_datasheet_en.pdf) |
| ESP32-S3 (USB OTG) | GPIO0, GPIO46 | GPIO0 high | [Datasheet](https://documentation.espressif.com/esp32-s3_datasheet_en.pdf) |
| ESP32-S31 | GPIO60, GPIO61 | GPIO61 high | [Datasheet](https://documentation.espressif.com/esp32-s31_datasheet_en.pdf) |

Route one physical net per ESP GPIO. Reuse existing bus and sideband connections where the GPIO is already routed; do not add a second wire. Where shared pins need selectable bias, use a suitable strap circuit or host pinctrl with safe electrical ownership. C2 GPIO2/MISO needs a high bias, not a separate host output. C3 GPIO2/MISO, GPIO3/Data Ready and GPIO8/Handshake are shared pins. ESP32 GPIO2 is DAT0/MISO, and S3 GPIO2 is SPI Handshake.

Boot-only GPIOs may be reused by runtime peripherals if their reset-time electrical requirements are preserved. Keep simultaneous runtime owners distinct. Follow the datasheet and module reference circuit for all strap biases, not just the normal-boot selection listed above.

### Reset-time electrical requirements

Follow the target datasheet's strap setup and hold times, including the EN RC circuit. Verify EN and strap levels at the ESP pins. Ensure shared nets are not driven by two outputs at the same time and that normal flash-boot bias is maintained when the host is unpowered or resetting.

**ESP32-S31:** The [datasheet](https://documentation.espressif.com/esp32-s31_datasheet_en.pdf) specifies a strap hold time of at least 3 ms after CHIP_PU reaches its high threshold. The recommended SPI/SPI-HD pins use GPIO20–25, exposed on [WROOM-1/1U](https://documentation.espressif.com/esp32-s31-wroom-1_wroom-1u_datasheet_en.pdf) and [WROOM-3/3U](https://documentation.espressif.com/esp32-s31-wroom-3_wroom-3u_datasheet_en.pdf). Check the exact module pinout and IO supply domain.

## SDIO

Connect CLK, CMD and DAT0–DAT3 to the host MMC/SDIO controller, EN to the host reset circuit and the additional GPIOs as described above, and ground to ground. The SDIO bus pins are fixed by the ESP-IDF slave peripheral and cannot be changed in ESP-Hosted Kconfig.

| Signal | ESP32 | ESP32-C5 | ESP32-C6 | ESP32-C61 |
|---|---:|---:|---:|---:|
| CLK | 14 | 9 | 19 | 26 |
| CMD | 15 | 10 | 18 | 25 |
| DAT0 | 2 | 8 | 20 | 27 |
| DAT1 | 4 | 7 | 21 | 28 |
| DAT2 | 12 | 14 | 22 | 22 |
| DAT3 | 13 | 13 | 23 | 23 |
| Reset (host output, active low) | EN | EN | EN | EN |
| Additional GPIOs to route | GPIO0, GPIO2 | GPIO26, GPIO27, GPIO28 | GPIO8, GPIO9 | GPIO8, GPIO9 |
| Ground | GND | GND | GND | GND |
| Host wakeup (optional) | 22 | 6 | 6 | 5 |
| Firmware ready (optional) | 21 | 4 | 7 | 6 |

On ESP32, GPIO2 shares DAT0; use a suitable strap circuit or safe reset-time pin control. Do not connect two active outputs to the same net.

<p align="center">
  <img src="../assets/sdio-pullups.svg" width="900" alt="SDIO wiring, EN, additional GPIO connections and CMD/DAT pull-ups">
</p>

Fit the required CMD and DAT0–DAT3 pull-ups, including unused data lines. Leave the clock under host control; follow the module reference circuit for any additional clock bias. The diagram shows 10 kΩ resistors; do not duplicate suitable pull-ups already fitted on the module or host.

- ESP32 GPIO12/DAT2 also selects flash supply voltage at reset unless overridden by eFuse. GPIO2/DAT0 is a strapping pin. Follow the module-specific [SD pull-up requirements](https://docs.espressif.com/projects/esp-idf/en/stable/esp32/api-reference/peripherals/sd_pullup_requirements.html) rather than fitting an unconditional pull-up on every board.
- ESP32-C5 GPIO13/14 are shared with USB Serial/JTAG. Disable the primary and secondary USB Serial/JTAG console and set `CONFIG_USJ_ENABLE_USB_SERIAL_JTAG=n` when using these pins for SDIO; do not connect an active USB PHY to the bus. GPIO7 is also a JTAG strap; its DAT1 pull-up must be compatible with the debug/eFuse policy. SDIO is not available on C5 revisions v0.0 and v0.1. Use silicon later than v0.1 for SDIO. The application setting does not control USB Serial/JTAG before application startup. Do not attach a USB cable to these shared signals.
- Configure the Linux MMC controller, pinctrl and EN reset/power sequencing. See [SDIO platform integration](../porting.md#sdio-platform-integration).

### Optional SDIO sideband signals

Both optional sidebands are active-high ESP outputs. Connect host wakeup to a wake-capable Linux GPIO only if host suspend/wakeup is required. The Hosted Linux SDIO driver does not require the firmware-ready GPIO; enable it only for host integrations that need a separate readiness signal. For a new board using the standard Linux SDIO driver, omit the firmware-ready connection; it is retained only for host integrations that need it. The in-band firmware boot event is still required.

Under **Example Configuration → SDIO Configuration**, configure the optional signals using `HOST_WAKEUP_GPIO`, `SDIO_CARD_DETECTION_PIN_SUPPORT` and `SDIO_CD_PIN_GPIO` in menuconfig. Keep them separate from the active SDIO bus and each other. Boot-only pins may be reused with the reset-time handoff described above. See [Host sleep and ESP wakeup](../guides/host-sleep.md).

## SPI

Connect CS, SCLK, MOSI, MISO, Handshake, Data Ready, EN and ground. Route the listed additional GPIOs for new designs. Handshake and Data Ready are mandatory active-high ESP outputs; connect them to interrupt-capable host GPIOs. CS is active low.

| ESP target | CS | SCLK | MOSI | MISO | Handshake | Data Ready | Reset / ground | Additional GPIOs to route | Additional local pull-ups |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | --- | --- | --- |
| ESP32 | 13 | 14 | 15 | 2 | 21 | 22 | EN / GND | GPIO0, GPIO2 | GPIO4 / GPIO12 (see flash-voltage note) |
| ESP32-C2 | 10 | 6 | 7 | 2 | 3 | 1 | EN / GND | GPIO8, GPIO9, GPIO3 | — |
| ESP32-C3 | 10 | 6 | 7 | 2 | 8 | 3 | EN / GND | GPIO8, GPIO9, GPIO3, GPIO2 | — |
| ESP32-C5 | 13 | 9 | 10 | 8 | 23 | 24 | EN / GND | GPIO26, GPIO27, GPIO28 | GPIO7 / GPIO14 |
| ESP32-C6 | 23 | 19 | 18 | 20 | 7 | 6 | EN / GND | GPIO8, GPIO9 | GPIO21 / GPIO22 |
| ESP32-C61 | 23 | 26 | 25 | 27 | 6 | 5 | EN / GND | GPIO8, GPIO9 | GPIO28 / GPIO22 |
| ESP32-S2 | 10 | 12 | 11 | 13 | 2 | 4 | EN / GND | GPIO0, GPIO46 | — |
| ESP32-S3 | 10 | 12 | 11 | 13 | 2 | 4 | EN / GND | GPIO0, GPIO46, GPIO1, GPIO2 | — |
| ESP32-S31 | 23 | 20 | 21 | 22 | 3 | 18 | EN / GND | GPIO60, GPIO61 | — |

For C2/C3, pull GPIO2/MISO high at reset. C3 also needs reset-time GPIO2 control. Release shared Handshake, Data Ready and MISO strap drivers before bus operation; never drive MISO from a permanently enabled host output. On C2, GPIO1/Data Ready may pulse low at power-up; wait for valid runtime readiness rather than interpreting reset-time edges as permission to transfer.

![SPI wiring, EN and per-target additional GPIO connections](../assets/spi-required-signals.svg)

### SPI pull-ups

| Signal | ESP32/C5/C6/C61 | ESP32-C2/C3 | ESP32-S2/S3/S31 |
|---|---|---|---|
| CS | 10 kΩ | 10 kΩ | 10 kΩ |
| MOSI | 10 kΩ | DNP | DNP |
| MISO | 10 kΩ (ESP32 GPIO2 reset override required) | 10 kΩ (GPIO2 strap) | DNP |
| Additional DAT1/DAT2 | 10 kΩ each, subject to ESP32 GPIO12 exception | Not applicable | Not applicable |
| SCLK | No pull-up | No pull-up | No pull-up |
| Handshake / Data Ready | No pull-up | No pull-up | No pull-up |

DNP means optional resistor footprint, unpopulated by default. If the board also supports SPI-HD/QSPI, follow the [QSPI pull-up table](#qspi-pull-ups) for the shared data lines. Fit only one effective pull-up per net to the appropriate IO supply; do not duplicate the module/host resistors. A weak pull-down on an active-high sideband is optional only when compatible with its reset-time strap function.

On ESP32/C5/C6/C61, CS, SCLK, MOSI and MISO reuse SDIO DAT3, CLK, CMD and DAT0. Preserve reset-time strap bias, including the GPIO12 flash-voltage exception for ESP32 and selectable GPIO2/DAT0 bias. Runtime SPI uses the GPIO matrix when these pins do not match the SPI peripheral IO MUX. Qualify the maximum clock on the board. On C5, disable USB Serial/JTAG as described under [SDIO](#sdio).

For S2/S3/S31 also implement the local flash-voltage strap in [Local strap circuits](#local-strap-circuits). For S31, verify the module pinout and IO voltage.

Select **Example Configuration → SPI Configuration → SPI pin assignment → Default (recommended pinout)** in menuconfig. The default GPIOs for the selected target are displayed. Only choose **Custom GPIOs** if the board cannot use the defaults. Check custom assignments against the board wiring and reset-time strap requirements.

Configure the host as described in [SPI Device Tree integration](../architecture/spi.md#device-tree-integration). Match the host and firmware SPI mode and start with a conservative clock.

## SPI-HD / QSPI

Connect CS, SCLK, D0–D3, Data Ready, EN and ground. Route the listed additional GPIOs for new designs. Data Ready is a mandatory active-high ESP output shared with full-duplex SPI. For new boards, also route Handshake to an interrupt-capable host GPIO so the same PCB can support full-duplex SPI. SPI-HD does not use Handshake. The host controller and driver must support the selected SPI-HD transfer phases and lane width.

| ESP target | CS | SCLK | D0 | D1 | D2 | D3 | Data Ready | Handshake (SPI only) | Reset / ground | Additional GPIOs to route |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- | --- |
| ESP32-C2 | 10 | 6 | 7 | 2 | 5 | 4 | 1 | 3 | EN / GND | GPIO8, GPIO9, GPIO3 |
| ESP32-C3 | 10 | 6 | 7 | 2 | 5 | 4 | 3 | 8 | EN / GND | GPIO8, GPIO9, GPIO3, GPIO2 |
| ESP32-C5 | 13 | 9 | 10 | 8 | 7 | 14 | 24 | 23 | EN / GND | GPIO26, GPIO27, GPIO28 |
| ESP32-C6 | 23 | 19 | 18 | 20 | 21 | 22 | 6 | 7 | EN / GND | GPIO8, GPIO9 |
| ESP32-C61 | 23 | 26 | 25 | 27 | 28 | 22 | 5 | 6 | EN / GND | GPIO8, GPIO9 |
| ESP32-S2 | 10 | 12 | 11 | 13 | 14 | 9 | 4 | 2 | EN / GND | GPIO0, GPIO46 |
| ESP32-S3 | 10 | 12 | 11 | 13 | 14 | 9 | 4 | 2 | EN / GND | GPIO0, GPIO46, GPIO1, GPIO2 |
| ESP32-S31 | 23 | 20 | 21 | 22 | 25 | 24 | 18 | 3 | EN / GND | GPIO60, GPIO61 |

For C2/C3, bias GPIO2/D1 high at reset. C3 also needs reset-time GPIO2 control. Release shared pins before bus operation.

![SPI-HD / QSPI wiring, EN and per-target additional GPIO connections](../assets/qspi-required-signals.svg)

For a new shared SPI/QSPI board, route all eight signals in the table, EN, the additional GPIO connections and GND. Use the same host GPIOs for Data Ready and reset in both transports; see the [Raspberry Pi 5 reference](../rpi5-spi-hd-qio.md#raspberry-pi-5-wiring) for one concrete mapping. D0/D1 correspond to MOSI/MISO for single-lane transactions; all four data lines are bidirectional in quad mode. C5/C6/C61 reuse SDIO CMD, DAT0, DAT1, DAT2 and DAT3 as D0, D1, D2, D3 and CS respectively. The original ESP32 does not support SPI-HD.

### QSPI pull-ups

Provide one independent resistor footprint from each of CS and D0–D3 to the ESP bus IO supply. Populate the footprints as follows:

| Signal | ESP32-C5/C6/C61 | ESP32-C2/C3 | ESP32-S2/S3/S31 |
|---|---|---|---|
| CS | 10 kΩ | 10 kΩ | 10 kΩ |
| D0 | 10 kΩ | DNP | DNP |
| D1 | 10 kΩ | 10 kΩ (GPIO2 strap) | DNP |
| D2 | 10 kΩ | DNP | DNP |
| D3 | 10 kΩ | DNP | DNP |
| SCLK | No pull-up | No pull-up | No pull-up |
| Handshake / Data Ready | No pull-up | No pull-up | No pull-up |

DNP means leave the resistor footprint unpopulated. On C5/C6/C61, populate all five pull-ups for the shared SDIO pinout. See the [SDIO slave electrical requirements](https://docs.espressif.com/projects/esp-idf/en/stable/esp32c5/api-reference/peripherals/sdio_slave.html). These are recommended board connections for the shared pinout, not a general QSPI protocol requirement.

The CS pull-up keeps the device unselected during reset. For C2/C3, D1 must have a high reset-time bias; C3 also requires reset-time GPIO control. Populate the remaining footprints only if board qualification requires them. If Data Ready needs a reset-time bias, consider a weak pull-down only after checking its shared strap functions (especially GPIO3 on C3).

Connect the pull-ups to the ESP bus IO supply. Account for the reset-time voltage on S31, existing host/module pull-ups and power-off leakage. Qualify the populated network at the maximum intended clock, including data direction changes.

- C5 GPIO13/14 must not be used by USB Serial/JTAG.
- C2 GPIO1 is the shared Data Ready output and may pulse low at power-up. Do not interpret reset-time edges as valid readiness; wait for the selected transport's runtime readiness indication. Qualify reset and recovery on the assembled board.
The shared pinout uses the same CS, clock, D0/MOSI, D1/MISO and Data Ready for both transports. Handshake is used only by full-duplex SPI; D2/D3 are used by SPI-HD quad transfers and can share SDIO data pins where applicable. Select the matching firmware and host configuration; select one transport at a time and reset before changing it. Keep unused host outputs high-impedance. The revised shared sidebands must be qualified on hardware before PCB release, especially C3 GPIO8 (a boot strap).

- On C3, GPIO8 is Handshake in full-duplex SPI and a reset-time strap. GPIO3 is Data Ready and a reset-time strap. Use one physical net per GPIO; release host strap drivers before ESP runtime ownership. Verify the module/board GPIO8 circuitry (including any LED) permits both functions.

For S2/S3/S31 also implement the local flash-voltage strap in [Local strap circuits](#local-strap-circuits). For S31, verify the module pinout and IO voltage.

Select **Example Configuration → SPI Half-duplex/QIO Configuration → SPI-HD/QSPI pin assignment** and keep the default. Check custom assignments against the board wiring and reset-time strap requirements.

See [SPI-HD / QSPI Device Tree binding](../porting.md#spi-hd-qspi-device-tree-binding) for host integration.

## USB

Connect the native ESP USB OTG port to the Linux host. Route EN and the additional GPIOs listed below for new designs.

| Signal / requirement | ESP32-S2/S3 (USB OTG FS; S2 hardware reference only) | ESP32-S31 (USB OTG HS) |
|---|---|---|
| D− | GPIO19 | Dedicated USB_DM |
| D+ | GPIO20 | Dedicated USB_DP |
| Ground | GND | GND |
| VBUS | Power / sensing circuit as required by board | Power / sensing circuit as required by board |
| Reset (host output, active low) | EN | EN |
| Additional GPIOs to route | GPIO0, GPIO46 | GPIO60, GPIO61 |
| Local flash-voltage strap | GPIO45 (module/eFuse dependent) | GPIO36 (module/eFuse dependent) |

EN and the additional GPIOs are separate from the USB cable. Do not connect 5 V VBUS directly to an ESP GPIO.

<p align="center">
  <img src="../assets/usb-connection.svg" width="900" alt="Native USB OTG wiring, EN and S2/S3/S31 additional GPIO connections">
</p>

- USB runtime requires no Handshake or Data Ready.
- Route D+/D− as a 90 Ω differential pair over a continuous reference plane; use the target's USB layout and reference circuit, including ESD protection, connector termination and any series-resistor footprints. S2/S3 full-speed and S31 high-speed PHY circuits are not interchangeable. Connect VBUS, ground and any required VBUS sensing circuitry as specified by the module and USB device design. Do not use ordinary GPIO pull-ups on the USB data lines.
- On S3 the internal PHY is shared with USB Serial/JTAG. Do not assign it to the console when using Hosted USB OTG. On S31, GPIO33/34 are USB Serial/JTAG, not the high-speed OTG port.
- Hosted USB runtime supports S3 Full-Speed and S31 High-Speed. S2 is a hardware reference only. On S3 use the native USB connector, not a USB-to-UART bridge; use UART0 for logs and ordinary flashing.

## Bluetooth HCI over UART

Bluetooth HCI normally shares the Hosted transport. A separate HCI UART is optional. Enable Bluetooth in ESP-IDF, select **Example Configuration → Bluetooth HCI interface → Dedicated UART (H4)**, then configure **Bluetooth dedicated UART**. The defaults are UART1 and 921600 baud. UART0 is not supported for dedicated HCI. C3 and S3 use UART1; the port is not configurable on those targets. Hardware flow control is enabled by default on ESP32, C3 and S3, and disabled by default on C2, C5, C6, C61 and S31. Match these settings on the host.

| ESP target / transport | TX | RX | RTS | CTS |
|---|---:|---:|---:|---:|
| ESP32 | 18 | 19 | 23 | 25 |
| ESP32-C2 (SPI or QSPI) | 0 | 18 | — | — |
| ESP32-C3 (SPI or QSPI) | 0 | 1 | 18 | 19 |
| ESP32-C5 (SPI or QSPI) | 0 | 1 | 4 | 6 |
| ESP32-C5 (SDIO) | 0 | 1 | 23 | 24 |
| ESP32-C6 | 0 | 1 | 2 | 3 |
| ESP32-C61 | 0 | 1 | 24 | 29 |
| ESP32-S3 | 17 | 21 | 18 | 38 |
| ESP32-S31 | 13 | 12 | 14 | 15 |

Connect ESP TX to host RX and ESP RX to host TX. If hardware flow control is enabled, connect ESP RTS to host CTS and ESP CTS to host RTS. RTS/CTS need not be wired in two-wire mode. ESP32-S2 has no Bluetooth controller.

- C2 has no board-independent four-wire assignment. Select explicit, electrically suitable pins if four-wire HCI is required.
- C3 four-wire HCI shares pins with USB Serial/JTAG. Disable that peripheral and its primary and secondary console, or select non-conflicting UART pins. Do not connect the USB port to shared HCI UART signals.
- GPIO0/1 on C3/C5/C6/C61 may be reserved for an external RTC clock. If the clock is used, choose different UART pins. Check C2 reset-time GPIO glitches and clock reservations before using its UART.
- Keep HCI pins and the UART controller separate from the active transport, console, and any dedicated Thread UART. ROM-only pins may be reused with safe reset-time ownership.

The build checks GPIO validity, duplicate assignments and conflicts between active runtime peripherals, including the transport, console and enabled RTC clock pins. It does not reserve ROM-only pins. Check the module schematic as well: compile-time checks cannot detect external wiring, flash/PSRAM fitted on a particular module, or reset-time electrical contention.

See [Bluetooth](../guides/bluetooth.md#hci-over-uart) for Linux setup.

## OpenThread RCP over UART

Thread RCP normally uses the Hosted transport. On ESP32-C5, ESP32-C6 and ESP32-S31, a dedicated UART is also available. The default port is UART2 at 460800 baud without hardware flow control.

| ESP target | UART2 TX GPIO | UART2 RX GPIO |
|---|---:|---:|
| ESP32-C5 / ESP32-C6 (LP UART) | 5 | 4 |
| ESP32-S31 | 16 | 17 |

The C5/C6 LP UART2 pins are fixed by the IO-MUX. A free HP UART may use board-specific pins selected with `CONFIG_ESP_THREAD_RCP_UART_TX_PIN` and `CONFIG_ESP_THREAD_RCP_UART_RX_PIN`. Cross TX/RX, connect ground and match the I/O voltage. Use different UART controllers for Bluetooth HCI and Thread RCP, and keep both separate from the console and runtime transport. See [IEEE 802.15.4 / Thread RCP](../guides/thread-rcp.md).

## Manufacturing access

The following UART0 nets can be routed to test pads for initial programming and failure analysis as appropriate for the board. They are not additional mandatory host-to-ESP UART connections. Connect the fixture only while the main host is isolated or held in a safe state.

| ESP target | ESP UART0 TX | ESP UART0 RX |
| --- | ---: | ---: |
| ESP32 | GPIO1 | GPIO3 |
| ESP32-C2 | GPIO20 | GPIO19 |
| ESP32-C3 | GPIO21 | GPIO20 |
| ESP32-C5 | GPIO11 | GPIO12 |
| ESP32-C6 | GPIO16 | GPIO17 |
| ESP32-C61 | GPIO11 | GPIO10 |
| ESP32-S2 | GPIO43 | GPIO44 |
| ESP32-S3 | GPIO43 | GPIO44 |
| ESP32-S31 | GPIO58 | GPIO59 |

Retain EN and ground access. Use voltage-compatible fixture IO; never connect RS-232 voltage levels directly. For S2/S3/S31 a correctly routed native USB OTG port may instead provide manufacturing access. The manufacturing method must remain compatible with the product security/eFuse policy.

## Before releasing the PCB

- Check the exact orderable SoC/module, package pinout, silicon revision and module schematic. The tables use silicon GPIO numbers; module pad numbers and available pins may differ. Check flash/PSRAM, antenna, crystal, power rails and all strap functions against the module reference design.
- Reserve accessible production-test pads for EN, the additional GPIO nets and ground, and provide suitable access for board programming and debugging. Provide selectable bias/isolation footprints on shared straps; ensure a host reboot or an unpowered host leaves the ESP in normal flash boot.
- Verify that host pinctrl, GPIO descriptors and any level shifters can establish the required strap levels through reset without blocking the bus. Keep CS inactive during reset and follow the target's strap and idle-level requirements. Avoid auto-reset circuits or peripherals that drive the same nets unexpectedly.
- Verify strap levels and EN at the ESP pads with an oscilloscope, normal boot and runtime communication after reset. Qualify the intended bus clock and signal integrity before PCB release.

## Before powering the board

- Verify the ESP module pinout, IO supply voltage, power and ground.
- Check every selected bus signal and required sideband against the tables.
- Check EN wiring and the additional GPIO connections and bias levels.
- Verify pull resistors, shared-pin ownership and any optional wakeup or UART connections.
- Confirm the firmware's target, transport and default pin selection; check the Linux host pinctrl and GPIO assignments.

Continue with [Build, flash, and load](build-and-flash.md) and [Porting](../porting.md).
