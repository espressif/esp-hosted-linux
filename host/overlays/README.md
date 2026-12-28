# ESP-Hosted SPI Device Tree example

The SPI host driver binds to a firmware-described SPI device instead of creating
`spi0.0` from hard-coded bus, chip-select, and GPIO numbers. The SPI node is
the production source of truth for:

- `compatible = "espressif,esp32-spi"`
- `spi-max-frequency`
- standard SPI mode properties `spi-cpol` / `spi-cpha` (the example is mode 2)
- `reset-gpios` (optional in the driver; present in this reference overlay)
- `handshake-gpios` (required)
- `data-ready-gpios` (required)

The Raspberry Pi reference wiring uses BCM GPIO6 for reset, GPIO22 for
Handshake (SPI FD only), and GPIO12 for Data Ready. Board-specific wiring
must be explicitly configured rather than inferred from the ESP target.
ESP-IDF SPI Slave expects standard active-low CS on the wire (idle high,
asserted low when the master clocks a transfer). ESP-Hosted firmware does not
invert CS in software, so these overlays do not request `spi-cs-high`. When an
overlay uses GPIO-backed CS, the `cs-gpios` entry carries the active-low
(inverted) GPIO flag. Linux may still use its internal `SPI_CS_HIGH`
representation for GPIO-backed CS handling, which is distinct from requesting
active-high CS in Device Tree. The
overlay requests input directions (with a pull-up on reset) as part of the
device pinctrl state. The driver acquires reset through the GPIO descriptor API
as an input and switches it to output only for the deliberate reset pulse after
all dependencies are available. The helper does not force GPIO directions from
userspace, so it cannot silently override another kernel driver's pin ownership.

## Raspberry Pi runtime setup

Prefer `./rpi_init.sh spi` for Raspberry Pi bring-up. The script builds the
requested transport first, unloads a currently loaded ESP-Hosted transport,
replaces only its runtime SPI overlays, loads the freshly built module, and
checks that `spi0.0` binds. It intentionally does not implement persistent
rollback/provenance tracking; it is a bring-up/test helper rather than a
deployment manager. Boot-time SDIO configuration is not removed dynamically:
the helper inspects the live Raspberry Pi SDIO pin group and ESP pwrseq reset
GPIO before enabling SPI. It refuses a real overlap with SPI0 or the selected
ESP control GPIOs, and fails closed when an active custom SDIO configuration
cannot be mapped safely.

For a manual runtime flow, disable SPI **binding** auto-probe during the
replacement window and preload the exact module before creating the ESP DT
child. Device creation still emits a modalias uevent even when
`drivers_autoprobe=0`, so preloading the wanted module is what prevents an
older installed `esp32_spi` from winning a udev/modprobe race:

```bash
set -e
dtc -@ -I dts -O dtb -o spidev_disabler.dtbo spidev_disabler.dts
dtc -@ -I dts -O dtb -o overlays/esp32-spi.dtbo overlays/esp32-spi.dts

old_autoprobe="$(cat /sys/bus/spi/drivers_autoprobe)"
restore_autoprobe()
{
    printf '%s\n' "$old_autoprobe" | sudo tee /sys/bus/spi/drivers_autoprobe >/dev/null
}
trap restore_autoprobe EXIT

printf '0\n' | sudo tee /sys/bus/spi/drivers_autoprobe >/dev/null
if [ -d /sys/module/esp32_spi ]; then
    sudo rmmod esp32_spi
fi
sudo insmod ./esp32_spi.ko

sudo dtoverlay -d . spidev_disabler
sudo dtoverlay -d overlays esp32-spi
grep esp32-spi /sys/bus/spi/devices/spi0.0/modalias
printf 'spi0.0\n' | sudo tee /sys/bus/spi/drivers_probe

restore_autoprobe
trap - EXIT
```

The Raspberry Pi SPI controller remains enabled. Only the conflicting default
`spidev0` child must be disabled in a **separate** overlay before the ESP node
is created. Combining both operations in one
runtime overlay can leave a stale SPI device holding chip-select 0 and fail
with `chipselect 0 already in use`.

Only runtime-applied overlays can be removed with `dtoverlay -r`. If the ESP
node is provided by `config.txt` or the base Device Tree, change that boot/base
description instead of expecting runtime GPIO overrides to replace it. For
normal bring-up, `rpi_init.sh spi` removes and reapplies its runtime
`esp32-spi` and `spidev_disabler` overlays using the GPIO/frequency values
supplied on the command line.

## Wiring overrides

The defaults are reset=BCM6, handshake=BCM22 and data-ready=BCM12, the same
Data Ready GPIO used by SPI-HD. Override them directly through the bring-up
helper when the board is wired differently. For example, the
ESP-RPI-Hosted-Interface C5/C6 mating boards wire Handshake to BCM5:

```bash
./rpi_init.sh spi resetgpio=6 handshakegpio=5 datareadygpio=12
```

The equivalent direct overlay command is:

```bash
sudo dtoverlay -d overlays esp32-spi \
    resetgpio=6 handshakegpio=5 datareadygpio=12 max_frequency=30000000
```

Boards wired with Data Ready on the previous default, BCM27, must explicitly pass
`datareadygpio=27`. For a boot-time overlay, specify the overrides in `config.txt`
and reboot; runtime helper arguments do not replace a board-owned Device Tree.
For example, `dtoverlay=esp32-spi-gpio,resetgpio=6,handshakegpio=5,datareadygpio=12`.

For the classic Raspberry Pi runtime overlay, `rpi_init.sh` accepts BCM GPIO
numbers 0..53 in canonical decimal (no leading zeros) but rejects GPIO7..GPIO11 because those pins are already consumed
by SPI0 chip-select/MISO/MOSI/SCLK. Reset, handshake, and data-ready must also
be three distinct GPIOs. The default SPI and SDIO mappings overlap (SDIO
GPIO22..27 versus SPI FD Handshake on BCM22, plus BCM6 when the default SDIO
pwrseq and SPI reset are both used). Alternate SDIO pin groups can coexist with
SPI when the live SDIO data pins, pwrseq reset GPIO, SPI0 GPIO7..11, and the
selected ESP control GPIOs are all disjoint. The helper checks that live set
before applying the SPI overlay.

GPIO polarity is part of each GPIO descriptor. The example uses active-low
reset and active-high handshake/data-ready; the driver selects the matching
physical IRQ edge from descriptor polarity. The example also declares
`spi-cpol`, so the SPI core supplies mode 2 (CPOL=1, CPHA=0) to the driver.

`spi-max-frequency` is the board/controller safety cap. SPI bootstrap runs at
the safe low rate; after a valid boot event the driver normally accepts the
firmware-advertised operating clock, bounded by Device Tree and the protocol
maximum. The legacy `clockspeed` module parameter remains an initial/fallback
host rate, not a steady-state ceiling. If compatible firmware omits the optional
clock TLV, the driver restores `clockspeed` when nonzero or the historical
10 MHz default instead of remaining at the 1 MHz bootstrap rate.

Unload `esp32_spi` before changing or removing a runtime overlay.

For compatibility with older Raspberry Pi helper invocations,
`rpi_init.sh spi resetpin=N` is accepted as an alias for `resetgpio=N`.
The kernel module itself no longer accepts `resetpin=`; SPI reset ownership is
described by `reset-gpios` in Device Tree.

For SDIO, `esp32-sdio-pwrseq.dtbo` describes a boot-time
`mmc-pwrseq-simple` that controls ESP EN and marks the MMC host with
`espressif,full-chip-reset`. The driver trusts MMC hardware reset as a firmware
reincarnation only when both the pwrseq and this explicit marker are present.
Because MMC pwrseq is acquired when the host is probed, install/apply this
overlay in the boot configuration and reboot; do not rely on a late runtime
overlay to retrofit reset ownership. Without the marker the driver safely uses
the generation-ACKed in-band reboot fallback.


## Porting note

This overlay targets Raspberry Pi `spi0`/CS0 and the classic Raspberry Pi
`brcm,*` GPIO/pinctrl overlay symbols. It is **not a generic RP1/Pi 5 pinctrl
example**. On Raspberry Pi 5/RP1, describe the same ESP properties with the
platform's current RP1/generic pinctrl binding (preferably in boot/base DT) and
verify reset direction electrically before enabling runtime reset control.

Other hosts should likewise describe the ESP node under their own SPI
controller and use their platform's native pinctrl binding rather than copying
the Raspberry Pi `brcm,*` pinctrl properties.


## Raspberry Pi 5 SPI-HD/QIO

Use `esp32-spi-hd-rpi5.dts` with `compatible = "espressif,esp32-spi-hd"`.
The RP1 controller needs quad support; build the controller modules with
`bash rpi5_spi_hd/build-rp1-quad-modules.sh --load`. The QSPI transport uses
D0–D3, CLK, CS and Data Ready; it does not use the full-duplex handshake line.

See [QSPI setup and tested profile](../../docs/rpi5-spi-hd-qio.md) for wiring,
firmware configuration, runtime setup and qualification scope.

## Card SPI

`esp32-spi-card.dts` is for a chip with the firmware for SDIO on the wires of
SPI, with `compatible = "espressif,esp32-spi-card"`. The driver is
`esp32_sdio.ko`. DAT1 of the chip goes to BCM GPIO12 and EN to GPIO6 unless the
overlay gets other numbers. `rpi_init.sh` does not know this setup:

```sh
cd host
make target=sdio
make spi-dtbo
sudo modprobe -a bluetooth cfg80211
sudo insmod ./esp32_sdio.ko
sudo dtoverlay -d . spidev_disabler
sudo dtoverlay -d overlays esp32-spi-card interruptgpio=12 resetgpio=6 max_frequency=20000000
```

Use `noreset` if EN is not connected, and `rx_sample_delay_ns` for a clock above
about 25 MHz on a Raspberry Pi 5. To stop, remove the overlay first and then the
module. See [Card SPI](../../docs/architecture/spi-card.md) for the wiring.

## Runtime SPI configuration

The overlays for SPI and SPI-HD use the unified `esp32_spi.ko` module. The compatible string selects the protocol. Override CPOL/CPHA using `runtime_cpol` and `runtime_cpha`; set `rx_sample_delay_ns` only when needed by the host controller and board. Existing SPI mode defaults are unchanged. Use `rpi_init.sh spi runtime_spi_mode=2` or `rpi_init.sh spi_hd runtime_spi_mode=3` as appropriate.

For GPIO SPI, build `esp32-spi-gpio.dtbo`, install it in the boot overlays directory and select it instead of conflicting SPI/SDIO overlays. This example uses BCM10/9/11/8 and defaults to firmware mode 2 and 1 MHz maximum. The board must own the pinmux and set the matching sideband GPIOs in boot DT. After reboot run `./rpi_init.sh spi spi_controller=gpio`. No live controller takeover or ROM provisioning is supported by this profile.
