// SPDX-License-Identifier: GPL-2.0-only
/* One module, independent physical buses and adapter-qualified dispatch. */
#include <linux/module.h>
#include <linux/moduleparam.h>
#include "esp_if.h"
#include "esp_api.h"
#include "esp_transport_backend.h"
#include "esp_utils.h"

/*
 * clockspeed= remains the shared default. A mixed-transport deployment can
 * override the initial clock of one bus without changing the others; zero
 * means "use clockspeed=". USB has no host-selected clock.
 */
#ifdef ESP_BUILD_SPI
static unsigned int spi_clockspeed;
module_param(spi_clockspeed, uint, 0444);
MODULE_PARM_DESC(spi_clockspeed, "Full-duplex SPI initial clock in MHz (0: use clockspeed)");
#endif
#ifdef ESP_BUILD_SDIO
static unsigned int sdio_clockspeed;
module_param(sdio_clockspeed, uint, 0444);
MODULE_PARM_DESC(sdio_clockspeed, "SDIO clock in MHz (0: use clockspeed)");
#endif
#ifdef ESP_BUILD_SPI_HD
static unsigned int spi_hd_clockspeed;
module_param(spi_hd_clockspeed, uint, 0444);
MODULE_PARM_DESC(spi_hd_clockspeed, "SPI-HD/QSPI initial clock in MHz (0: use clockspeed)");
#endif

/* Registration order is independent of the per-device wire protocol. */
struct esp_transport_driver {
	int (*init)(u32 speed);
	void (*exit)(void);
	const unsigned int *speed_override;
};

static const struct esp_transport_driver transport_drivers[] = {
#ifdef ESP_BUILD_SPI
	{ esp_spi_init_interface_layer, esp_spi_deinit_interface_layer, NULL },
#endif
#ifdef ESP_BUILD_SDIO
	{ esp_sdio_init_interface_layer, esp_sdio_deinit_interface_layer, &sdio_clockspeed },
#endif
#ifdef ESP_BUILD_USB
	{ esp_usb_init_interface_layer, esp_usb_deinit_interface_layer, NULL },
#endif
};

int esp_init_interface_layer(u32 speed)
{
	unsigned int i;
	int ret;

#ifdef ESP_BUILD_SPI
	esp_spi_duplex_set_default_clock(spi_clockspeed ? spi_clockspeed : speed);
	esp_spi_hd_set_default_clock(spi_hd_clockspeed ? spi_hd_clockspeed : speed);
#endif
	for (i = 0; i < ARRAY_SIZE(transport_drivers); i++) {
		const unsigned int *override = transport_drivers[i].speed_override;

		ret = transport_drivers[i].init(override && *override ?
						*override : speed);
		if (ret)
			goto fail;
	}
	return 0;
fail:
	esp_stop_binding_admission();
	esp_mark_all_adapters_unloading();
	while (i)
		transport_drivers[--i].exit();
	return ret;
}

void esp_deinit_interface_layer(void)
{
	unsigned int i = ARRAY_SIZE(transport_drivers);

	while (i)
		transport_drivers[--i].exit();
}

/*
 * These are low-rate configuration/recovery controls, never the packet data
 * path. Pin the owning adapter's physical binding until the backend returns.
 *
 * A context snapshot by itself is insufficient: USB remove can otherwise
 * free that context before a queued firmware-reset control uses it.
 * Physical removal marks TRANSPORT_REMOVING before draining callbacks; the
 * final unbind takes this rwsem's write side before releasing the adapter.
 *
 * Lock-order invariant: binding_sem -> backend; no backend may enter a
 * binding-allocator/free path while executing one of these callbacks.
 */
struct esp_transport_guard {
	void *context;
	const struct esp_if_ops *ops;
};

static bool esp_transport_acquire(struct esp_adapter *adapter,
				  struct esp_transport_guard *guard, bool shutdown)
{
	if (!adapter)
		return false;
	down_read(&adapter->binding_sem);
	if (!READ_ONCE(adapter->binding_active) ||
	    test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags) ||
	    (test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags) &&
	     (!shutdown || !test_bit(ESP_ALLOW_DEINIT, &adapter->state_flags)))) {
		up_read(&adapter->binding_sem);
		return false;
	}
	guard->context = smp_load_acquire(&adapter->if_context);
	guard->ops = READ_ONCE(adapter->if_ops);
	if (!guard->context || !guard->ops) {
		up_read(&adapter->binding_sem);
		return false;
	}
	return true;
}

static void esp_transport_release(struct esp_adapter *adapter)
{
	up_read(&adapter->binding_sem);
}

int esp_validate_chipset(struct esp_adapter *adapter, u8 chipset)
{
	struct esp_transport_guard guard;
	int ret;

	if (!esp_transport_acquire(adapter, &guard, false))
		return -ENODEV;
	if (chipset >= 64 || !(guard.ops->chipset_mask & BIT_ULL(chipset))) {
		adapter->chipset = ESP_FIRMWARE_CHIP_UNRECOGNIZED;
		esp_adapter_err(adapter, "Chipset ID=%02x not supported over %s\n",
				chipset, guard.ops->name);
		ret = -ENODEV;
	} else {
		adapter->chipset = chipset;
		esp_adapter_info(adapter, "Chipset=%s ID=%02x detected over %s\n",
				 esp_chipname_from_id(chipset), chipset, guard.ops->name);
		ret = 0;
	}
	esp_transport_release(adapter);
	return ret;
}

int esp_adjust_transport_clock(struct esp_adapter *adapter, u8 mhz)
{
	struct esp_transport_guard guard;
	int ret;

	if (!esp_transport_acquire(adapter, &guard, false))
		return -ENODEV;
	ret = guard.ops->adjust_clock ?
		guard.ops->adjust_clock(adapter, mhz) : 0;
	esp_transport_release(adapter);
	return ret;
}

int esp_transport_shutdown(struct esp_adapter *adapter)
{
	struct esp_transport_guard guard;
	int ret;

	if (!esp_transport_acquire(adapter, &guard, true))
		return -ENODEV;
	ret = guard.ops->shutdown ? guard.ops->shutdown(guard.context) : 0;
	esp_transport_release(adapter);
	return ret;
}
