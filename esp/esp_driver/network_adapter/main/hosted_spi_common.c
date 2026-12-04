// SPDX-License-Identifier: Apache-2.0
#include "sdkconfig.h"
#include "hosted_spi_common.h"

esp_err_t esp_hosted_spi_queues_create(QueueHandle_t *queues, UBaseType_t depth)
{
    for (unsigned int q = 0; q < MAX_PRIORITY_QUEUES; ++q) {
        queues[q] = xQueueCreate(depth, sizeof(interface_buffer_handle_t));
        if (!queues[q]) {
            esp_hosted_spi_queues_destroy(queues);
            return ESP_ERR_NO_MEM;
        }
    }
    return ESP_OK;
}

BaseType_t esp_hosted_spi_queue_receive(QueueHandle_t *queues,
                                        interface_buffer_handle_t *frame)
{
    /* Queue indices are ordered HIGH, MID, LOW. Never block on one
     * priority after an empty-queue observation. */
    for (unsigned int q = 0; q < MAX_PRIORITY_QUEUES; ++q) {
        if (xQueueReceive(queues[q], frame, 0) == pdTRUE)
            return pdTRUE;
    }
    return pdFALSE;
}

void esp_hosted_spi_queues_destroy(QueueHandle_t *queues)
{
    interface_buffer_handle_t frame;

    for (unsigned int q = 0; q < MAX_PRIORITY_QUEUES; ++q) {
        if (!queues[q])
            continue;
        while (xQueueReceive(queues[q], &frame, 0) == pdTRUE) {
            if (frame.free_buf_handle && frame.priv_buffer_handle)
                frame.free_buf_handle(frame.priv_buffer_handle);
        }
        vQueueDelete(queues[q]);
        queues[q] = NULL;
    }
}
