# Supported hardware

Choose an ESP target and the transport that connects it to the Linux host. The host platform must provide the selected bus plus the required GPIO, pinctrl, and kernel integration.

## ESP targets

| ESP target | Wi-Fi (SoC capability) | Hosted transport | Bluetooth | Hosted IEEE 802.15.4 / Thread |
|---|---|---|---|---|
| ESP32 | 2.4 GHz, 802.11b/g/n | SDIO, SPI | BR/EDR + BLE | — |
| ESP32-S2 | 2.4 GHz, 802.11b/g/n | SPI, SPI-HD/QSPI | — | — |
| ESP32-S3 | 2.4 GHz, 802.11b/g/n | SPI, SPI-HD/QSPI, USB | BLE | — |
| ESP32-S31 | 2.4 GHz, 802.11b/g/n/ax | SPI, SPI-HD/QSPI, USB | BR/EDR + BLE | Hosted IEEE 802.15.4 Spinel RCP; included in S31 defaults |
| ESP32-C2 | 2.4 GHz, 802.11b/g/n | SPI, SPI-HD/QSPI | BLE | — |
| ESP32-C3 | 2.4 GHz, 802.11b/g/n | SPI, SPI-HD/QSPI | BLE | — |
| ESP32-C5 | 2.4 / 5 GHz, 802.11a/b/g/n/ac/ax | SDIO, SPI, SPI-HD/QSPI | BLE | SoC has 802.15.4; Hosted RCP not qualified |
| ESP32-C6 | 2.4 GHz, 802.11b/g/n/ax | SDIO, SPI, SPI-HD/QSPI | BLE | Hosted IEEE 802.15.4 Spinel RCP; firmware opt-in |
| ESP32-C61 | 2.4 GHz, 802.11b/g/n/ax | SDIO, SPI, SPI-HD/QSPI | BLE | — |

The Wi-Fi column describes silicon capabilities, not qualification of every PHY mode or channel width by the host driver. See the [ESP32-S31 datasheet](https://documentation.espressif.com/esp32-s31_datasheet_en.pdf) and [ESP32-C5 datasheet](https://documentation.espressif.com/esp32-c5_datasheet_en.pdf) for radio capabilities.

The selected Hosted transport carries Wi-Fi data and control. When firmware advertises runtime secondary-radio control, hosted Bluetooth and IEEE 802.15.4 are selected with `radio_service`:

| Value | Secondary services |
|---|---|
| `none` | none |
| `bt` | Bluetooth HCI |
| `154` | IEEE 802.15.4 RCP |
| `bt+154` | Bluetooth HCI and IEEE 802.15.4 RCP |

Wi-Fi is not part of this mask.

## Choose a transport

| Transport | Bus signals | Runtime sidebands | Host requirements |
|---|---|---|---|
| SDIO | CLK, CMD, DAT0–DAT3 | None; optional wakeup and firmware-ready | MMC/SDIO controller and required pull-ups |
| SPI | CS, CLK, MOSI, MISO | Handshake, Data Ready | SPI controller and GPIO interrupts |
| SPI-HD/QSPI | CS, CLK, D0–D3 | Data Ready | SPI controller and driver supporting the required half-duplex and quad phases |
| Card SPI | CS, CLK, MOSI, MISO | DAT1 as interrupt | SPI controller, and the pull-ups for SDIO |
| USB | D+, D− | None | USB host controller |

Use [Hardware setup](../getting-started/hardware-setup.md) for ESP GPIO assignments, EN/reset, additional GPIOs and electrical requirements. Route the additional GPIOs on new hardware for future requirements.

SPI-HD/QSPI is available on targets with SPI Slave-HD v2; controller and target qualification varies. The original ESP32 does not support this peripheral. [Card SPI](../architecture/spi-card.md) is available on every target with SDIO and uses the SDIO firmware. USB runtime is available on ESP32-S3 (Full-Speed) and ESP32-S31 (High-Speed).

## Wi-Fi

Wi-Fi is exposed as a normal Linux `wlanX` interface using `cfg80211`/`nl80211`. Station mode uses standard Linux tools such as `wpa_supplicant`; AP mode uses `hostapd` and requires the host module to be built with AP support.

ESP32-C5 is the only target in this table with both 2.4 GHz and 5 GHz Wi-Fi. The other listed targets use 2.4 GHz.

See [Wi-Fi station](../guides/wifi-station.md) and [Wi-Fi access point](../guides/wifi-access-point.md).

## Bluetooth

On Bluetooth-capable targets, HCI can share the selected Hosted transport. Supported setups can instead use HCI over UART.

ESP32 and ESP32-S31 expose BR/EDR + BLE dual-mode HCI. The other Bluetooth-capable targets in the table expose BLE HCI.

Hosted HCI is activated with `radio_service=bt` or `radio_service=bt+154`. UART HCI is a separate physical interface and is outside the hosted radio-service selector.

See [Bluetooth](../guides/bluetooth.md) and [Hardware setup](../getting-started/hardware-setup.md#bluetooth-hci-over-uart).

## IEEE 802.15.4 RCP (Thread and Zigbee)

ESP-Hosted-Linux exposes the ESP IEEE 802.15.4 radio through a Spinel/HDLC byte stream at `/dev/esp_rcp0`. The firmware uses the ESP-IDF OpenThread RCP backend. Compatible Thread and Zigbee Radio Spinel host stacks can use this interface.

Current physical qualification in this repository covers OpenThread:

| Target | Transport | Qualification |
|---|---|---|
| ESP32-C6 | SPI | OpenThread Spinel + real Thread RF |
| ESP32-C6 | SDIO | OpenThread Spinel + real Thread RF |
| ESP32-S31 | USB | OpenThread Spinel + real Thread RF |

ESP32-S31 includes the RCP support in its default firmware configuration; the service is still activated at runtime with `radio_service=154` or `bt+154`. ESP32-C6 requires the RCP/OpenThread firmware options to be enabled explicitly.

Zigbee uses the same Radio Spinel RCP model, but this repository does not bundle or HIL-qualify a Linux Zigbee userspace stack.

See [IEEE 802.15.4 RCP (Thread and Zigbee)](../guides/thread-rcp.md).

## Host requirements

A Linux host needs:

- a controller and Linux driver for the selected transport
- for SPI, Device Tree support describing the `espressif,esp32-spi` node with reset, Handshake, and Data Ready GPIOs
- for SPI-HD/QSPI, a compatible controller and an `espressif,esp32-spi-hd` node with Data Ready and EN/reset GPIOs
- for SDIO, an MMC/SDIO controller with appropriate pinctrl and `mmc-pwrseq` when using host-controlled EN reset
- kernel headers or a prepared kernel tree matching the running kernel

[Porting](../porting.md) covers integration with another Linux platform.

## Power management

Host sleep and ESP wakeup are currently supported on the SDIO path. The Linux platform needs a wake-capable GPIO and suspend/resume integration in addition to the normal SDIO wiring.

See [Host sleep](../guides/host-sleep.md).

## Kernel compatibility

Host-driver source compatibility currently covers Linux 4.9 through 7.4. Kernel version alone does not guarantee platform support; the selected bus controller, GPIO/pinctrl integration, and required kernel subsystems must also be available.
