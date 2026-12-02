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

## Before updating

- Use an image for the exact ESP target and expected partition layout.
- Ensure host and firmware releases match, including after OTA; plan any host
  driver upgrade with the firmware upgrade.
- Keep host dmesg and ESP serial logs open; use stable power.
- Do not interrupt transfer or flash write.

## After updating

Verify the firmware version and READY state, and confirm the expected WLAN,
HCI and RCP endpoints return. If the update fails, distinguish image opening,
transfer, flash writing, firmware boot and link reconstruction.

[Build, flash, and load](../getting-started/build-and-flash.md).
