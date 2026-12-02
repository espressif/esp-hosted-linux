# Multi-adapter operation

Build the unified driver with:

```sh
cd host
make target=hosted
sudo insmod ./esp_hosted.ko
```

The driver registers full-duplex SPI, SPI-HD/QSPI, SDIO and USB backends.
Standalone targets (`spi`, `spi_hd`, `sdio`, `usb`) remain available and
can also bind multiple physical devices. Configure each controller, bus node
and reset wiring using [Porting](../porting.md). Do not bind competing driver
modules to the same device. Devices sharing a reset or controller may share
a physical failure domain.

## Discover bindings

```sh
for d in /sys/bus/spi/devices/* /sys/bus/sdio/devices/* /sys/bus/usb/devices/*; do
    [ -r "$d/esp_hosted_instance" ] || continue
    printf '%s\n' "$d"
    for attr in instance transport bus_path firmware_version state capabilities; do
        printf '  %s: ' "$attr"
        cat "$d/esp_hosted_$attr"
    done
done
```

Select the actual physical sysfs path from this output. Instance numbers and
Linux WLAN/HCI/RCP numbering may change after unbind/reprobe. Use the physical
path and hardware identity, not discovery order. Resolve the WLAN's
`/sys/class/net/<ifname>/phy80211/device` symlink to identify its owner.

## Configure one device

In these examples `DEV` is a verified, ready binding, not a guessed path.
Run only the operation you intend.

```sh
cat "$DEV/esp_hosted_radio_service_status"
echo bt | sudo tee "$DEV/esp_hosted_radio_service"
cat "$DEV/esp_hosted_radio_service_active"

# Per-device log level (driver's numeric level).
echo 3 | sudo tee "$DEV/esp_hosted_log_level"

# Request the selected device's reset, if supported.
echo 1 | sudo tee "$DEV/esp_hosted_reset"
```

Radio service accepts `none`, `bt`, `154`, and `bt+154` subject to firmware
capabilities. Removing an active service may require firmware restart and
USB/SDIO re-enumeration. Rediscover the target after reset. Global insertion
defaults for radio/raw throughput apply to newly probed bindings; runtime
compatibility parameters reject ambiguous multi-device selection. The global
debugfs log level and version paths are retained; version requires one
unambiguous binding. Per-device OTA is described in [OTA](ota.md).

## Clock configuration

`clockspeed=` remains the shared startup default in MHz. Optional
`spi_clockspeed=`, `spi_hd_clockspeed=` and `sdio_clockspeed=` override it
for the corresponding backend; zero inherits the shared default. USB has
no host-selected clock. Use qualified board-specific values. These settings
are per transport, not per physical device; negotiated SPI clocks and Device
Tree/controller limits govern actual operation. Do not assume an override
is a permanent operating-frequency ceiling.

## Diagnostic throughput and unloading

`esp_hosted_raw_tp_mode` selects the diagnostic mode of a physical adapter.
See [Performance](../reference/performance.md) for directions and build
requirements. Stop normal workloads before diagnostic testing. Raw transport
measurements do not certify Wi-Fi throughput.

```sh
sudo rmmod esp_hosted
```

This retires all bindings of that module. Unbind a single physical device
through its Linux bus driver only after stopping its users. Do not remove
another driver's device or reset a shared electrical domain unknowingly.

See [architecture](../architecture/multi-slave-mixed-transport-design.md)
for lifecycle and ownership details.
