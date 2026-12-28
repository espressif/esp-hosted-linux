# Quick start

Use a Linux host with the selected SDIO, SPI, SPI-HD/QSPI or USB controller and the required GPIOs. See [Porting](../porting.md) for platform-specific bus, pinctrl and Device Tree setup.

## Before you start

You need:

- a supported ESP target and transport
- a Linux host with a compiler, `make`, and headers/build tree for its running kernel
- the bus, required sidebands, EN/reset and additional GPIO wiring from [Hardware setup](hardware-setup.md)
- a supported ESP programming interface or a preprogrammed device
- Git and the tools required by ESP-IDF
- `iw` for Wi-Fi bring-up, BlueZ tools for Bluetooth, and OpenThread POSIX (`ot-daemon` and `ot-ctl`) for Thread RCP bring-up

Pick the target and transport from [Supported hardware](../reference/supported-hardware.md), then follow [Hardware setup](hardware-setup.md).

## 1. Build and flash ESP firmware

Prepare the ESP-IDF checkout used by this repository:

```sh
cd esp/esp_driver
./setup.sh
. ./esp-idf/export.sh
cd network_adapter
```

Choose the ESP target and transport:

```sh
idf.py set-target ESP_TARGET
idf.py menuconfig
```

Replace `ESP_TARGET` with the selected target, such as `esp32c6` (use `idf.py --preview set-target esp32s31` for ESP32-S31).

Under **Example Configuration → Transport layer**, choose SDIO, SPI, SPI-HD/QSPI or USB. The available choices depend on the ESP target; USB runtime is available on ESP32-S3 and ESP32-S31.

For SPI and SPI-HD/QSPI, keep the default pin assignment. Use custom GPIOs only if required by the board wiring. SDIO bus pins are fixed. See [Hardware setup](hardware-setup.md).

For Bluetooth, select **Bluetooth HCI interface** under **Example Configuration** after enabling Bluetooth in ESP-IDF. Keep **ESP-Hosted transport** to carry HCI over the selected bus, or choose **Dedicated UART (H4)** and configure its pins, baud rate and flow control. See [Bluetooth](../guides/bluetooth.md).

For Thread, enable IEEE 802.15.4 / Thread RCP and select Hosted transport or dedicated UART in firmware, independently of Bluetooth. Disable **Enable Wi-Fi over ESP-Hosted** if no WLAN is required. See [Thread RCP](../guides/thread-rcp.md).

Build and flash using a supported ESP programming port:

```sh
idf.py -p SERIAL_PORT build flash
```

Replace `SERIAL_PORT` with the supported programming port. Skip flashing only if the device already has matching firmware. Run `idf.py -p SERIAL_PORT monitor` if the firmware console is available on that port.

[Build, flash, and load](build-and-flash.md) covers setup options, Windows firmware setup, cross-builds, and module loading in more detail.

## 2. Prepare the Linux host

Configure the selected bus, pinctrl, reset GPIO, and any required sideband GPIOs before loading ESP-Hosted-Linux.

- **SDIO:** Linux must enumerate the ESP SDIO function, with the required CMD/DAT pull-ups and interrupt path working.
- **SPI:** Linux must own the intended SPI bus/chip select and receive Handshake and Data Ready GPIO interrupts.
- **SPI-HD/QSPI:** Configure the quad-capable controller and Data Ready interrupt; see [SPI-HD / QSPI Device Tree binding](../porting.md#spi-hd-qspi-device-tree-binding).
- **USB:** Connect the target's native USB OTG port to the Linux host; standard Linux USB host drivers will enumerate the device.

Use [Hardware setup](hardware-setup.md) for signal requirements and [Porting](../porting.md) for platform integration.

## 3. Build and load the host driver

From `host/`, set `transport` to `sdio`, `spi` or `usb` to match the firmware. For example:

```sh
transport=sdio
make target="$transport"
sudo modprobe bluetooth   # skip on a kernel without Bluetooth
sudo modprobe cfg80211
sudo insmod "./esp32_${transport}.ko"
```

Load only the module for the selected transport.

The default secondary-radio selection is `none`. To enable Bluetooth or Thread at load time, specify `radio_service` in the `insmod` command.

ESP-Hosted kernel drivers do not take a `resetpin=` module argument. Connect EN and the additional GPIOs according to Hardware setup. For SDIO, configure MMC power sequencing; use `espressif,full-chip-reset` only when the power-sequence provider actually toggles ESP EN. For SPI and SPI-HD/QSPI, define the control GPIOs in Device Tree. See [Porting](../porting.md) for the respective bindings.

Wi-Fi, if enabled in firmware, is independent of the secondary-radio selection. Firmware keeps Hosted Bluetooth and Thread off until requested with `radio_service`:

| Value | Hosted secondary services |
|---|---|
| `none` | none (Wi-Fi if enabled) |
| `bt` | Bluetooth HCI |
| `154` | IEEE 802.15.4 RCP |
| `bt+154` | Bluetooth HCI and IEEE 802.15.4 RCP |

For example, use this as the USB module-load command when both hosted Bluetooth and Thread are required:

```sh
sudo insmod ./esp32_usb.ko radio_service=bt+154
```

The same parameter is available on all four transport modules when firmware advertises the requested service. On an already loaded module, change it through `/sys/module/<module>/parameters/radio_service`.

## 4. Check bring-up

List wireless interfaces instead of assuming the ESP interface is always `wlan0`:

```sh
iw dev
ip link
```

A successful Wi-Fi bring-up creates a `wlanX` interface only when Wi-Fi is enabled in firmware. If `radio_service` includes `bt`, Linux also registers an HCI controller. If it includes `154`, the driver creates `/dev/esp_rcp0` after firmware confirms RCP activation.

For example, with USB:

```sh
cat /sys/module/esp32_usb/parameters/radio_service_active
ls -l /dev/esp_rcp0
bluetoothctl list
```

Check module state and kernel logs if an expected interface is missing:

```sh
lsmod | grep esp32
dmesg | tail -n 100
```

If the ESP boot event never reaches Linux, start with [Troubleshooting](../troubleshooting.md).

## 5. Use Wi-Fi, Bluetooth, or Thread

- [Wi-Fi station](../guides/wifi-station.md)
- [Wi-Fi access point](../guides/wifi-access-point.md)
- [Bluetooth](../guides/bluetooth.md)
- [IEEE 802.15.4 RCP (Thread / Zigbee)](../guides/thread-rcp.md)
- [OTA firmware update](../guides/ota.md)
