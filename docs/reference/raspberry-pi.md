# Raspberry Pi reference setup

For other Linux hosts, use the generic [Hardware setup](../getting-started/hardware-setup.md), [Build, flash, and load](../getting-started/build-and-flash.md), and [Porting](../porting.md) pages for the platform-independent flow.

## Pin numbering

Pin numbers in the tables below are **physical 40-pin header numbers**. The `rpi_init.sh` helper uses **BCM GPIO numbers** when applying the SPI Device Tree overlay (`resetgpio=`, `handshakegpio=`, `datareadygpio=`). For new designs, use BCM6 for reset (physical pin 31), BCM22 for Handshake (pin 15), and BCM12 for Data Ready (pin 32) in both SPI and SPI-HD/QSPI. Handshake is connected on the board but used only by full-duplex SPI. These are the helper's defaults for both transports. Boards wired with Data Ready on BCM27, the previous full-duplex SPI default, must pass `datareadygpio=27`. Direct kernel module loading does not accept a `resetpin=` parameter.

Raspberry Pi GPIO is 3.3 V logic. Do not connect ESP signals to 5 V logic.

## SPI reference wiring

Use the ESP-side signal assignments from [Hardware setup](../getting-started/hardware-setup.md#spi). On Raspberry Pi, the reference host mapping is:

| Function | Raspberry Pi physical pin |
|---|---:|
| CS0 | 24 |
| SCLK | 23 |
| MISO | 21 |
| MOSI | 19 |
| Ground | 39 |
| Handshake (ESP → host) | 15 |
| Data Ready (ESP → host) | 32 |
| ESP EN/reset (active low) | 31 |
| Additional GPIOs | Board-selected free GPIOs; see [additional GPIOs](../getting-started/hardware-setup.md#additional-gpio-connections) |

**Handshake and Data Ready are mandatory for SPI operation.** Connect EN and the additional GPIOs in the table. For shared strap/runtime pins, use the same physical net and release the reset-time driver before runtime; allocate additional GPIOs only for other straps. See the [shared SPI/QSPI wiring](../rpi5-spi-hd-qio.md#raspberry-pi-5-wiring) for D2/D3 and target-specific requirements.

Enable SPI in the active Raspberry Pi `config.txt`:

```text
dtparam=spi=on
```

Recent Raspberry Pi OS images keep this file at `/boot/firmware/config.txt`; older images may use `/boot/config.txt`. Reboot after changing it.

The project helper builds and loads `spidev_disabler.dts` before inserting the ESP SPI module so `spidev` does not claim the same chip select.

## SPI-HD / QSPI on Raspberry Pi 5

`spi_hd` uses ESP SPI Slave-HD with four bidirectional data lines
(SIO0–SIO3). Unlike standard `spi`, it does not use Handshake. Connect the SPI-only Handshake line on new QSPI-capable boards so they can also use full-duplex SPI.

Raspberry Pi 5 RP1 SPI0 requires a Linux driver with quad-transfer
support. Pi 4 and older onboard SPI controllers lack quad support.
Other hosts need compatible controller drivers and pin configuration.

See [SPI-HD / QSPI setup](../rpi5-spi-hd-qio.md) for wiring, firmware
configuration and host bring-up.

## SDIO reference wiring

Use the ESP-side signal assignments and pull-up guidance from [Hardware setup](../getting-started/hardware-setup.md#sdio). On Raspberry Pi, the reference mapping is:

| Function | Raspberry Pi physical pin |
|---|---:|
| DAT3 | 13 |
| CLK | 15 |
| CMD | 16 |
| DAT0 | 18 |
| DAT1 | 22 |
| DAT2 | 37 |
| ESP EN/reset (active low) | 31 |
| Additional GPIOs | Board-selected free GPIOs; see [additional GPIOs](../getting-started/hardware-setup.md#additional-gpio-connections) |
| Ground | 39 |

For the legacy Raspberry Pi MMC controller (`sdio` overlay), to enable full-chip recovery with host-controlled ESP EN, first install
`host/overlays/esp32-sdio-pwrseq.dtbo` into the Raspberry Pi boot overlays
directory, then enable the reset pwrseq **before** the SDIO overlay in the active
`config.txt`:

```text
dtoverlay=esp32-sdio-pwrseq
dtoverlay=sdio,poll_once=off
```

The ESP overlay marks the MMC host with `espressif,full-chip-reset`; the Linux
driver will only treat `mmc_hw_reset()` as a firmware reincarnation when that
explicit marker and a bound pwrseq are both present. Reboot after changing the
boot Device Tree. Without this overlay, SDIO remains supported and recovery uses
the generation-ACKed in-band software reboot fallback. On other MMC controllers, including RP1, use the appropriate controller pinctrl and an equivalent power-sequence node rather than assuming the legacy overlay targets the correct device.

## USB reference connection

ESP32-S3 provides a native USB Full-Speed bulk interface and ESP32-S31 a native USB 2.0 High-Speed one. Connect the ESP native USB port (on S3 development boards, the USB OTG connector rather than the UART bridge) directly to any available USB port on the Raspberry Pi using a standard USB cable.

- USB runtime requires no Raspberry Pi Handshake/Data Ready GPIOs, Device Tree overlay or external D+/D- pull-ups. Route EN and the [USB additional GPIOs](../getting-started/hardware-setup.md#usb) as shown in Hardware setup.
- VBUS is present on the normal USB cable; power the ESP board according to its board design.
- Ready replay and firmware restart requests are communicated in-band with USB vendor control transfers.
- Verify USB enumeration with `lsusb -d 303a:4002`.

## Bluetooth HCI over UART

If Bluetooth HCI uses UART, connect the Raspberry Pi UART to the ESP-side pins listed in [Hardware setup](../getting-started/hardware-setup.md#bluetooth-hci-over-uart).

| Signal on Raspberry Pi | Physical pin | Connect to ESP |
|---|---:|---|
| TX | 8 | ESP RX |
| RX | 10 | ESP TX |
| RTS | 11 | ESP CTS |
| CTS | 36 | ESP RTS |

Enable the UART hardware and free the onboard Bluetooth UART when the 40-pin UART is used for ESP HCI:

```text
enable_uart=1
dtoverlay=disable-bt
```

Disable the Raspberry Pi Bluetooth UART service:

```sh
sudo systemctl disable hciuart
```

Remove any `console=serial0,...` setting from the active kernel command line before using that UART for HCI. Recent Raspberry Pi OS images keep the command line in `/boot/firmware/cmdline.txt`.

### Raspberry Pi 5 and other RP1-based models

On Raspberry Pi 5, the debug UART and the 40-pin header UART0 are separate
controllers. Do not use the legacy pinmux values or assume `/dev/serial0`
points to the header. In the active boot configuration, enable the RP1 UART:

```text
dtoverlay=uart0-pi5,ctsrts
```

For two-wire H4, use `dtoverlay=uart0-pi5` without `ctsrts`. The earlier
`disable-bt` procedure applies to pre-RP1 boards that share their header UART
with onboard Bluetooth; it is not required to enable RP1 UART0. Reboot, then
check `sudo pinctrl get 14-17` for TXD0/RXD0 and, for four-wire HCI, CTS0/RTS0.
Ensure the UART is not used by a console/getty or another service.

The `rpi_init.sh btuart` and `btuart_2pins` options validate the live RP1
pinmux and resolve the header tty from its Device Tree node before changing
the Hosted transport. They do not remux RP1 GPIOs or attach HCI; use the
reported device with the H4 attachment procedure in [Bluetooth](../guides/bluetooth.md#hci-over-uart).
The ESP firmware pin assignments must match the actual board wiring.

## `rpi_init.sh` helper

From `host/`:

```sh
./rpi_init.sh sdio
# or
./rpi_init.sh spi
# or (Pi 5 with quad-capable controller driver)
./rpi_init.sh spi_hd
# or
./rpi_init.sh usb
```

For non-reference wiring, pass the actual BCM GPIOs explicitly; for example,
`./rpi_init.sh spi resetgpio=6 handshakegpio=5 datareadygpio=12`.
For a board-owned boot Device Tree, set the GPIOs in that Device Tree instead.

The helper combines the common module build/load flow with Raspberry Pi-specific bus and GPIO setup. For SPI, it compiles and applies the Device Tree overlay (`overlays/esp32-spi.dtbo` and `spidev_disabler.dtbo`) using the reference GPIOs unless explicitly overridden. For SDIO, it builds `overlays/esp32-sdio-pwrseq.dtbo` when `dtc` is available and, after loading the driver, waits briefly for the ESP SDIO function to bind before verifying the full-chip-reset marker on that controller ancestry; neither `dtc` nor the hardware-reset overlay is required for the acknowledged software-reboot fallback. For USB runtime, no GPIO or Device Tree setup is required; `./rpi_init.sh usb` builds and loads `esp32_usb.ko`, and the USB core binds the device when connected.

The SPI and SDIO reference mappings are alternatives, not simultaneous configurations: Raspberry Pi legacy SDIO uses BCM22..27, which overlaps the recommended SPI Handshake at BCM22; the SDIO pwrseq and SPI also share BCM6 for reset. The helper reads the live SDIO `brcm,pins` group and pwrseq reset GPIO and refuses SPI only when those boot-owned GPIOs overlap SPI0 (GPIO7..11) or the selected ESP control GPIOs. Alternate Raspberry Pi SDIO groups such as GPIO34..39 can therefore coexist with SPI when the complete GPIO sets are disjoint. Unknown/custom active SDIO pinmuxes still fail closed.

Useful arguments include:

| Argument | Purpose |
|---|---|
| `ap_support` | Build with access-point support |
| `btuart` | Prepare legacy Pi pins or validate RP1 pinmux and tty for four-wire HCI UART |
| `btuart_2pins` | Prepare legacy Pi pins or validate RP1 TX/RX and tty for two-wire HCI UART |
| `resetgpio=<BCM-number>` | Override ESP reset GPIO for SPI or SPI-HD; default is BCM6 (`resetpin=` is accepted as an alias) |
| `handshakegpio=<BCM-number>` | Override Handshake GPIO in SPI FD Device Tree overlay; default is BCM22 |
| `datareadygpio=<BCM-number>` | Override Data Ready GPIO; default is BCM12 in both transports |
| `rawtp_host_to_esp` | Run raw host-to-ESP transport traffic |
| `rawtp_esp_to_host` | Run raw ESP-to-host transport traffic |
| `ota_file=/path/to/firmware.bin` | After bring-up, queue the image on the single bound device (`esp_hosted_ota_path`) and reset it to start OTA |

Use canonical decimal BCM GPIO numbers (no leading zeros). For custom SDIO EN
wiring, set `resetgpio` on the boot-time `esp32-sdio-pwrseq` overlay instead.
Run `./rpi_init.sh --help` for the complete argument list. When changing transports, start from a clean host boot without the previous transport overlay or driver and select the matching ESP firmware. Do not load both SPI transports on the same chip select.

### Select hosted Bluetooth or Thread

`rpi_init.sh` loads the selected transport module with the default secondary-radio request (`none`). After bring-up, select hosted Bluetooth, Thread RCP, or both through sysfs:

```sh
# USB example
echo bt+154 | sudo tee /sys/module/esp32_usb/parameters/radio_service
cat /sys/module/esp32_usb/parameters/radio_service_active
```

Use `esp32_sdio`, `esp32_spi` (FD or HD) or `esp32_usb` in the path for the selected transport.

## Verify bring-up

After loading the driver:

```sh
iw dev
ip link
lsmod | grep esp32
```

If the ESP interface does not appear, save `dmesg` and the ESP serial log and continue with [Troubleshooting](../troubleshooting.md).
