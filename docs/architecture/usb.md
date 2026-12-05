# USB transport

ESP32-S3 uses its native USB OTG Full-Speed peripheral (12 Mbps signaling); ESP32-S31 uses native USB 2.0 High-Speed (480 Mbps signaling). Both use the same ESP-Hosted USB transport. Linux binds the device to `esp32_usb.ko`.

USB runtime does not use Handshake or Data Ready, and link setup and in-band recovery use the USB data and control pipes. Route EN and the target's additional GPIOs as shown below. See [Hardware setup](../getting-started/hardware-setup.md#usb).

<p align="center">
  <img src="../assets/usb-connection.svg" width="900" alt="USB OTG wiring including EN and additional GPIOs">
</p>

See [Hardware setup](../getting-started/hardware-setup.md#usb) for cabling and power notes.

## Device identification and endpoints

| Property | Value | Description |
|---|---|---|
| Vendor ID | `0x303A` | Espressif Systems |
| Product ID | `0x4002` | ESP-Hosted Network Adapter |
| Speed | Full-Speed / High-Speed | USB 2.0, 12 / 480 Mbps signaling |
| Interface | `0` | Vendor interface |
| Bulk IN | `0x82` | ESP → Linux, 64-byte (Full-Speed) or 512-byte (High-Speed) maximum packet size |
| Bulk OUT | `0x02` | Linux → ESP, 64-byte (Full-Speed) or 512-byte (High-Speed) maximum packet size |

The host discovers the bulk endpoints from the active interface descriptor rather than relying only on fixed endpoint numbers.

## Hosted framing over USB

USB bulk transfers carry a byte stream. ESP-Hosted frames that stream with the same packed 12-byte `struct esp_payload_header` used by SDIO and SPI.

Both sides keep a bounded linear receive accumulator:

1. wait until at least one complete ESP-Hosted header is present;
2. validate interface type, payload length, and offset;
3. wait for the complete frame;
4. queue the frame to the common ESP-Hosted receive path;
5. move any remaining bytes to the start of the accumulator.

The Linux USB driver schedules recovery when it detects framing loss. Firmware retains complete frames under queue or heap pressure and stops draining the TinyUSB FIFO until space becomes available. On firmware, an established RCP session is fail-closed: malformed framing triggers RCP fatal recovery instead of skipping Spinel bytes.

### USB packet-boundary padding

Full-Speed bulk endpoints use 64-byte packets; High-Speed bulk endpoints use 512-byte packets. When the firmware sends a logical ESP-Hosted frame whose length is an exact multiple of the negotiated endpoint packet size and is smaller than `ESP_USB_MAX_XFER` (16 KiB), it appends one zero byte. That forces a short USB packet and marks the end of the transfer without relying on a zero-length packet.

The Linux deframer tracks when this pad byte is expected and removes it before parsing the next ESP-Hosted header.

## Linux driver

`host/usb/esp_usb.c` implements the USB backend.

### RX

- 8 persistent RX URBs are allocated at probe time (`ESP_USB_RX_URBS`).
- Each RX buffer is 16 KiB (`ESP_USB_MAX_XFER`).
- RX URBs are anchored so disconnect/recovery can kill them as a group.
- A completed RX URB feeds the stream accumulator and is resubmitted while the transport is running.

### TX

- Common ESP-Hosted priority queues feed the USB TX worker.
- Up to 4 TX URBs can be in flight (`ESP_USB_TX_URBS`).
- Stateful Bluetooth and RCP traffic has explicit flush handling so stale traffic does not cross a reset/session boundary.

## Vendor control requests

The host initiates vendor, interface-recipient control transfers on endpoint 0. The current driver uses `bmRequestType = 0xC1` (device-to-host data stage) so firmware returns a 32-bit request status.

| Request | Code | Firmware action |
|---|---:|---|
| `ESP_USB_VENDOR_REQ_READY_REPLAY` | `0xA0` | Queue a fresh ESP-Hosted boot/ready event |
| `ESP_USB_VENDOR_REQ_SOFT_RESET` | `0xA1` | Schedule an ESP firmware restart with `esp_restart()` |

`READY_REPLAY` is used after probe to obtain the boot event without an external reset line. `SOFT_RESET` is not only a USB endpoint reset; it restarts the ESP firmware.

At probe the host sets `wValue` bit 0 (`ESP_USB_READY_REPLAY_RESYNC_RX`) on `READY_REPLAY`. A previous host binding can be unbound with a bulk-OUT URB cut mid-record and no USB detach; the host sends no bulk-OUT data before the READY event, so firmware drops any staged H2E bytes before replaying READY instead of parsing the new session's frames into a truncated record. Recovery-time `READY_REPLAY` keeps `wValue = 0`, because bulk OUT may still be in flight. Older firmware ignores `wValue`; older hosts send 0.

Firmware waits for enough IN FIFO space for a complete E2H record (including any pad) when it fits the configured FIFO. A timeout before any record byte is accepted is a clean drop at the USB transport layer; a failure after bytes have been accepted on a still-mounted interface requests firmware restart to protect byte-stream framing. Larger records may stream across FIFO writes. RCP delivery failure remains fail-closed in the common send path.

## Recovery behavior

Recovery depends on the failure:

- a normal probe or re-synchronization request uses `READY_REPLAY`;
- a data-path close/reset request uses `SOFT_RESET`;
- ambiguous USB stream loss or stateful HCI/RCP delivery failure is fail-closed and can restart firmware;
- after firmware returns, ESP-Hosted publishes a fresh boot event and rebuilds the host-side state.

Stateful HCI and Spinel streams are not continued after ambiguous byte loss.

## Hosted payloads

The USB bulk pipe carries Wi-Fi data, commands/events, hosted Bluetooth HCI, and hosted Thread RCP traffic. The common header identifies the interface and packet type. Bluetooth and RCP endpoints are created only when the corresponding runtime radio service is active.

See [Architecture overview](overview.md#transport-payload) and [IEEE 802.15.4 / Thread RCP](../guides/thread-rcp.md).

## Bring-up checklist

1. Connect ESP32-S3 or ESP32-S31 to a suitable USB host port with a known-good data cable.
2. Check enumeration:

   ```sh
   lsusb -d 303a:4002
   ```

3. Load/check the module:

   ```sh
   lsmod | grep esp32_usb
   ```

4. Check endpoint discovery and the boot event:

   ```sh
   dmesg | grep -i -E 'usb|esp32_usb|esp'
   ```

5. Check Wi-Fi:

   ```sh
   iw dev
   ```

6. If Bluetooth or Thread is required, check the active secondary-radio service:

   ```sh
   cat /sys/module/esp32_usb/parameters/radio_service_active
   ```

[USB troubleshooting](../troubleshooting.md#usb-device-is-not-detected) covers the initial enumeration path.
