# Build, flash, and load

ESP-Hosted-Linux has two build products:

1. ESP firmware in `esp/esp_driver/network_adapter/`
2. Linux host driver in `host/`

The ESP firmware flow is independent of the Linux host. The host driver can run on any Linux platform with the required transport controller, GPIO, and kernel integration.

## 1. Prepare ESP-IDF

The repository pins the ESP-IDF revision used by its firmware.

On Linux or macOS:

```sh
cd esp/esp_driver
./setup.sh
. ./esp-idf/export.sh
```

A normal `./setup.sh` does not reset the main repository. It clones the expected ESP-IDF revision when needed and installs its prerequisites.

<details markdown="1">
<summary><strong>If an existing esp-idf checkout is at the wrong revision</strong></summary>

The setup script stops rather than changing an unexpected checkout automatically.

- `./setup.sh -u` resets and updates only the managed `esp-idf/` checkout after confirmation.
- `./setup.sh -f` is destructive: after confirmation it runs `git reset --hard` in the main repository, removes `esp-idf/`, and recreates it.

Do not use `-f` when you have local work to keep.

</details>

<details markdown="1">
<summary><strong>Windows ESP firmware setup</strong></summary>

From PowerShell:

```powershell
cd esp\esp_driver
.\setup.ps1
.\esp-idf\export.ps1
cd network_adapter
```

Then use the same `idf.py set-target`, `menuconfig`, `build`, and `flash` flow described below.

</details>

## 2. Build and flash ESP firmware

```sh
cd network_adapter
idf.py set-target ESP_TARGET
idf.py menuconfig
```

Replace `ESP_TARGET` with the selected target, such as `esp32c6` (use `idf.py --preview set-target esp32s31` for ESP32-S31 in ESP-IDF v6.1).

Under **Example Configuration → Transport layer**, choose **SDIO interface**, **SPI interface**, **SPI half-duplex/QIO interface**, or **USB interface**. SDIO appears only when the target has SDIO-slave support, and USB appears on ESP32-S3 and ESP32-S31.

For SPI and SPI-HD/QSPI, use the default GPIO assignment in menuconfig. Change it only if required by the board wiring. SDIO bus pins are fixed. Follow [Hardware setup](hardware-setup.md) for the pin assignments, EN/reset and additional GPIOs.

Bluetooth normally shares the selected Hosted transport. After enabling Bluetooth in ESP-IDF, select **Example Configuration → Bluetooth HCI interface**. For a separate UART, select **Dedicated UART (H4)** and configure **Bluetooth dedicated UART**. The GPIO assignments are listed in [Hardware setup](hardware-setup.md#bluetooth-hci-over-uart).

Build and flash using a supported programming port:

```sh
idf.py -p SERIAL_PORT build flash
```

Replace `SERIAL_PORT` with the ESP programming port. Boards without an accessible programming port must be programmed before assembly or using a suitable fixture.

If the firmware console is available on that port, open the monitor:

```sh
idf.py -p SERIAL_PORT monitor
```

Use [Supported hardware](../reference/supported-hardware.md) to choose a target and transport, and [Hardware setup](hardware-setup.md) for signal requirements.

## 3. Build the Linux host driver

Build against the kernel that will load the module. For a native build, the normal kernel build tree is:

```text
/lib/modules/$(uname -r)/build
```

Install matching kernel headers or prepare the kernel build tree first. The kernel needs `CONFIG_CFG80211` and the subsystem of the selected transport. `CONFIG_BT` is optional: without it the driver supports Wi-Fi and the IEEE 802.15.4 RCP.

From `host/`, choose one build target (`sdio`, `spi` or `usb`) to match the firmware. For example:

```sh
make target=sdio
```

For cross-builds, pass `ARCH`, `CROSS_COMPILE`, and `KERNEL`:

```sh
make target=sdio \
  ARCH=TARGET_ARCH \
  CROSS_COMPILE=/path/to/toolchain-prefix- \
  KERNEL=/path/to/kernel/build
```

Choose `target=sdio`, `spi` or `usb` for a standalone transport, or `target=hosted` for the unified `esp_hosted.ko` supporting all of them. Both FD and SPI-HD use `target=spi`; the device compatible selects the protocol per binding. [Card SPI](../architecture/spi-card.md) uses `target=sdio`, like its firmware. See [Multi-adapter operation](../guides/multi-adapter.md) for per-device discovery, controls and clock defaults. [Porting](../porting.md) covers bus, GPIO, pinctrl, and device-tree integration on another Linux platform.

## 4. Load the Linux driver

Configure the selected controller and control GPIOs before inserting the module. See [Hardware setup](hardware-setup.md) and [Porting](../porting.md).

| Transport | Module | Host integration |
|---|---|---|
| SDIO | `esp32_sdio.ko` | MMC/SDIO controller, pinctrl, MMC power sequence for EN reset |
| SPI | `esp32_spi.ko` | `espressif,esp32-spi` Device Tree node, Handshake, Data Ready and EN |
| SPI-HD/QSPI | `esp32_spi.ko` | `espressif,esp32-spi-hd` Device Tree node, Data Ready and EN |
| Card SPI | `esp32_sdio.ko` | `espressif,esp32-spi-card` Device Tree node, DAT1 as interrupt and EN; firmware for SDIO |
| USB | `esp32_usb.ko` | Standard USB enumeration; native OTG connection |

From `host/`, load the common dependencies and the module for the selected transport:

```sh
sudo modprobe bluetooth   # skip on a kernel without Bluetooth
sudo modprobe cfg80211
sudo insmod ./esp32_sdio.ko
```

Replace the module filename with the appropriate one from the table. Do not load multiple standalone transport modules for the same ESP device. The kernel driver does not take a `resetpin=` argument.

On Raspberry Pi, see [Raspberry Pi reference](../reference/raspberry-pi.md) for controller setup and the `rpi_init.sh` helper.

### Select Bluetooth and IEEE 802.15.4 services

Wi-Fi does not require a secondary-radio selection. Hosted Bluetooth and the IEEE 802.15.4 RCP are selected with `radio_service` when firmware advertises runtime radio-service control:

| Value | Result |
|---|---|
| `none` | Wi-Fi only |
| `bt` | Wi-Fi + hosted Bluetooth HCI |
| `154` | Wi-Fi + IEEE 802.15.4 RCP |
| `bt+154` | Wi-Fi + hosted Bluetooth HCI + IEEE 802.15.4 RCP |

Set the value at module insertion:

```sh
sudo insmod ./esp32_usb.ko radio_service=154
```

or change it later:

```sh
echo bt+154 | sudo tee /sys/module/esp32_usb/parameters/radio_service
cat /sys/module/esp32_usb/parameters/radio_service_active
```

On a kernel without Bluetooth support (`CONFIG_BT=n`), `bt` and `bt+154` are rejected with `Operation not supported` and a kernel log message; `none` and `154` work as usual. With `radio_service=bt` on the `insmod` command line, the module does not load.

Use the module name from the table in the sysfs path for exactly one bound adapter. For multiple adapters use the [per-device radio control](../guides/multi-adapter.md). Dedicated UART HCI and RCP are configured separately and do not use `radio_service`. Adding a service is applied in place. Removing any active hosted secondary service requires a controlled ESP firmware restart.

Unload with:

```sh
sudo rmmod esp32_sdio
# or
sudo rmmod esp32_spi
# or
sudo rmmod esp32_usb
```

## 5. Verify bring-up

```sh
lsmod | grep esp32
iw dev
ip link
```

A successful Wi-Fi bring-up creates a `wlanX` interface. Do not assume it will always be `wlan0`.

If the interface is missing, inspect the kernel log:

```sh
dmesg | tail -n 100
```

Then continue with [Troubleshooting](../troubleshooting.md).

### ESP32-S3 native USB Full-Speed

Use the normal flash image (no host-managed provisioning). On an S3 development board with separate UART and native USB connectors, attach the native OTG connector to Linux and use the UART bridge for flash/logs. On a custom board route GPIO19 (D−), GPIO20 (D+), ground, and board-appropriate VBUS/power; expose EN and GPIO0 for ordinary UART flashing. Keep GPIO0 high for normal boot. Do not connect USB VBUS directly to GPIO. See [hardware setup](hardware-setup.md#usb).

From `esp/esp_driver/network_adapter` after the normal pinned-IDF setup, use a clean configuration/build directory:

```sh
idf.py -D 'SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.defaults.esp32s3;sdkconfig.defaults.esp32s3_usb' set-target esp32s3
idf.py -D 'SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.defaults.esp32s3;sdkconfig.defaults.esp32s3_usb' build
idf.py -p /dev/ttyUSB0 flash monitor
```

Replace the serial port with the actual UART bridge. Do not use USB CDC or primary/secondary USB Serial/JTAG for the console; disable application USB Serial/JTAG. S3 USB OTG owns GPIO19/20. The normal S3 profile retains Hosted BLE via VHCI. S3 has no IEEE 802.15.4 radio. Keep the ordinary partition table and target flash-size settings appropriate for the board.

On Linux, build and load the existing USB module (`make target=usb` from `host/`, then `sudo insmod esp32_usb.ko`) or use the unified `target=hosted` module, not both. Check `lsusb -d 303a:4002`, `lsusb -t` (12M), `dmesg`, `iw dev`, and `bluetoothctl list`. Do not use the S31 480 Mbps signaling rate as a throughput target. The FS profile retains the common 16 KiB protocol limit, with 4 KiB TinyUSB FIFOs/read staging, 16 KiB stream staging and eight RX queue entries. Actual receiver goodput and memory margin require hardware qualification.
