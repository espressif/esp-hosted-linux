#!/usr/bin/env python3
"""Radio build profiles for ordinary flash firmware."""
import argparse
import pathlib

BT = {
    "esp32": ("BTDM_CTRL_HCI_MODE_VHCI", "BTDM_CTRL_HCI_MODE_UART_H4", "BTDM_CTRL_HCI_UART_FLOW_CTRL_EN"),
    "esp32c3": ("BT_CTRL_HCI_MODE_VHCI", "BT_CTRL_HCI_MODE_UART_H4", "ESP_HOSTED_BT_HCI_UART_FLOWCTRL"),
    "esp32s3": ("BT_CTRL_HCI_MODE_VHCI", "BT_CTRL_HCI_MODE_UART_H4", "ESP_HOSTED_BT_HCI_UART_FLOWCTRL"),
    "esp32s31": ("BT_CTRL_HCI_INTERFACE_USE_RAM", "BT_CTRL_HCI_INTERFACE_USE_UART", "BT_CTRL_HCI_UART_FLOWCTRL"),
}
for chip in ("esp32c2", "esp32c5", "esp32c6", "esp32c61"):
    BT[chip] = ("BT_LE_HCI_INTERFACE_USE_RAM", "BT_LE_HCI_INTERFACE_USE_UART", "BT_LE_HCI_UART_FLOWCTRL")
THREAD = ("esp32c5", "esp32c6", "esp32s31")
BUSES = {"spi": "ESP_SPI_HOST_INTERFACE", "spi_hd": "ESP_SPI_HD_HOST_INTERFACE",
         "sdio": "ESP_SDIO_HOST_INTERFACE", "usb": "ESP_USB_HOST_INTERFACE"}


def profiles(chip, bus):
    result = ["wifi-only"]
    if chip in BT:
        result += ["wifi-hosted-bt", "hosted-bt-only", "wifi-bt-2wire", "bt-uart-only"]
        # C2 deliberately has no board-independent four-wire default.
        result += ["wifi-bt-4wire"] if chip != "esp32c2" else ["invalid-bt-4wire"]
    if chip in THREAD:
        result += ["wifi-hosted-rcp", "hosted-rcp-only", "wifi-thread-uart",
                   "thread-uart-only", "wifi-hosted-radios", "wifi-separated-2wire",
                   "wifi-bt-uart-hosted-rcp", "wifi-hosted-bt-thread-uart",
                   "invalid-thread-pins", "invalid-shared-uart"]
        # C5 LP UART uses GPIO4, which is the default BT RTS on SPI/SPI-HD.
        if chip != "esp32c5" or bus == "sdio":
            result.append("wifi-separated-4wire")
    return result


def config(chip, bus, profile):
    if profile not in profiles(chip, bus):
        raise ValueError(f"unsupported profile: {chip}/{bus}/{profile}")
    wifi = profile.startswith("wifi") or profile.startswith("invalid")
    thread_uart = ("thread-uart" in profile or "separated" in profile
                   or profile in ("invalid-thread-pins", "invalid-shared-uart"))
    hosted_rcp = ("hosted-rcp" in profile or profile == "wifi-hosted-radios")
    bt_uart = ("bt-2wire" in profile or "bt-4wire" in profile
               or "bt-uart" in profile or "separated" in profile
               or profile == "invalid-shared-uart")
    hosted_bt = ("hosted-bt" in profile or profile == "wifi-hosted-radios")
    flow = "4wire" in profile
    def yn(value):
        return "y" if value else "n"
    options = {key: yn(name == bus) for name, key in BUSES.items()}
    options.update(ESP_HOSTED_WIFI_ENABLED=yn(wifi), BT_ENABLED=yn(bt_uart or hosted_bt),
                   OPENTHREAD_ENABLED=yn(thread_uart or hosted_rcp))
    if bt_uart or hosted_bt:
        vhci, uart, ctrl = BT[chip]
        options.update(BT_CONTROLLER_ONLY="y")
        options.update({vhci: yn(hosted_bt), uart: yn(bt_uart)})
        if bt_uart:
            options[ctrl] = yn(flow)
    if thread_uart or hosted_rcp:
        options.update(OPENTHREAD_RADIO="y", OPENTHREAD_RADIO_NATIVE="y",
                       OPENTHREAD_RCP_CUSTOM=yn(hosted_rcp),
                       OPENTHREAD_RCP_UART=yn(thread_uart),
                       OPENTHREAD_CONSOLE_ENABLE="n", OPENTHREAD_CLI="n",
                       OPENTHREAD_DIAG="n", OPENTHREAD_LOG_LEVEL_DYNAMIC="n",
                       OPENTHREAD_LOG_LEVEL_INFO="y", ESP_COEX_SW_COEXIST_ENABLE="y")
    if profile == "invalid-thread-pins":
        options.update(ESP_THREAD_RCP_UART_TX_PIN="4", ESP_THREAD_RCP_UART_RX_PIN="4")
    if profile == "invalid-shared-uart":
        options.update(ESP_THREAD_RCP_UART_PORT="1")
    return options, hosted_rcp, thread_uart


def read_config(path):
    result = {}
    for line in pathlib.Path(path).read_text().splitlines():
        if line.startswith("CONFIG_") and "=" in line:
            key, value = line.split("=", 1)
            result[key[7:]] = value
    return result


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("command", choices=("list", "write", "verify"))
    parser.add_argument("chip")
    parser.add_argument("bus", choices=BUSES)
    parser.add_argument("profile", nargs="?")
    parser.add_argument("sdkconfig", nargs="?")
    args = parser.parse_args()
    if args.command == "list":
        print("\n".join(profiles(args.chip, args.bus)))
        return
    options, hosted_rcp, thread_uart = config(args.chip, args.bus, args.profile)
    if args.command == "write":
        for key, value in options.items():
            print(f"# CONFIG_{key} is not set" if value == "n" else f"CONFIG_{key}={value}")
        return
    actual = read_config(args.sdkconfig)
    # Assert route selections after Kconfig resolution, not merely the inputs.
    required = {key: value for key, value in options.items()
                if key in BUSES.values() or key in ("ESP_HOSTED_WIFI_ENABLED",
                   "BT_ENABLED", "OPENTHREAD_ENABLED", "OPENTHREAD_RADIO",
                   "OPENTHREAD_RCP_CUSTOM", "OPENTHREAD_RCP_UART")
                   or key.startswith("ESP_THREAD_RCP_UART_")
                   or (args.chip in BT and key in BT[args.chip])}
    required.update(ESP_HOSTED_RCP="y" if hosted_rcp else "n",
                    ESP_HOSTED_RCP_OPENTHREAD="y" if hosted_rcp else "n",
                    ESP_THREAD_RCP_UART="y" if thread_uart else "n")
    for key, value in required.items():
        if actual.get(key, "n") != value:
            raise SystemExit(f"resolved CONFIG_{key}={actual.get(key, 'n')}, expected {value}")
    print("Resolved radio routes verified")


if __name__ == "__main__":
    main()
