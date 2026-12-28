# Bluetooth

For hosted Bluetooth, ESP-Hosted-Linux registers a standard Linux HCI controller after firmware advertises Bluetooth support and the host activates the Bluetooth service. ESP32 and ESP32-S31 support BR/EDR and BLE; the other Bluetooth-capable targets in this repository use BLE. [Supported hardware](../reference/supported-hardware.md) has the target summary.

## HCI over ESP-Hosted

The Linux kernel needs Bluetooth support (`CONFIG_BT`). Hosted Bluetooth is a runtime-selectable service. Wi-Fi remains available regardless of the Bluetooth selection when it is enabled in firmware. For a Bluetooth-only image, disable **Enable Wi-Fi over ESP-Hosted** under **Example Configuration**; the host registers HCI without a WLAN interface.

Request Bluetooth while loading the module:

```sh
sudo insmod ./esp32_usb.ko radio_service=bt
# Use radio_service=bt+154 when Thread RCP is also required.
```

For an already loaded module:

```sh
echo bt | sudo tee /sys/module/esp32_usb/parameters/radio_service
cat /sys/module/esp32_usb/parameters/radio_service_active
```

Use the module for the selected transport: `esp32_sdio`, `esp32_spi` (FD or HD) or `esp32_usb`. Once firmware confirms the service, the driver registers an HCI controller with the Linux Bluetooth stack. Before powering it on, wait for the controller to appear and the per-device `esp_hosted_radio_service_status` to report `status=applied`. With multiple adapters, use the intended binding's `esp_hosted_radio_service` and `esp_hosted_radio_service_active` files rather than the global runtime parameter; see [Multi-adapter operation](multi-adapter.md).

ESP32 and ESP32-S31 provide BR/EDR + BLE dual-mode HCI. The other Bluetooth-capable targets in the supported-hardware table provide BLE HCI.

Check the controller with:

```sh
bluetoothctl list
bluetoothctl show
```

For HCI tracing:

```sh
sudo btmon
```

## HCI over UART

Bluetooth HCI can use a dedicated UART independently of the Wi-Fi transport. UART HCI is a separate physical path and is not controlled by the hosted `radio_service` parameter. It needs matching configuration on both sides:

1. Run `idf.py menuconfig` and enable Bluetooth in ESP-IDF. Under **Example Configuration → Bluetooth HCI interface**, select **Dedicated UART (H4)**.
2. Under **Bluetooth dedicated UART**, select the baud rate, pins and flow control, and the UART port where configurable. Rebuild and flash the firmware.
3. Wire the ESP UART as shown in [Hardware setup](../getting-started/hardware-setup.md#bluetooth-hci-over-uart)
4. Configure the selected Linux UART and pinctrl
5. Make sure no serial console or other service owns that UART
6. Attach the serial device to the Linux Bluetooth stack

On systems that provide `hciattach`, use hardware flow control for a 4-wire setup:

```sh
sudo hciattach -s BAUD_RATE UART_DEVICE any BAUD_RATE flow
```

For a 2-wire TX/RX setup, disable flow control on both ESP and Linux:

```sh
sudo hciattach -s BAUD_RATE UART_DEVICE any BAUD_RATE noflow
```

Replace `UART_DEVICE` with the Linux serial device connected to ESP, for example `/dev/ttyS1`, and `BAUD_RATE` with the value configured in ESP firmware.

Recent BlueZ packages may provide `btattach` or a distribution-managed HCI-UART service instead. Use the attachment mechanism supported by your distribution, but keep H4 protocol, baud rate, and flow control consistent with ESP firmware.

## Scan and pair

Start `bluetoothctl`:

```sh
bluetoothctl
```

Then run:

```text
power on
agent on
default-agent
scan on
```

After finding a peer:

```text
scan off
pair <peer-address>
trust <peer-address>
connect <peer-address>
```

Use `info <peer-address>` to inspect the peer and `disconnect <peer-address>` to disconnect.

## BLE advertising and GATT

`bluetoothctl` advertising/GATT commands vary somewhat by BlueZ version. For bring-up:

1. confirm the ESP HCI controller appears in Linux
2. run `btmon` in another terminal
3. use `bluetoothctl` to power the controller and configure advertising or pairing
4. use a known BLE peer to test GATT discovery, reads, and writes

Record the BlueZ version and exact commands when results need to be reproducible.

## Diagnostics

Start with:

```sh
bluetoothctl show
sudo btmon
journalctl -u bluetooth --no-pager
```

For hosted HCI, also check that `radio_service_active` contains `bt`. Removing an active hosted Bluetooth service requires a controlled firmware restart because controller teardown crosses a firmware lifetime boundary.

Also save host `dmesg` and ESP serial logs. For UART HCI, check baud rate, flow control, pinmux, and whether another service or serial console still owns the UART.
