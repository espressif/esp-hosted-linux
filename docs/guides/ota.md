# OTA firmware update

ESP-Hosted-Linux can send an ESP firmware image from Linux to ESP over the hosted command path.

Build the module for the selected transport, then load it with the `ota_file` parameter:

```sh
cd host
sudo insmod ./esp32_sdio.ko ota_file=/path/to/firmware.bin
```

Use `esp32_sdio.ko`, `esp32_spi.ko`, `esp32_spi_hd.ko` or `esp32_usb.ko` to match the firmware. OTA requires a working Hosted link and the expected ESP partition layout; it is not ROM download.

If the ESP-Hosted module is already loaded, unload it before reloading with `ota_file=`. After the hosted link initializes, the host reads the image and sends it to ESP. ESP writes the OTA image and restarts; the hosted link must come back after that restart.

## Before updating

- use an image built for the exact ESP target and expected partition layout
- keep host `dmesg` and ESP serial logs open
- use stable power during the update
- do not interrupt the transfer or ESP flash write

## After updating

Check the ESP firmware version/log after restart and confirm the configured Linux WLAN, HCI, and RCP endpoints return.

If the update fails, identify which stage failed: opening the image, sending data, writing ESP flash, booting the new image, or re-establishing the hosted link.

[Build, flash, and load](../getting-started/build-and-flash.md) covers generic host-module build and loading.
