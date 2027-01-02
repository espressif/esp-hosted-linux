# Troubleshooting

Start at the transport and work upward:

**power/wiring → bus enumeration → ESP boot exchange → WLAN/HCI/RCP registration → Wi-Fi/Bluetooth/Thread behavior**

If the bus is not working, debugging `wpa_supplicant` or BlueZ first will not help.

## Collect these first

```sh
uname -a
iw dev
ip link
lsmod | grep -E 'esp32|cfg80211|bluetooth'
dmesg
```

Save the ESP firmware log if a console is available. Record ESP target, transport, firmware revision, Linux kernel, host board, and steps to reproduce.

For Wi-Fi protocol failures, capture traffic over the air when possible. For Bluetooth, use `btmon`. For Thread/RCP failures, save the `ot-daemon` log and the requested/active radio-service values.

## SDIO device is not detected

1. Check power, reset, CMD/DAT wiring, grounds, and target-specific pull-ups.
2. Shorten wiring and lower clock speed for bring-up.
3. Confirm the MMC/SDIO controller and pinctrl are enabled in Linux.
4. Check enumeration:

   ```sh
   ls /sys/bus/sdio/devices
   dmesg | grep -i -E 'mmc|sdio|esp'
   ```

5. ESP-Hosted host code recognizes IDs `6666:2222`, `6666:3333`, `0092:6666`, and `0092:7777`.
6. If enumeration works but transfers fail, look for CMD53 or interrupt errors, then inspect the length/buffer counters in [SDIO transport](architecture/sdio.md).

Do not copy ESP32-specific electrical or timing workarounds to newer targets without checking that target first.

## SPI does not receive the boot event

Check:

- Device Tree node `compatible = "espressif,esp32-spi"` is applied and driver is bound
- host reset GPIO defined in Device Tree really resets ESP
- ESP firmware is built for SPI
- `spidev` does not own the same bus/CS
- host and ESP use matching SPI mode (`CONFIG_ESP_SPI_MODE` on firmware matching Linux Device Tree `spi-cpol`/`spi-cpha`; default is mode 2)
- Handshake and Data Ready GPIOs are described with correct active polarity in Device Tree and generate interrupts
- wiring is short with a good ground
- SPI clock is low enough for initial bring-up

The host starts SPI in the Device Tree-configured mode (default mode 2) at 1 MHz for bootstrap/recovery, then switches to the operating clock advertised by firmware (or configured initial rate / 10 MHz fallback).

If the controller keeps CS asserted longer than ESP expects, check firmware option `ESP_SPI_DEASSERT_HS_ON_CS`.

## SPI-HD/QSPI does not receive the boot event

Check that the firmware uses SPI-HD, the `espressif,esp32-spi-hd` node binds to the driver, the host controller supports the required quad phases, and the mode matches the firmware (default 3). Verify CS, CLK, D0–D3, Data Ready and EN against [Hardware setup](getting-started/hardware-setup.md#spi-hd-qspi). Check pinctrl and chip-select ownership, then lower the clock for bring-up. See [SPI-HD/QSPI transport](architecture/spi-hd.md).

## USB device is not detected

1. Check physical USB cable connection and host USB port power. On ESP32-S3 development boards, use the native USB OTG connector, not the USB-to-UART bridge connector.
2. Confirm ESP32-S3 or ESP32-S31 firmware is configured and built for USB transport (`CONFIG_ESP_USB_HOST_INTERFACE=y`).
3. Check USB device enumeration in Linux:

   ```sh
   lsusb -d 303a:4002
   dmesg | grep -i -E 'usb|esp32_usb'
   ```

   The device should appear with vendor ID `303a` and product ID `4002` (Espressif ESP-Hosted Network Adapter).
4. Verify that the `esp32_usb` kernel module is loaded:

   ```sh
   lsmod | grep esp32_usb
   ```

5. If `esp32_usb` is loaded and the USB device enumerates, but WLAN does not appear, check `dmesg` for endpoint allocation errors or firmware boot notification timeouts.

## WLAN interface is missing

First confirm the ESP boot exchange succeeded in host and ESP logs.

Then run:

```sh
lsmod | grep esp32
iw dev
ip link
```

If the ESP WLAN interface exists but is down, bring up the interface name reported by `iw dev`:

```sh
sudo ip link set <wlan-interface> up
```

If no ESP WLAN interface appears, save the full module-load `dmesg` and ESP boot log. The final user-space error alone is usually not enough.

## Wi-Fi connects but data does not pass

Use the ESP interface name shown by `iw dev`:

```sh
ip address show dev <wlan-interface>
ip route
iw dev <wlan-interface> link
```

Then narrow the problem to Linux IP setup, hosted transport, ESP radio path, or over-the-air traffic. Capture counters and a wireless trace when useful.

## Authentication or association fails

Collect verbose `wpa_supplicant` or `hostapd` logs, host `dmesg`, ESP logs, and an air capture.

Check that AP security, PMF settings, band/channel, and firmware capability match the ESP target you are running.

## Bluetooth controller is missing

For HCI over the Hosted transport:

```sh
bluetoothctl list
sudo btmon
```

Confirm Bluetooth is enabled in ESP firmware and Linux has the `bluetooth` module. If `radio_service=bt` fails with `Operation not supported` and the kernel log says the kernel has no Bluetooth support, the driver was built for a kernel without `CONFIG_BT`; enable it and rebuild the driver. For hosted HCI, also verify that the active service contains `bt`:

```sh
cat /sys/module/<esp32-module>/parameters/radio_service
cat /sys/module/<esp32-module>/parameters/radio_service_active
```

Replace `<esp32-module>` with `esp32_sdio`, `esp32_spi`, `esp32_usb` or `esp_hosted` when exactly one adapter is bound. For multiple adapters, inspect the specific bus device's `esp_hosted_state`, `esp_hosted_firmware_version`, `esp_hosted_radio_service_status` and `esp_hosted_radio_service_active`; see [Multi-adapter operation](guides/multi-adapter.md).

For UART HCI also check:

- TX/RX direction and pinmux
- CTS/RTS if hardware flow control is enabled
- matching baud rate
- matching flow-control mode (`flow` vs `noflow`)
- no serial console or onboard Bluetooth service owns the UART
- Linux HCI-UART attachment completed successfully

## IEEE 802.15.4 RCP device is missing or the host stack disconnects

For the hosted RCP path, check that firmware advertises RCP availability and that the host requested the service:

```sh
cat /sys/module/<esp32-module>/parameters/radio_service
cat /sys/module/<esp32-module>/parameters/radio_service_active
ls -l /dev/esp_rcp0
dmesg | grep -i -E 'rcp|radio service'
```

`/dev/esp_rcp0` is created only after `154` is active. A second process cannot open the device while another RCP owner is active; it receives `EBUSY`.

The driver treats a live RCP session as a stateful stream. Closing the active RCP file, changing to a service set that removes RCP, or detecting ambiguous Spinel transport loss can restart the ESP firmware. A host stack using an old generation can see `ENODEV`; restart that process after the ESP link has recovered.

If activation fails, collect both host `dmesg` and the ESP serial log. Firmware-side fatal recovery messages start with `RCP fatal recovery:`.

## Host and firmware do not complete the boot/command exchange

When debugging protocol or command failures, start with host driver and ESP firmware from the same repository revision or release. Mixing versions can introduce capability or command-format differences.

Compare the two releases on the running system:

```sh
cat /sys/module/<esp32-module>/version
cat /sys/module/<esp32-module>/parameters/fw_version
```

`fw_version` is the firmware release that the ESP reported at boot-up. It is empty until the ESP has booted, and it does not depend on debugfs.

Save both sides of the boot exchange before changing higher-level Wi-Fi configuration.

## Unknown SDIO kernel symbols

If module loading reports unresolved MMC/SDIO symbols, check that the running kernel provides the required support as built-in code or modules.

On some systems, loading the relevant SDHCI/MMC module resolves this. If not, make sure ESP-Hosted was built against the exact running kernel build tree and matching `Module.symvers`.

## OTA fails

Keep host `dmesg` and ESP serial logs.

Find where the update stopped: file access, transfer, flash write, ESP restart, or link re-enumeration.

After an apparent success, check firmware version and make sure the hosted link returns. Transfer completion alone does not prove the new image booted.

## Reporting an issue

Include:

- ESP target and board/module
- transport and bus clock or UART baud rate
- Linux host and kernel
- firmware/host commit or release
- host `dmesg`
- ESP serial log
- relevant `wpa_supplicant`, `hostapd`, BlueZ, `btmon`, or `ot-daemon` logs
- air capture for Wi-Fi protocol failures when available
