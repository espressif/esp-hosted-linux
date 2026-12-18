# Porting to another Linux host

ESP-Hosted-Linux is designed to integrate with Linux platforms that provide the selected transport controller, Device Tree/pinctrl support, and kernel build environment.

## Porting checklist

1. Pick the transport and confirm Linux supports the controller. Follow [Hardware setup](getting-started/hardware-setup.md) for ESP-side pins, EN/reset, boot straps and electrical requirements.
2. For SPI, create an `espressif,esp32-spi` Device Tree node defining the required `handshake-gpios` and `data-ready-gpios`; connect `reset-gpios` to ESP EN/reset. For SPI-HD/QSPI, use the [SPI-HD Device Tree binding](#spi-hd-qspi-device-tree-binding).
3. For SDIO, configure the MMC controller in Device Tree; configure platform power-sequence reset (`mmc-pwrseq`) to control ESP EN.
4. For USB, connect native USB OTG to the host controller. The runtime driver uses USB enumeration; route EN and additional GPIOs as specified in Hardware setup.
5. Build the module against the target kernel tree.
6. Check basic bus operation and enumeration before debugging Wi-Fi.
7. For clock-configurable buses, start at a conservative clock rate.
8. Confirm the ESP boot/capability exchange.
9. Raise performance settings only after transfers are stable.

## Power and wiring

Use a stable power supply. Marginal host or ESP power often looks like random transport failure.

Provide the required sidebands and populate pull-ups according to the [SPI](getting-started/hardware-setup.md#spi-pull-ups) or [QSPI](getting-started/hardware-setup.md#qspi-pull-ups) table for the selected target. For USB, follow the target USB routing and VBUS requirements.

For SDIO, follow CMD/DAT pull-up requirements for the ESP target. Avoid long jumper wires; use a controlled interconnect for high-speed operation.

[Hardware setup](getting-started/hardware-setup.md) shows the required signal sets and ESP-side pin assignments.

## Device tree and pinctrl

ESP-Hosted kernel drivers do not use a host `resetpin=` module argument. SPI and SPI-HD GPIO mappings belong in Device Tree, and SDIO pin/reset sequencing belongs in the platform MMC/pinctrl description. USB uses normal USB enumeration and does not need an ESP-Hosted Device Tree node.

### SPI Device Tree binding

The SPI driver binds to a device tree node with `compatible = "espressif,esp32-spi"` located under the host SPI controller node.

Required and optional properties:

- `compatible`: Must be `"espressif,esp32-spi"`.
- `reg`: The chip-select index on the SPI bus.
- `spi-max-frequency`: The maximum bus clock rate in Hz (capped at 60 MHz by protocol). The host runs at the lowest of this board ceiling, the controller limit and the firmware-advertised clock (or a lower `clockspeed=` request).
- `spi-cpol`: Present to select SPI mode 2 (CPOL=1, CPHA=0).
- `reset-gpios`: GPIO descriptor connected to ESP EN (active-low). Recommended for board-level reset and recovery; optional for runtime operation with matching firmware.
- `handshake-gpios` (required): Interrupt-capable input GPIO descriptor for ESP Handshake (active-high).
- `data-ready-gpios` (required): Interrupt-capable input GPIO descriptor for ESP Data Ready (active-high).

If `reset-gpios` is omitted, matching firmware must support the acknowledged SPI `CMD_HOST_REBOOT` fallback. The host sends that command at the boot-safe clock and treats reboot as accepted only after the matching checksummed ACK transaction completes.

Example Device Tree snippet:

```dts
&spi1 {
    status = "okay";
    #address-cells = <1>;
    #size-cells = <0>;

    esp32_spi: esp32-spi@0 {
        compatible = "espressif,esp32-spi";
        reg = <0>;
        spi-max-frequency = <30000000>;
        spi-cpol;
        pinctrl-names = "default";
        pinctrl-0 = <&esp_spi_pins>;
        reset-gpios = <&pio 1 10 GPIO_ACTIVE_LOW>;
        handshake-gpios = <&pio 1 11 GPIO_ACTIVE_HIGH>;
        data-ready-gpios = <&pio 1 12 GPIO_ACTIVE_HIGH>;
    };
};
```

Ensure the pin controller (pinctrl) configures the SCLK, MOSI, MISO, and CS lines appropriately, and that `spidev` or another driver does not claim the same chip select.

### SPI-HD / QSPI Device Tree binding

Use a controller driver supporting the required command, address, dummy and data phases. Configure the SPI bus pins for quad operation and connect the active-high Data Ready interrupt and active-low EN/reset. The default firmware SPI-HD mode is 3; Handshake is not used by SPI-HD. Route it on new boards that may also use full-duplex SPI, with the same Data Ready GPIO in both modes.

```dts
&spi0 {
    status = "okay";

    #address-cells = <1>;
    #size-cells = <0>;

    esp_spi_hd: esp-spi-hd@0 {
        compatible = "espressif,esp32-spi-hd";
        reg = <0>;
        spi-max-frequency = <20000000>;
        spi-rx-bus-width = <4>;
        spi-tx-bus-width = <4>;
        spi-cpol;
        spi-cpha;
        reset-gpios = <&gpio 6 GPIO_ACTIVE_LOW>;
        data-ready-gpios = <&gpio 12 GPIO_ACTIVE_HIGH>;
    };
};
```

The GPIO numbers and maximum frequency are examples; use the actual board wiring and controller limits. Configure the host pinctrl and ensure no other driver owns the chip select. See [SPI-HD/QSPI transport](architecture/spi-hd.md) and [Raspberry Pi 5 setup](rpi5-spi-hd-qio.md).

### SDIO platform integration

SDIO always supports the generation-ACKed in-band reboot path after enumeration.
A board may additionally opt into full-chip MMC reset recovery when its
power-sequence provider really toggles ESP EN/reset. In that case the MMC host
must carry the explicit `espressif,full-chip-reset` marker; an arbitrary
`mmc-pwrseq` is not assumed to create a new firmware incarnation.

Map CLK, CMD, and DAT0-DAT3 to an MMC/SDIO controller in the platform Device Tree:

- Add `non-removable` for hardwired modules.
- Add `cap-sd-highspeed` if supported.
- If the board wants host-controlled ESP EN for enumeration and recovery, attach an `mmc-pwrseq-simple` node to the MMC controller and mark that controller as a full-chip reset provider:

```dts
wifi_pwrseq: wifi-pwrseq {
    compatible = "mmc-pwrseq-simple";
    reset-gpios = <&gpio 6 GPIO_ACTIVE_LOW>;
    post-power-on-delay-ms = <50>;
};

&mmc1 {
    status = "okay";
    non-removable;
    bus-width = <4>;
    mmc-pwrseq = <&wifi_pwrseq>;
    espressif,full-chip-reset;
};
```

### USB integration

The USB transport uses standard Linux USB subsystem enumeration. When ESP32-S3 or ESP32-S31 is connected to any standard USB host port, Linux detects device `303a:4002` and the `esp32_usb` driver binds directly. No ESP-Hosted Device Tree node is needed for USB runtime. Provide the EN and additional GPIO connections in Hardware setup.

### Bluetooth HCI UART

If Bluetooth uses UART, configure TX/RX and optional CTS/RTS pinctrl. Remove any serial console using that UART. Linux and ESP must use the same baud rate and flow-control mode.

### OpenThread RCP UART

ESP32-S31 can use a dedicated UART for OpenThread RCP instead of the hosted transport. Configure TX/RX pinctrl for the selected `CONFIG_ESP_THREAD_RCP_UART_TX_PIN`/`RX_PIN`, keep hardware flow control disabled, and do not share the UART with Bluetooth HCI. The default RCP UART port is UART2 at 460800 baud.

## Build for another kernel

`host/Makefile` accepts `ARCH`, `CROSS_COMPILE`, and `KERNEL`.

Example for arm64:

```sh
make -C host target=sdio \
  ARCH=arm64 \
  CROSS_COMPILE=/opt/toolchain/bin/aarch64-linux-gnu- \
  KERNEL=/path/to/kernel/build
```

Set `target` to `sdio`, `spi` or `usb`.

The kernel build directory must be prepared for external modules and match the module ABI used on the target. [Supported hardware](reference/supported-hardware.md#kernel-compatibility) lists the source-compatibility range.

## ESP firmware settings

Choose the ESP transport under **Example Configuration → Transport layer**.

SPI and SPI-HD/QSPI use the default GPIO assignments shown in menuconfig and [Hardware setup](getting-started/hardware-setup.md). Select custom GPIOs only if required by the board wiring. Match the configured SPI mode on the host. In `CPHA=1` modes (1 and 3), firmware enables the MISO pull-down `CONFIG_ESP_SPI_MISO_PULLDOWN` by default; disable it only if the board biases MISO externally.

SDIO appears only on targets with SDIO-slave support. Its bus pins are fixed. Configure host wakeup only when required for suspend/resume. The optional firmware-ready GPIO is not required by the standard Linux SDIO driver.

USB appears on ESP32-S3 and ESP32-S31 and configures TinyUSB vendor bulk endpoints, buffer sizes, and in-band control.

Wi-Fi is independent of the hosted secondary-radio selector. If the firmware includes hosted Bluetooth or OpenThread RCP, use the Linux module parameter `radio_service=bt`, `154`, or `bt+154` as required. Check `radio_service_active` before debugging HCI or RCP registration.

Keep firmware settings and physical wiring in sync.

## SPI bring-up

Before raising clock speed:

- if a host reset GPIO is present, confirm that it resets ESP; otherwise confirm the acknowledged SPI reboot fallback is supported
- make sure Linux can claim the intended SPI bus and CS
- check Handshake and Data Ready interrupts
- confirm both sides use the same SPI mode (default mode 2; if selecting another mode `0`–`3`, match firmware `CONFIG_ESP_SPI_MODE` with Linux Device Tree `spi-cpol`/`spi-cpha`: Mode 0 = CPOL0/CPHA0, Mode 1 = CPOL0/CPHA1, Mode 2 = CPOL1/CPHA0, Mode 3 = CPOL1/CPHA1)
- start at a low clock
- use short wiring
- repeat boot and data transfers until they are clean

The host uses the 1 MHz boot-safe clock for the initial/recovery exchange, then switches to the firmware-advertised operating clock. Compatible firmware without the optional clock TLV falls back to the configured initial rate or the historical 10 MHz default.

## SPI-HD/QSPI bring-up

Confirm the SPI-HD node binds, Data Ready interrupts arrive, and the controller advertises the required quad capabilities. Check that both ends use the same SPI mode (default 3) and that CS stays asserted through each required transfer phase. Start at a conservative clock and verify the boot exchange before raising it.

## SDIO bring-up

Check enumeration first:

```sh
ls /sys/bus/sdio/devices
```

Then inspect `dmesg` for probe, interrupt, or CMD53 errors.

If no SDIO function appears, check power, pinmux, pull-ups, the MMC controller's non-removable/card-detection configuration and wiring before changing ESP-Hosted command code. Do not confuse MMC card detection with the optional ESP firmware-ready GPIO.

[SDIO transport](architecture/sdio.md) describes the counters and register interface.

## USB bring-up

Check enumeration first:

```sh
lsusb -d 303a:4002
```

Then verify that the host loaded `esp32_usb` and bound interface 0:

```sh
lsmod | grep esp32_usb
```

Inspect `dmesg` for bulk endpoint discovery and boot event reception. If the device does not enumerate, check the USB cable, host USB controller port power, and firmware USB PHY configuration.

[USB transport](architecture/usb.md) describes endpoints, stream framing, and reset recovery.

## Performance tuning

Once transport is stable:

- for clock-configurable buses, raise the clock in steps
- watch for errors or retries
- test traffic in both directions
- test reset/reload cycles
- test suspend/resume if your product needs it
- record host, controller, kernel, and clock settings when comparing performance

## Porting notes

Keep board-specific hardware details out of common protocol code where possible. Device tree, normal kernel APIs, and platform resources are easier to maintain than growing target-specific `#ifdef` blocks. Protocol behavior should remain shared unless wire behavior actually differs.
