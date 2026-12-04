# SPI-HD / QSPI on Raspberry Pi 5

ESP-Hosted SPI-HD uses ESP SPI Slave-HD v2. Control transactions use a
single data line. Data transfers can use four bidirectional lines
(SIO0–SIO3). SPI-HD is separate from standard full-duplex SPI and does not use
Handshake. Route Handshake as well on new boards for full-duplex SPI.

## Hardware requirements

- ESP32-S2, ESP32-S3, ESP32-C2, ESP32-C3, ESP32-C5, ESP32-C6,
  ESP32-C61 or ESP32-S31 with SPI Slave-HD v2. The original ESP32 lacks
  this peripheral.
- Linux host with a quad-capable SPI controller and driver supporting
  command/address/data transfers and chip-select control.
- GPIO for Data Ready and ESP EN/reset; route the additional GPIOs for new boards.
- An additional interrupt-capable GPIO for Handshake if the board will also use full-duplex SPI.
- Common ground and compatible IO voltages.

Raspberry Pi 5 RP1 SPI0 is the reference host. Pi 4 and older onboard
SPI controllers lack quad support. Other hosts need compatible controller
drivers and pin configuration.

## Raspberry Pi 5 wiring

![Raspberry Pi 5 RP1 SPI0 to ESP SPI-HD/QSPI wiring for all supported targets](assets/rpi5-qspi-wiring.svg)

The Raspberry Pi pin assignments are the same for every supported ESP target. Connect each signal to the corresponding ESP GPIO in the target table below. BCM0/1 (physical pins 27/28) are also used for HAT identification; ensure no HAT EEPROM or other circuit drives these lines.

### Host pin configuration

| Signal | Raspberry Pi 5 (BCM GPIO, physical pin) |
|---|---|
| SCLK | BCM11, pin 23 |
| CS0 | BCM8, pin 24 |
| SIO0 / D0 | BCM10, pin 19 |
| SIO1 / D1 | BCM9, pin 21 |
| SIO2 / D2 | BCM1, pin 28 |
| SIO3 / D3 | BCM0, pin 27 |
| Data Ready (active high) | BCM12, pin 32 |
| Handshake (SPI only, active high) | BCM22, pin 15; not assigned by the QSPI overlay |
| EN (active-low reset) | BCM6, pin 31 |
| Ground | Pin 39 |

### Canonical ESP SPI/QSPI pin configuration

| ESP target | CS | SCLK | D0 | D1 | D2 | D3 | Data Ready | Handshake (SPI only) |
|---|---|---|---|---|---|---|---|---|
| ESP32-C2 | 10 | 6 | 7 | 2 | 5 | 4 | 1 | 3 |
| ESP32-C3 | 10 | 6 | 7 | 2 | 5 | 4 | 3 | 8 |
| ESP32-C5 | 13 | 9 | 10 | 8 | 7 | 14 | 24 | 23 |
| ESP32-C6 | 23 | 19 | 18 | 20 | 21 | 22 | 6 | 7 |
| ESP32-C61 | 23 | 26 | 25 | 27 | 28 | 22 | 5 | 6 |
| ESP32-S2 | 10 | 12 | 11 | 13 | 14 | 9 | 4 | 2 |
| ESP32-S3 | 10 | 12 | 11 | 13 | 14 | 9 | 4 | 2 |
| ESP32-S31 | 23 | 20 | 21 | 22 | 25 | 24 | 18 | 3 |

The shared pinout uses the same CS, clock, D0/MOSI, D1/MISO and Data Ready for both transports. Handshake is used only by full-duplex SPI; D2/D3 are used by SPI-HD quad transfers and can share SDIO data pins where applicable. Select the matching firmware and host configuration; select one transport at a time and reset before changing it. Keep unused host outputs high-impedance. The revised shared sidebands must be qualified on hardware before PCB release, especially C3 GPIO8 (a boot strap).

### Additional GPIO connections

Route EN, ground and the [additional target GPIOs](getting-started/hardware-setup.md#additional-gpio-connections) for new boards. Use the same physical net when a GPIO is already connected as a bus or sideband signal. Preserve the module's reset-time bias and prevent electrical contention. C2/C3 GPIO2/D1 needs a high reset-time bias; C2 GPIO1/Data Ready may pulse low at power-up. On C5, GPIO13/14 must not be used by USB Serial/JTAG.

### Pull-up configuration

| Signal | ESP32-C5/C6/C61 | ESP32-C2/C3 | ESP32-S2/S3/S31 |
|---|---|---|---|
| CS | 10 kΩ | 10 kΩ | 10 kΩ |
| D0 | 10 kΩ | DNP | DNP |
| D1 | 10 kΩ | 10 kΩ (GPIO2 strap) | DNP |
| D2 | 10 kΩ | DNP | DNP |
| D3 | 10 kΩ | DNP | DNP |
| SCLK | No pull-up | No pull-up | No pull-up |
| Handshake / Data Ready | No pull-up | No pull-up | No pull-up |

DNP means provide the footprint but leave it unpopulated. Connect populated resistors to the ESP bus IO supply. Account for existing host and module pull-ups, including bias on shared HAT identification lines. Raspberry Pi uses 3.3 V logic; follow the module voltage requirements, including the S31 reset-time IO domain, and provide level translation if needed. For the full board requirements, see [Hardware setup](getting-started/hardware-setup.md#spi-hd-qspi).

Use SPI mode 3 on both ends for SPI-HD. Keep wiring short. Handshake (BCM22) is unused by the QSPI overlay; configure it in the full-duplex SPI Device Tree when selecting that transport. For shared strap/sideband GPIOs (C3 GPIO8/GPIO3, C2 GPIO3), use the same host net for reset-time control and runtime input, or isolate the strap driver.

## Build ESP firmware

Set up ESP-IDF as described in
[Build, flash, and load](getting-started/build-and-flash.md).

```sh
cd esp/esp_driver/network_adapter
idf.py set-target ESP_TARGET
idf.py menuconfig
```

Replace `ESP_TARGET` with the selected ESP-IDF target, such as `esp32c3` or `esp32c6`. For S31, use `idf.py --preview set-target esp32s31`.

Select **Example Configuration → Transport layer → SPI half-duplex/QIO
interface (experimental)**. Check SPI mode 3 and keep the default pin assignment under **SPI
Half-duplex/QIO Configuration**. DMA append, TX batching and TX length
mirroring are enabled by default. Build the host and firmware from matching
sources: the versioned SPI-HD protocol does not support older experimental
firmware. No SPI-HD-specific module parameters are required.

Build and flash using the ESP board's programming port:

```sh
idf.py build
idf.py -p /dev/ttyUSB0 flash
```

Use the target and programming port for your board.

## Set up Raspberry Pi 5

RP1 SPI0 needs a Linux controller driver with quad-transfer support.
The helper uses an upstream enhanced SPI/DMA backport, a shared DMA
execution extension and an RP1 generic-message adapter. RP1 enhanced
messages support quad lanes; dual-lane operation is not advertised by this
controller integration. Build against the headers and matching source of
the running kernel before loading ESP-Hosted:

```sh
cd host
bash rpi5_spi_hd/build-rp1-quad-modules.sh --load
```

The helper uses the kernel source tree associated with the installed
headers when available. Otherwise, supply the matching kernel sources with
`SPI_DW_SOURCE_DIR=/path/to/linux` or select the matching revision of the
cached Raspberry Pi Linux repository using `SPI_DW_BASE_REF`. It checks
the kernel release, applies patches only when their full context matches
(or they are already present), and builds the modules against the selected
kernel headers. Kernel API or source changes may require a backport update;
a matching version number alone is not proof of compatibility. For an
intentional controller-source backport, set `SPI_DW_ALLOW_SOURCE_BACKPORT=1`
together with an explicit source directory or source revision. This does
not change the required target kernel build headers or module ABI. Do not
use this option as a substitute for reviewing controller and kernel API
compatibility.

This command replaces loaded SPI controller modules. Run it only when
other devices on the same SPI bus are idle.

Build and load the SPI-HD host driver:

```sh
./rpi_init.sh spi_hd resetgpio=6 datareadygpio=12 \
    max_frequency=20000000
```

For full-duplex SPI on the same wired board, select matching full-duplex SPI firmware (default mode 2) and start from a clean host boot without the SPI-HD overlay or driver. From `host/`, run:

```sh
./rpi_init.sh spi resetgpio=6 handshakegpio=22 datareadygpio=12 \
    max_frequency=20000000
```

Keep D2/D3 electrically inactive at the host during full-duplex SPI, while preserving their required reset-time bias. Reboot and select only the desired runtime overlay when changing transports.

`resetgpio`, `handshakegpio` and `datareadygpio` use Pi BCM numbering. The example sets a 20 MHz clock ceiling; start lower if needed, and raise the limit only after qualifying the target and board. The actual clock is subject to controller and firmware limits.
The SPI-HD Linux driver also supports Device Tree configurations without
`reset-gpios` when the ESP is already booted and publishing Slave Ready.
`data-ready-gpios` remains required. Without a reset GPIO, the driver can
perform normal transfers but **cannot reset or automatically recover an
unresponsive ESP**; arrange recovery externally if the board has no reset
connection. Omitting the GPIO is not a substitute for initial firmware boot.

ESP-Hosted describes command, address, dummy and data phases through the
generic Linux SPI API. Controller-specific QIO framing belongs in the host
SPI controller driver. Other hosts need compatible controller and Device Tree
configuration. The Linux SPI controller advertises independent TX-quad
and RX-quad capabilities. SPI-HD uses TX-only quad mode for enhanced H2E
writes with a single-line address. Enhanced E2H reads require **both**
TX-quad (the address phase) and RX-quad (the data phase); an RX-only quad
controller therefore uses the safe single-line read fallback. The driver
checks every transfer phase against the advertised Linux SPI capabilities
before submitting it. Controllers must support the required wire phases,
chip-select semantics and transfer sizes. The host and firmware negotiate
clock limits, RX descriptor capacity and host receive capacity. A controller
that can carry a full Hosted frame may use smaller aggregates automatically.
Control phases use 8-bit words. Aligned bulk quad payloads may use 32-bit
words when the controller advertises support; byte order is preserved.
Other payloads use 8-bit transfers. Every Hosted frame is zero-padded to a
four-byte wire boundary; the header length and checksum exclude padding.
The shared protocol header lives in host/include and is required when
building the firmware from source.

## Verify connection

Check module load, SPI probe and Wi-Fi interface:

```sh
lsmod | grep esp32_spi
dmesg | grep -i -E 'spi.hd|esp32'
iw dev
ip link
```

If the Wi-Fi interface is missing, check ESP UART log and host `dmesg`.
Verify GPIOs, SPI mode, Data Ready signal, quad support and SPI0 driver
ownership. See [Troubleshooting](troubleshooting.md).

The `spi_hd` argument to `rpi_init.sh` is a board-setup selection, not a build target. Both SPI engines use `make target=spi` and `esp32_spi.ko`.
