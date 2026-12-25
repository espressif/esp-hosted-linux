# OTA firmware update

ESP-Hosted-Linux can send an ESP firmware image over the hosted command path.
OTA requires a working Hosted link and matching firmware partition layout; it
is not ROM download.

## Select the exact physical adapter

Load the desired driver normally (standalone or unified). See
[Multi-adapter operation](multi-adapter.md) for device discovery. Identify
the intended physical bus path, chip and firmware before selecting the image.

```sh
# Example only: replace with the verified target's actual sysfs path.
DEV=/sys/bus/sdio/devices/mmc1:0001:1
cat "$DEV/esp_hosted_bus_path" "$DEV/esp_hosted_transport"
cat "$DEV/esp_hosted_firmware_version" "$DEV/esp_hosted_state"
```

Confirm `ready`, the actual chip identity and the exact image target. Then
queue the absolute path on that binding and request its firmware reset:

```sh
printf '%s\n' /absolute/path/to/firmware.bin | sudo tee "$DEV/esp_hosted_ota_path"
echo 1 | sudo tee "$DEV/esp_hosted_reset"
```

The write queues the image; it does not immediately transfer it. The next BOOT
reconstruction on that binding consumes the queued path. Reset requires a
supported reset mechanism and may cause physical re-enumeration. During an
outstanding counted reset, the pending path can follow an identified USB device
with matching physical bus slot and nonempty serial number within the reprobe
record's lifetime. It does not follow an arbitrary replacement, ordinary
unplug or a device without matching identity. Rediscover and verify the target
and inspect the OTA logs before retrying.

Insertion-time `ota_file=` is rejected on all module targets because even a
standalone transport may bind multiple devices. For exactly one ready device,
the legacy write-only runtime module parameter is retained, but explicit sysfs
targeting is recommended. Never select an OTA target by probe order.

## Build for a board from an older release

Start with the sdkconfig with which the installed firmware was built. The pin
layout has changed since release 1.0.6, and firmware with other pins than the
board has no link to the host. OTA cannot repair that.

**The pins of the sdkconfig match the current layout:** the build uses it.
SDIO bus pins have not changed.

**They do not match:** the build stops with `THE PIN LAYOUT HAS CHANGED` and
lists each pin. It stops until this sdkconfig is removed:

1. Make a copy of the sdkconfig. Remove the sdkconfig and the build directory,
   then run `idf.py set-target <target>`.
2. Run `idf.py menuconfig`. Select the transport and your other options again.
3. If the board keeps its wiring, select **Custom GPIOs** and enter the pins of
   the board. The message lists them. For Bluetooth on its own UART, enter the
   UART pins as well.
4. Build. The build warns about each pin which differs from the default. Compare
   this list with the board before you send the image.

Release 1.0.6 had the SPI bus pins, and the Bluetooth UART pins of ESP32, C3 and
S3, in its source, not in the sdkconfig. The build assumes the original values.
If you changed them in the source, use your own values in step 3.

With an old sdkconfig, the build also optimizes ESP32 firmware for size and
moves Wi-Fi code out of IRAM, because it does not fit otherwise. It turns off
the USB console if the board uses its pins, for example ESP32-C5 over SDIO.

The update keeps the partition table and the bootloader which are on the board.

## Before updating

- Use an image for the exact ESP target and expected partition layout.
- Ensure host and firmware releases match, including after OTA. The driver
  refuses firmware of another release. Send the new firmware with the driver
  which is installed today, then load the new driver. The driver of release
  1.0.6 takes the image as `ota_file=/absolute/path` when it is loaded.
- After the restart of the ESP, the old driver reports an incompatible release
  with the new firmware version. This is expected and shows that the update
  worked.
- For SPI, prepare the Device Tree before you load the new driver. Release 1.0.6
  had the host GPIOs in `esp_spi.h`; the driver now takes them from the
  [Device Tree](../porting.md).
- Keep host dmesg and ESP serial logs open; use stable power.
- Do not interrupt transfer or flash write.

## After updating

Verify the firmware version and READY state, and confirm the expected WLAN,
HCI and RCP endpoints return. If the update fails, distinguish image opening,
transfer, flash writing, firmware boot and link reconstruction.

[Build, flash, and load](../getting-started/build-and-flash.md).
