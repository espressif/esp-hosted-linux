#include <linux/types.h>
#include <linux/printk.h>

#include "utils.h"
#include "esp.h"

static const char *get_kern_log_level(int level)
{
	const char *kern_level;

	switch (level) {
	case ESP_ERR:
		kern_level = KERN_ERR;
		break;
	case ESP_WARNING:
		kern_level = KERN_WARNING;
		break;
	case ESP_INFO:
		kern_level = KERN_INFO;
		break;
	case ESP_DEBUG:
		kern_level = KERN_DEBUG;
		break;
	case ESP_VERBOSE:
		kern_level = KERN_DEBUG;
		break;
	default:
		kern_level = KERN_DEBUG;
		break;
	}

	return kern_level;
}

void esp_logger(int level, const char *function, const char *fmt, ...)
{
	const char *kern_level;
	struct va_format vaf;
	va_list args;

	if (level > log_level)
		return;

	kern_level = get_kern_log_level(level);

	va_start(args, fmt);

	vaf.fmt = fmt;
	vaf.va = &args;

	printk("%s%s: %s: %pV", kern_level, KBUILD_MODNAME, function, &vaf);

	va_end(args);
}

/*
 * Adapter-qualified diagnostics never dereference a bus device pointer:
 * a stale diagnostic callback may outlive SPI/SDIO/USB physical unbind.
 * Caller must still own the logical adapter for the duration of this call.
 */
void esp_logger_adapter(const struct esp_adapter *adapter, int level,
			const char *function, const char *fmt, ...)
{
	int limit = READ_ONCE(log_level);
	struct va_format vaf;
	va_list args;
	int instance_id = -1;
	unsigned int transport_type = 0;
	unsigned int chipset = 0;
	int recovery_gen = 0;

	if (adapter) {
		int override = READ_ONCE(adapter->log_level_override);

		if (override >= ESP_ERR && override <= ESP_VERBOSE)
			limit = override;
		instance_id = READ_ONCE(adapter->instance_id);
		transport_type = READ_ONCE(adapter->if_type);
		chipset = READ_ONCE(adapter->chipset);
		recovery_gen = atomic_read(&adapter->fw_recovery_gen);
	}
	if (level > limit)
		return;

	va_start(args, fmt);
	vaf.fmt = fmt;
	vaf.va = &args;
	printk("%s%s: esp%d/transport=%u/chip=%u/gen=%d %s: %pV",
	       get_kern_log_level(level), KBUILD_MODNAME, instance_id,
	       transport_type, chipset, recovery_gen, function, &vaf);
	va_end(args);
}

void esp_hex_dump(const char *prefix_str, const void *buf, size_t len)
{
	print_hex_dump(KERN_INFO, prefix_str, DUMP_PREFIX_ADDRESS, 16, 1, buf, len, 1);
}

void esp_hex_dump_verbose(const char *prefix_str, const void *buf, size_t len)
{
	if (log_level >= ESP_VERBOSE)
		print_hex_dump(KERN_INFO, prefix_str, DUMP_PREFIX_ADDRESS, 16, 1, buf, len, 1);
}
