#include "utils.h"
#include "esp_api.h"
#include <linux/debugfs.h>
#include <linux/err.h>
#include <linux/module.h>
#include <linux/fs.h>
#include <linux/uaccess.h>

/* Preserve the historical global debugfs ABI. Per-device controls use sysfs. */
static struct dentry *debugfs_dir;

static ssize_t log_level_read(struct file *file, char __user *buf, size_t count, loff_t *ppos)
{
	char level_str[32];
	snprintf(level_str, sizeof(level_str), "%d\n", log_level);

	return simple_read_from_buffer(buf, count, ppos, level_str, strlen(level_str));
}

static ssize_t log_level_write(struct file *file, const char __user *buf,
			       size_t count, loff_t *ppos)
{
	char level_str[32];
	int level;
	int ret;

	if (!count || count >= sizeof(level_str) || *ppos)
		return -EINVAL;
	if (copy_from_user(level_str, buf, count))
		return -EFAULT;
	level_str[count] = '\0';

	ret = kstrtoint(level_str, 10, &level);
	if (ret)
		return ret;
	if (level < ESP_ERR || level > ESP_VERBOSE)
		return -ERANGE;

	WRITE_ONCE(log_level, level);
	*ppos += count;
	esp_info("Global log level updated to %d\n", level);
	return count;
}

static const struct file_operations log_level_ops = {
	.owner = THIS_MODULE,
	.read = log_level_read,
	.write = log_level_write,
};

static ssize_t compat_version_read(struct file *file, char __user *buf,
				   size_t count, loff_t *ppos)
{
	char version[ESP_VERSION_BUFFER_SIZE + 1] = { 0 };
	int ret;

	ret = esp_get_single_adapter_firmware_version(version, sizeof(version));
	if (ret)
		return ret;
	return simple_read_from_buffer(buf, count, ppos, version,
				       strnlen(version, sizeof(version)));
}

static const struct file_operations compat_version_ops = {
	.owner = THIS_MODULE,
	.read = compat_version_read,
	.llseek = default_llseek,
};


int debugfs_init(void)
{
	debugfs_dir = debugfs_create_dir("esp32", NULL);
	if (IS_ERR_OR_NULL(debugfs_dir)) {
		debugfs_dir = NULL;
		return -ENODEV;
	}
	if (IS_ERR_OR_NULL(debugfs_create_file("log_level", 0644, debugfs_dir,
					      NULL, &log_level_ops)) ||
	    IS_ERR_OR_NULL(debugfs_create_file("version", 0444, debugfs_dir,
					      NULL, &compat_version_ops))) {
		debugfs_exit();
		return -ENOMEM;
	}
	return 0;
}

void debugfs_exit(void)
{
	debugfs_remove_recursive(debugfs_dir);
	debugfs_dir = NULL;
}
