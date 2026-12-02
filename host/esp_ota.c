// SPDX-License-Identifier: GPL-2.0-only
#include <linux/fs.h>
#include <linux/slab.h>
#include "esp_api.h"
#include "esp_cmd.h"
#include "esp_kernel_port.h"

int esp_start_ota(struct esp_adapter *adapter, const char *path)
{
	struct file *file;
	ssize_t nread;
	int ret = 0;
	char *ota_chunk;

	if (!adapter || !path || !*path)
		return -EINVAL;
	if (test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags) ||
	    test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags))
		return -ESHUTDOWN;
	/* OTA commands currently use the station command channel. An RCP-only
	 * or partially reconstructed slave need not have a station interface;
	 * never forward NULL priv through cmd_process_ota_*(). */
	if (!READ_ONCE(adapter->priv[ESP_STA_NW_IF])) {
		esp_adapter_warn(adapter, "OTA rejected: station command channel unavailable on esp%d\n",
			 adapter->instance_id);
		return -ENODEV;
	}

	ota_chunk = kmalloc(OTA_CHUNK_SIZE, GFP_KERNEL);

	if (!ota_chunk) {
		esp_adapter_err(adapter, "Failed to allocate OTA transfer buffer\n");
		return -ENOMEM;
	}

	memset(ota_chunk, 0, OTA_CHUNK_SIZE);
	file = filp_open(path, O_RDONLY, 0);
	if (IS_ERR(file)) {
		esp_adapter_err(adapter, "Unable to open OTA image %s\n", path);
		kfree(ota_chunk);
		return -EINVAL;
	}

	set_bit(ESP_OTA_IN_PROGRESS, &adapter->state_flags);
	ret = cmd_process_ota_start(adapter->priv[ESP_STA_NW_IF]);
	if (ret) {
		esp_adapter_err(adapter, "OTA start failed: %d\n", ret);
		goto done;
	}
	esp_adapter_info(adapter, "OTA start completed, writing %s in %d-byte chunks\n",
		 path, OTA_CHUNK_SIZE);

	{
		int chunk = 0;
		size_t written = 0;

		while ((nread = esp_kernel_read(file, ota_chunk,
					     OTA_CHUNK_SIZE, &file->f_pos)) > 0) {
			chunk++;
			ret = cmd_process_ota_write(adapter->priv[ESP_STA_NW_IF], ota_chunk, nread);
			if (ret) {
				esp_adapter_err(adapter, "OTA write failed at chunk %d offset %zu nread=%zd\n",
					chunk, written, nread);
				goto done;
			}
			written += nread;
			if ((chunk % 50) == 0)
				esp_adapter_info(adapter, "OTA write progress: chunk %d bytes %zu\n",
					 chunk, written);
		}
		esp_adapter_info(adapter, "OTA file read done: chunks=%d bytes=%zu last_nread=%zd\n",
			 chunk, written, nread);
	}

	if (nread < 0) {
		esp_adapter_err(adapter, "Failed to read OTA image %s\n", path);
		ret = (int)nread;
		esp_ota_finish_or_recover(adapter->priv[ESP_STA_NW_IF], ret);
		goto done;
	}

	ret = cmd_process_ota_end(adapter->priv[ESP_STA_NW_IF]);
	if (ret)
		esp_adapter_err(adapter, "cmd_process_ota_end failed: %d\n", ret);

done:
	kfree(ota_chunk);
	filp_close(file, NULL);
	clear_bit(ESP_OTA_IN_PROGRESS, &adapter->state_flags);
	return ret;
}
