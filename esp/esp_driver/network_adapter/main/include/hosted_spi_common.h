// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "interface.h"

/* Queue operations are shared; the wire engine owns DMA descriptors and
 * the policy for waiting, waking and quiescing its callers. */
esp_err_t esp_hosted_spi_queues_create(QueueHandle_t *queues, UBaseType_t depth);
BaseType_t esp_hosted_spi_queue_receive(QueueHandle_t *queues,
                                        interface_buffer_handle_t *frame);
void esp_hosted_spi_queues_destroy(QueueHandle_t *queues);

/* Continuous DMA completions/queue operations can keep high-priority tasks
 * runnable indefinitely, especially on single-core targets. Block for one
 * tick at a safe ownership boundary rather than just yielding to peers.
 * Keep the deadline local to each worker and use wrap-safe tick subtraction.
 */
static inline void esp_hosted_spi_idle_window(TickType_t *last)
{
    TickType_t now = xTaskGetTickCount();

    if ((TickType_t)(now - *last) >= pdMS_TO_TICKS(100)) {
        vTaskDelay(1);
        *last = xTaskGetTickCount();
    }
}
