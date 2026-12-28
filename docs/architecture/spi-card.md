# Card SPI transport

An ESP chip with an SDIO slave can also be used over the four wires of SPI: the SDIO specification defines this mode for every card. ESP-Hosted-Linux supports it for hosts without a free MMC/SDIO controller. The firmware is the one for [SDIO](sdio.md), without any change, and the chip switches to SPI when the host sends the first command.

It is available on ESP32, ESP32-C5, ESP32-C6 and ESP32-C61. Handshake and Data Ready are not needed. One extra wire, DAT1, is the interrupt of the card.

## When to use it

| Host | Transport |
|---|---|
| Has a free MMC/SDIO controller | [SDIO](sdio.md), which is the fastest |
| Has only SPI | [SPI](spi.md), or card SPI where Handshake and Data Ready cannot be connected or the board already has the SDIO wiring |
| Has quad SPI | [SPI-HD/QSPI](spi-hd.md) |

## Signals

| SPI host | Card | ESP32 | ESP32-C5 | ESP32-C6 | ESP32-C61 |
|---|---|---:|---:|---:|---:|
| SCLK | CLK | 14 | 9 | 19 | 26 |
| MOSI | CMD | 15 | 10 | 18 | 25 |
| MISO | DAT0 | 2 | 8 | 20 | 27 |
| CS, active low | DAT3 | 13 | 13 | 23 | 23 |
| Interrupt input, active low | DAT1 | 4 | 7 | 21 | 28 |
| Not connected | DAT2 | 12 | 14 | 22 | 22 |
| Reset output, active low | EN | EN | EN | EN | EN |

These are the SDIO pins, so the [pull-ups for SDIO](../getting-started/hardware-setup.md#sdio) are needed too, also on DAT2. The electrical notes there apply without a change.

The wires of SPI are the same as for full-duplex SPI on the default pins. DAT1 is not: on most boards for SPI it is not connected, or it is one of the other signals.

## Host requirements

- An SPI controller which sends and receives at the same time, in mode 0. The maximum length of a transfer must be 555 bytes or more.
- A chip select which the controller driver can keep active between two transfers. With `cs-gpios` this always works.
- A GPIO which can have a level interrupt, for DAT1. Without the interrupt the driver asks the card all the time, which costs speed and CPU time.
- `CONFIG_MMC` in the kernel.

## Device Tree

```dts
&spi0 {
    status = "okay";

    esp_card@0 {
        compatible = "espressif,esp32-spi-card";
        reg = <0>;
        spi-max-frequency = <20000000>;
        /* DAT1, IRQ_TYPE_LEVEL_LOW */
        interrupt-parent = <&gpio>;
        interrupts = <12 8>;
        /* EN of the chip */
        mmc-pwrseq = <&esp_card_pwrseq>;
        espressif,full-chip-reset;
    };
};
```

- `spi-max-frequency`: the clock of the bus. SDIO allows up to 50 MHz over SPI; start with 20 MHz.
- `interrupts`: the wire of DAT1, low while active, with a pull-up.
- `mmc-pwrseq` and `espressif,full-chip-reset`: the reset of the chip, as for [SDIO](../porting.md#sdio-platform-integration). They belong in this node because it is also the MMC host. Both are optional.
- `rx-sample-delay-ns`: for a clock above about 25 MHz, if the SPI controller supports it. The answer of the card arrives late then because of the time on the wires.

`host/overlays/esp32-spi-card.dts` is an example for a Raspberry Pi, and `host/overlays/README.md` has the commands to use it.

## Driver

Build it as for SDIO, with `make target=sdio`, or `target=hosted` for all transports. `esp32_sdio.ko` has the card SPI host if the kernel has `CONFIG_SPI`.

`host/spi/esp_spi.c` selects the protocol from the compatible string. `host/spi/esp_spi_card_host.c` registers an MMC host for the SPI device, and `host/spi/esp_spi_card.c` has the protocol. The MMC core then finds the card there, and the SDIO driver in `host/sdio/esp_sdio.c` runs on it with its own queues, credits and recovery. So everything in [SDIO](sdio.md) from the register interface on is also true here.

The kernel's own `mmc_spi` driver is for memory cards. It has no card interrupt, needs several SPI messages for each block, and ends a write in a way which the ESP slave does not expect.

Commands carry a CRC7 and data blocks a CRC16. The driver always checks them, so a damaged block is an error and not wrong data.

## Bring-up

1. Build the firmware for SDIO and load it as usual.
2. Load the driver and apply the Device Tree node. The kernel log has `mmc1: new SDIO card on SPI`, or `new high speed SDIO card on SPI` above 25 MHz.
3. If no card is found, check the pull-ups, CS and the reset of the chip first, then try `spi-max-frequency = <1000000>`.
4. `the card has no interrupt on SPI`, or a slow connection: check the wire of DAT1. `/proc/interrupts` has a line with the name of the SPI device which counts during traffic.
