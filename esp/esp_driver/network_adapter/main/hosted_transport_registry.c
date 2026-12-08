// SPDX-License-Identifier: Apache-2.0
/*
 * Common Hosted transport entry points. The existing Kconfig choice selects
 * exactly one compiled backend. No provisioning or live bus switching.
 */
#include "sdkconfig.h"
#include <stdbool.h>
#include <stdatomic.h>
#include "freertos/FreeRTOS.h"
#include "interface.h"
#include "hosted_transport_backend.h"

typedef struct {
    transport_layer type;
    const char *name;
    uint32_t wlan_cap;
    uint32_t bt_cap;
    uint32_t ext_cap;
    interface_context_t *(*insert)(int (*callback)(uint8_t));
    int (*remove)(void);
    esp_err_t (*boot_event)(uint32_t cap, uint32_t ext_cap);
    /* Same value the backend advertises in its BOOT RX_BUF_SIZE TLV. */
    uint32_t (*rx_buf_size)(void);
    bool can_remove_initialized;
} hosted_transport_driver_t;

#if (CONFIG_ESP_SPI_HOST_INTERFACE + CONFIG_ESP_SPI_HD_HOST_INTERFACE + \
     CONFIG_ESP_SDIO_HOST_INTERFACE + CONFIG_ESP_USB_HOST_INTERFACE) != 1
#error "Exactly one Hosted transport must be configured"
#endif

static const hosted_transport_driver_t driver = {
#if CONFIG_ESP_SPI_HOST_INTERFACE
    .type = SPI,
    .name = "SPI",
    .wlan_cap = ESP_WLAN_SPI_SUPPORT,
    .bt_cap = ESP_BT_SPI_SUPPORT,
    .ext_cap = ESP_EXT_CAP_TRANSPORT_SPI,
    .insert = hosted_spi_insert,
    .remove = hosted_spi_remove,
    .boot_event = hosted_spi_boot_event,
    .rx_buf_size = hosted_spi_rx_buf_size,
#elif CONFIG_ESP_SPI_HD_HOST_INTERFACE
    .type = SPI_HD,
    .name = "SPI half-duplex/QIO",
    .wlan_cap = ESP_WLAN_SPI_SUPPORT,
    .bt_cap = ESP_BT_SPI_SUPPORT,
    .ext_cap = ESP_EXT_CAP_TRANSPORT_SPI,
    .insert = hosted_spi_hd_insert,
    .remove = hosted_spi_hd_remove,
    .boot_event = hosted_spi_hd_boot_event,
    .rx_buf_size = hosted_spi_hd_rx_buf_size,
    .can_remove_initialized = true,
#elif CONFIG_ESP_SDIO_HOST_INTERFACE
    .type = SDIO,
    .name = "SDIO",
    .wlan_cap = ESP_WLAN_SDIO_SUPPORT,
    .bt_cap = ESP_BT_SDIO_SUPPORT,
    .ext_cap = ESP_EXT_CAP_TRANSPORT_SDIO,
    .insert = hosted_sdio_insert,
    .remove = hosted_sdio_remove,
    .boot_event = hosted_sdio_boot_event,
    .rx_buf_size = hosted_sdio_rx_buf_size,
#elif CONFIG_ESP_USB_HOST_INTERFACE
    .type = USB,
    .name = "USB",
    .wlan_cap = ESP_WLAN_USB_SUPPORT,
    .bt_cap = ESP_BT_USB_SUPPORT,
    .ext_cap = ESP_EXT_CAP_TRANSPORT_USB,
    .insert = hosted_usb_insert,
    .remove = hosted_usb_remove,
    .boot_event = hosted_usb_boot_event,
    .rx_buf_size = hosted_usb_rx_buf_size,
    .can_remove_initialized = true,
#endif
};

typedef enum {
    TRANSPORT_UNSELECTED,
    TRANSPORT_SELECTED,
    TRANSPORT_REGISTERED,
    TRANSPORT_INITIALIZING,
    TRANSPORT_READY,
    TRANSPORT_FAILED,
    TRANSPORT_REMOVING,
    TRANSPORT_REMOVED,
} transport_state_t;

/* Mutations are boot-task owned. The state is also read by transport tasks
 * (e.g. USB BOOT replay), so publish it atomically after initialization. */
static atomic_int state = TRANSPORT_UNSELECTED;
static interface_context_t *context;
static interface_handle_t *handle;

/* Selected and not yet failed or removed: the transport can still come up. */
static bool transport_usable(int current)
{
    return current >= TRANSPORT_SELECTED && current <= TRANSPORT_READY;
}

transport_layer interface_selected_transport(void)
{
    return atomic_load(&state) == TRANSPORT_UNSELECTED ?
        HOSTED_TRANSPORT_UNSELECTED : driver.type;
}

const char *interface_transport_name(void)
{
    return interface_selected_transport() == HOSTED_TRANSPORT_UNSELECTED ?
        "none" : driver.name;
}

esp_err_t interface_select_transport(transport_layer type)
{
    int current = atomic_load(&state);

    if (current != TRANSPORT_UNSELECTED) {
        if (type != driver.type || !transport_usable(current))
            return ESP_ERR_INVALID_STATE;
        return ESP_OK;
    }
    if (type != driver.type)
        return ESP_ERR_NOT_SUPPORTED;
    atomic_store(&state, TRANSPORT_SELECTED);
    return ESP_OK;
}

esp_err_t interface_select_default_transport(void)
{
    return interface_select_transport(driver.type);
}

interface_context_t *interface_insert_driver_for_transport(
    transport_layer type, int (*callback)(uint8_t val))
{
    if (!callback || interface_select_transport(type) != ESP_OK ||
        atomic_load(&state) != TRANSPORT_SELECTED)
        return NULL;

    context = driver.insert(callback);
    if (!context || !context->if_ops || !context->if_ops->init) {
        if (context)
            driver.remove();
        context = NULL;
        atomic_store(&state, TRANSPORT_FAILED);
        return NULL;
    }

    atomic_store(&state, TRANSPORT_REGISTERED);
    return context;
}

interface_context_t *interface_insert_driver(int (*callback)(uint8_t val))
{
    return interface_insert_driver_for_transport(driver.type, callback);
}

interface_handle_t *interface_initialize_driver(void)
{
    if (atomic_load(&state) != TRANSPORT_REGISTERED)
        return NULL;

    atomic_store(&state, TRANSPORT_INITIALIZING);
    handle = context->if_ops->init();
    if (!handle) {
        /* Backend owns its init-failure unwind. Do not invoke its active
         * deinit path or retry an incomplete peripheral initialization. */
        atomic_store(&state, TRANSPORT_FAILED);
        return NULL;
    }

    atomic_store(&state, TRANSPORT_READY);
    return handle;
}

int interface_remove_driver(void)
{
    int current = atomic_load(&state);
    int ret;

    if (current == TRANSPORT_UNSELECTED || current == TRANSPORT_SELECTED ||
        current == TRANSPORT_REMOVED)
        return ESP_OK;
    if (current == TRANSPORT_INITIALIZING || current == TRANSPORT_REMOVING)
        return ESP_ERR_INVALID_STATE;

    /* SPI FD cannot safely tear down active DMA; SDIO's existing deinit is
     * not a complete peripheral uninstall. Preserve those lifecycle limits. */
    if (current == TRANSPORT_READY && !driver.can_remove_initialized)
        return ESP_ERR_NOT_SUPPORTED;
    if (current == TRANSPORT_FAILED && !context)
        return ESP_OK;

    /* The registry owns deinit of an initialized transport; backend remove
     * only releases its registration. After a failed init the backend has
     * already unwound, so nothing beyond the registration is touched. */
    atomic_store(&state, TRANSPORT_REMOVING);
    if (current == TRANSPORT_READY)
        context->if_ops->deinit(handle);
    ret = driver.remove();
    if (ret) {
        atomic_store(&state, TRANSPORT_FAILED);
        return ret;
    }

    context = NULL;
    handle = NULL;
    atomic_store(&state, TRANSPORT_REMOVED);
    return ESP_OK;
}

esp_err_t send_bootup_event_to_host(uint32_t cap, uint32_t ext_cap)
{
    if (atomic_load(&state) != TRANSPORT_READY)
        return ESP_ERR_INVALID_STATE;
    return driver.boot_event(cap, ext_cap);
}

uint32_t interface_transport_wlan_capability(void)
{
    return transport_usable(atomic_load(&state)) ? driver.wlan_cap : 0;
}

uint32_t interface_transport_bt_capability(void)
{
    return transport_usable(atomic_load(&state)) ? driver.bt_cap : 0;
}

uint32_t interface_transport_ext_capability(void)
{
    return transport_usable(atomic_load(&state)) ? driver.ext_cap : 0;
}

uint32_t esp_hosted_transport_rx_buf_size(void)
{
    return atomic_load(&state) == TRANSPORT_READY ? driver.rx_buf_size() : 0;
}
