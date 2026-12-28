# Toolchain and kernel. Respect the caller's cross-build environment (or
# explicit make arguments) rather than silently forcing the host toolchain.
CROSS_COMPILE ?=
KERNEL ?= /lib/modules/$(shell uname -r)/build
ARCH ?= $(shell uname -m)

# Normalize ARCH
ifeq ($(ARCH), x86_64)
    ARCH := x86
endif
ifeq ($(ARCH), aarch64)
    ARCH := arm64
endif
ifneq ($(filter armv%,$(ARCH)),)
    ARCH := arm
endif

# Transport/module selection. "hosted" is the unified multi-adapter driver
# including full-duplex SPI, SPI-HD/QSPI, SDIO and USB.
target ?= sdio
ifneq ($(filter $(target),spi sdio usb hosted),$(target))
$(error Unsupported transport target=$(target); use spi/sdio/usb/hosted)
endif
ifeq ($(target),hosted)
    MODULE_NAME := esp_hosted
else
    MODULE_NAME := esp32_$(target)
endif

# Device Tree overlay compiler and generated Raspberry Pi SPI overlays.
DTC ?= dtc
SPI_DTBOS := spidev_disabler.dtbo overlays/esp32-spi.dtbo overlays/esp32-spi-rpi3b-plus.dtbo overlays/esp32-spi-hd-rpi5.dtbo overlays/esp32-spi-gpio.dtbo overlays/esp32-spi-card.dtbo
SDIO_DTBOS := overlays/esp32-sdio-pwrseq.dtbo

# AP/debug feature defines belong in ccflags-y so every supported kbuild
# version receives them consistently.
CONFIG_DEBUG_LOGS ?= y
# AP mode is opt-in: build with CONFIG_AP_SUPPORT=y (rpi_init.sh: ap_support).
ifeq ($(CONFIG_AP_SUPPORT), y)
    ccflags-y += -DCONFIG_AP_MODE
endif
ifeq ($(CONFIG_DEBUG_STATS), y)
    ccflags-y += -DESP_DEBUG_STATS
endif

# Source and include paths
PWD := $(shell pwd)
ccflags-y += -I$(src) -I$(src)/include -I$(src)/spi

# Interface-specific sources
ifneq ($(filter sdio hosted,$(target)),)
    ccflags-y += -DESP_BUILD_SDIO
    ccflags-y += -I$(src)/sdio
    module_objects += sdio/esp_sdio.o sdio/esp_sdio_api.o
    # The same card over the wires of SPI
    ifneq ($(CONFIG_SPI),)
        ccflags-y += -DESP_BUILD_SPI_CARD
        spi_objects += spi/esp_spi_card.o spi/esp_spi_card_host.o
    endif
endif

ifneq ($(filter spi hosted,$(target)),)
    ccflags-y += -DESP_BUILD_SPI
    spi_objects += spi/esp_spi_common.o spi/esp_spi_duplex.o spi/esp_spi_half_duplex.o
endif

ifneq ($(spi_objects),)
    module_objects += spi/esp_spi.o $(spi_objects)
endif

ifneq ($(filter usb hosted,$(target)),)
    ccflags-y += -DESP_BUILD_USB
    ccflags-y += -I$(src)/usb
    module_objects += usb/esp_usb.o
endif

# Common source files
module_objects += esp_transport.o esp_boot.o esp_ota.o esp_bt.o esp_rcp.o main.o esp_cmd.o esp_utils.o esp_cfg80211.o esp_stats.o esp_debugfs.o esp_log.o
CFLAGS_esp_log.o = -DDEBUG

# Module build rules
obj-m := $(MODULE_NAME).o
$(MODULE_NAME)-y := $(module_objects)

# Build targets
.DELETE_ON_ERROR:
.PHONY: all incremental clean check source-check spi-dtbo sdio-dtbo

# Preserve kbuild's object cache and .cmd dependency signatures on rebuilds.
# Run 'make clean' explicitly when changing kernel/toolchain or requiring a reset.
all:
	$(MAKE) ARCH=$(ARCH) CROSS_COMPILE=$(CROSS_COMPILE) -C $(KERNEL) M=$(PWD) modules

incremental: all

# Source-only check: does not build modules, start CI or modify kernel caches.
source-check:
	python3 scripts/multi-slave-source-check.py

spi-dtbo: $(SPI_DTBOS)

sdio-dtbo: $(SDIO_DTBOS)

spidev_disabler.dtbo: spidev_disabler.dts
	$(DTC) -@ -I dts -O dtb -o $@ $<

overlays/esp32-spi.dtbo: overlays/esp32-spi.dts
	$(DTC) -@ -I dts -O dtb -o $@ $<

overlays/esp32-spi-hd-rpi5.dtbo: overlays/esp32-spi-hd-rpi5.dts
	$(DTC) -@ -I dts -O dtb -o $@ $<

overlays/esp32-spi-rpi3b-plus.dtbo: overlays/esp32-spi-rpi3b-plus.dts
	$(DTC) -@ -I dts -O dtb -o $@ $<

overlays/esp32-spi-gpio.dtbo: overlays/esp32-spi-gpio.dts
	$(DTC) -@ -I dts -O dtb -o $@ $<

overlays/esp32-spi-card.dtbo: overlays/esp32-spi-card.dts
	$(DTC) -@ -I dts -O dtb -o $@ $<

overlays/esp32-sdio-pwrseq.dtbo: overlays/esp32-sdio-pwrseq.dts
	$(DTC) -@ -I dts -O dtb -o $@ $<

clean:
	rm -rf *.o */*.o *.ko *.mod.c *.symvers *.order .*.cmd .tmp_versions
	rm -f $(SPI_DTBOS) $(SDIO_DTBOS)
	$(MAKE) ARCH=$(ARCH) CROSS_COMPILE=$(CROSS_COMPILE) -C $(KERNEL) M=$(PWD) clean

check:
	$(MAKE) ARCH=$(ARCH) CROSS_COMPILE=$(CROSS_COMPILE) -C $(KERNEL) M=$(PWD) $(module_objects)
