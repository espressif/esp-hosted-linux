# SPI-HD / QSPI transport

SPI-HD uses the ESP-IDF SPI Slave-HD v2 peripheral. Unlike full-duplex SPI, the host and ESP transfer data in separate directions. Single-line control transactions establish the link; bulk transfers can use four bidirectional data lines.

## Supported targets

SPI-HD/QSPI is available on ESP32-C2, ESP32-C3, ESP32-C5, ESP32-C6, ESP32-C61, ESP32-S2, ESP32-S3 and ESP32-S31. The original ESP32 does not support SPI Slave-HD v2. Controller compatibility and hardware qualification vary by target.

## Signals

Connect CS, CLK, D0–D3, Data Ready, EN/reset and ground using the target's [hardware pin assignments](../getting-started/hardware-setup.md#spi-hd-qspi). Data Ready is a required active-high ESP output; connect it to an interrupt-capable host GPIO. SPI-HD does not use Handshake, but route it for new boards that may also use full-duplex SPI. CS is active low. Route the additional GPIOs for future requirements on new boards.

![SPI-HD / QSPI connections including EN and additional GPIOs](../assets/qspi-required-signals.svg)

### Canonical SPI/QSPI pin configuration

| ESP target | CS | SCLK | D0 | D1 | D2 | D3 | Data Ready | Handshake (SPI only) |
|---|---|---|---|---|---|---|---|---|
| ESP32-C2 | 10 | 6 | 7 | 2 | 5 | 4 | 1 | 3 |
| ESP32-C3 | 10 | 6 | 7 | 2 | 5 | 4 | 3 | 8 |
| ESP32-C5 | 13 | 9 | 10 | 8 | 7 | 14 | 24 | 23 |
| ESP32-C6 | 23 | 19 | 18 | 20 | 21 | 22 | 6 | 7 |
| ESP32-C61 | 23 | 26 | 25 | 27 | 28 | 22 | 5 | 6 |
| ESP32-S2 | 10 | 12 | 11 | 13 | 14 | 9 | 4 | 2 |
| ESP32-S3 | 10 | 12 | 11 | 13 | 14 | 9 | 4 | 2 |
| ESP32-S31 | 23 | 20 | 21 | 22 | 25 | 24 | 18 | 3 |

The shared pinout uses the same CS, clock, D0/MOSI, D1/MISO and Data Ready for both transports. Handshake is used only by full-duplex SPI; D2/D3 are used by SPI-HD quad transfers and can share SDIO data pins where applicable. Select the matching firmware and host configuration; select one transport at a time and reset before changing it. Keep unused host outputs high-impedance. The revised shared sidebands must be qualified on hardware before PCB release, especially C3 GPIO8 (a boot strap).

### Additional GPIO connections

Route EN, ground and the [additional target GPIOs](../getting-started/hardware-setup.md#additional-gpio-connections) for new boards. Use the same physical net when a GPIO is already connected as a bus or sideband signal. Preserve the module's reset-time bias and prevent electrical contention. C2/C3 GPIO2/D1 needs a high reset-time bias; C2 GPIO1/Data Ready may pulse low at power-up. On C5, GPIO13/14 must not be used by USB Serial/JTAG.

### Pull-up configuration

| Signal | ESP32-C5/C6/C61 | ESP32-C2/C3 | ESP32-S2/S3/S31 |
|---|---|---|---|
| CS | 10 kΩ | 10 kΩ | 10 kΩ |
| D0 | 10 kΩ | DNP | DNP |
| D1 | 10 kΩ | 10 kΩ (GPIO2 strap) | DNP |
| D2 | 10 kΩ | DNP | DNP |
| D3 | 10 kΩ | DNP | DNP |
| SCLK | No pull-up | No pull-up | No pull-up |
| Handshake / Data Ready | No pull-up | No pull-up | No pull-up |

DNP means provide a footprint but leave it unpopulated. Connect populated resistors to the correct ESP bus IO supply and account for existing host or module pull-ups. See the [QSPI electrical requirements](../getting-started/hardware-setup.md#qspi-pull-ups), including the S31 reset-time IO voltage and shared-pin precautions.

## Host controller

Use a Linux SPI controller and driver that support the required command, address, dummy and data phases. Quad writes require TX-quad capability; enhanced quad reads require TX-quad for the address phase and RX-quad for the data phase. The driver uses single-line read fallback when the controller cannot support the enhanced read sequence.

The default SPI mode is 3 (CPOL=1, CPHA=1). Match the firmware setting on the host. See [Device Tree integration](../porting.md#spi-hd-qspi-device-tree-binding) for an example.

## Transfer and flow control

ESP firmware publishes receive credits and pending transmit lengths through the SPI-HD shared registers. The Linux driver uses these registers and Data Ready to schedule transfers. Host and firmware negotiate operating clock and transfer capacity, subject to host controller limits.

Hosted frames use the common [transport header](overview.md#transport-payload). SPI-HD aligns wire payloads to four bytes; alignment padding is excluded from frame length and checksum. Build host and firmware from matching sources.

## Bring-up

In ESP-IDF menuconfig, select **Example Configuration → Transport layer → SPI half-duplex/QIO interface (experimental)** and keep the default pin assignment. Build the firmware and the matching Linux driver (`make target=spi_hd` from `host/`). Confirm the boot exchange before raising the clock.

See [Raspberry Pi 5 setup](../rpi5-spi-hd-qio.md) for a reference controller and wiring example.
