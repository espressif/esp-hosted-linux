// SPDX-License-Identifier: GPL-2.0-only
/*
 * An MMC host for a card on SPI, see esp_spi_card.c. The MMC core finds the card here,
 * and the SDIO driver runs on it without knowing about SPI, with its queues and its
 * recovery.
 *
 * The kernel has mmc_spi for memory cards. It has no card interrupt and no reset
 * line, needs several messages per block, and ends a write like that of a memory
 * card.
 */
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/kernel.h>
#include <linux/mmc/card.h>
#include <linux/mmc/core.h>
#include <linux/mmc/host.h>
#include <linux/mmc/mmc.h>
#include <linux/mmc/sdio.h>
#include <linux/spi/spi.h>
#include <linux/version.h>

#include "esp_spi_card.h"
#include "esp_spi_controller.h"

struct esp_card_host {
	struct esp_spi_card card;
	struct mmc_host *mmc;
	int irq;
	/* The core wants it, the card answers, and so it is on. */
	bool irq_wanted, card_works, irq_on;
	spinlock_t irq_lock;
	/* The functions which have been switched on, and a card which was silent */
	u8 functions;
	bool restarted;
	unsigned char power_mode;
};

/* A card may have an interrupt only while it is selected, unless this is on. */
static void card_free_running_interrupt(struct esp_card_host *host)
{
	struct mmc_command cmd = {
		.opcode = SD_IO_RW_DIRECT,
		.arg = SDIO_CCCR_IF << 9,
		.flags = MMC_RSP_SPI_R5,
	};

	esp_spi_card_command(&host->card, &cmd);
	if (cmd.error || !(cmd.resp[0] >> 8 & SDIO_BUS_SCSI)) {
		dev_warn(&host->card.spi->dev, "the card has no interrupt on SPI\n");
		return;
	}
	cmd.arg |= BIT(31) | (cmd.resp[0] >> 8 & 0xff) | SDIO_BUS_ECSI;
	esp_spi_card_command(&host->card, &cmd);
}

static u32 card_register(const struct mmc_command *cmd)
{
	return cmd->arg >> 9 & 0x1ffff;
}

/* A card always answers, so it has restarted if it did not, or if its functions are off. */
static int card_present(struct esp_card_host *host)
{
	struct mmc_command read = {
		.opcode = SD_IO_RW_DIRECT,
		.arg = SDIO_CCCR_IOEx << 9,
		.flags = MMC_RSP_SPI_R5,
	};

	if (host->restarted)
		return -ENOMEDIUM;
	esp_spi_card_command(&host->card, &read);
	if (read.error)
		return read.error;
	return (read.resp[0] >> 8 & 0xff) == host->functions ? 0 : -ENOMEDIUM;
}

/* A chip which restarts can hold the line active for a long time. */
static void card_update_irq(struct esp_card_host *host)
{
	bool on = host->irq_wanted && host->card_works;

	if (host->irq <= 0 || host->irq_on == on)
		return;
	host->irq_on = on;
	if (on)
		enable_irq(host->irq);
	else
		disable_irq_nosync(host->irq);
}

static void esp_card_request(struct mmc_host *mmc, struct mmc_request *mrq)
{
	struct esp_card_host *host = mmc_priv(mmc);
	struct spi_controller *controller = esp_spi_controller(host->card.spi);
	struct mmc_command *cmd = mrq->cmd;
	bool write = cmd->opcode == SD_IO_RW_DIRECT && cmd->arg & BIT(31);
	unsigned long flags;

	spi_bus_lock(controller);
	/* This is how the core sees if a card is still there: old ones with a command which
	 * SPI does not have, and new ones with a read of the first register. */
	if (cmd->opcode == MMC_SELECT_CARD) {
		cmd->resp[0] = 0;
		cmd->error = card_present(host);
	} else {
		esp_spi_card_command(&host->card, cmd);
		if (!cmd->error && cmd->opcode == SD_IO_RW_DIRECT && !cmd->arg)
			cmd->error = card_present(host);
	}
	if (cmd->error == -ETIMEDOUT)
		host->restarted = true;
	if (cmd->opcode == MMC_GO_IDLE_STATE) {
		host->functions = 0;
		host->restarted = false;
	}
	if (write && !cmd->error && card_register(cmd) == SDIO_CCCR_IOEx)
		host->functions = cmd->arg;
	if (write && !cmd->error && card_register(cmd) == SDIO_CCCR_IENx &&
	    host->irq > 0 && cmd->arg & 1)
		card_free_running_interrupt(host);
	spi_bus_unlock(controller);

	spin_lock_irqsave(&host->irq_lock, flags);
	host->card_works = !cmd->error && !(cmd->data && cmd->data->error);
	card_update_irq(host);
	spin_unlock_irqrestore(&host->irq_lock, flags);
	mmc_request_done(mmc, mrq);
}

/* Some controllers cannot go as slowly as the core starts, and refuse it. */
static u32 esp_card_clock(const struct spi_device *spi, u32 hz)
{
	return max(min(hz, spi->max_speed_hz), esp_spi_controller(spi)->min_speed_hz);
}

static void esp_card_set_ios(struct mmc_host *mmc, struct mmc_ios *ios)
{
	struct esp_card_host *host = mmc_priv(mmc);

	if (ios->clock)
		host->card.hz = esp_card_clock(host->card.spi, ios->clock);
	if (ios->power_mode == MMC_POWER_ON && host->power_mode != MMC_POWER_ON) {
		spi_bus_lock(esp_spi_controller(host->card.spi));
		if (esp_spi_card_power_on(&host->card))
			dev_warn(&host->card.spi->dev, "no clocks before the first command\n");
		spi_bus_unlock(esp_spi_controller(host->card.spi));
	}
	host->power_mode = ios->power_mode;
}

static irqreturn_t esp_card_interrupt(int irq, void *context)
{
	struct esp_card_host *host = context;

	/* The core switches it off here, and on again when the card is served. */
	mmc_signal_sdio_irq(host->mmc);
	return IRQ_HANDLED;
}

static void esp_card_enable_irq(struct mmc_host *mmc, int on)
{
	struct esp_card_host *host = mmc_priv(mmc);
	unsigned long flags;

	spin_lock_irqsave(&host->irq_lock, flags);
	host->irq_wanted = on;
	card_update_irq(host);
	spin_unlock_irqrestore(&host->irq_lock, flags);
}

static const struct mmc_host_ops esp_card_ops = {
	.request = esp_card_request,
	.set_ios = esp_card_set_ios,
	.enable_sdio_irq = esp_card_enable_irq,
};

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 3, 0)
static void card_free_mmc(void *mmc)
{
	mmc_free_host(mmc);
}
#endif

/* The MMC host is freed with the device. Since Linux 7.4 there is no other kind. */
static struct mmc_host *card_alloc_mmc(struct device *dev, int extra)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 3, 0)
	return devm_mmc_alloc_host(dev, extra);
#else
	struct mmc_host *mmc = mmc_alloc_host(extra, dev);

	if (mmc && devm_add_action_or_reset(dev, card_free_mmc, mmc))
		return NULL;
	return mmc;
#endif
}

int esp_spi_card_probe(struct spi_device *spi)
{
	struct esp_card_host *host;
	struct mmc_host *mmc;
	unsigned int blocks = esp_spi_card_max_blocks(spi);
	int ret;

	ret = esp_spi_check_controller(spi, true);
	if (ret)
		return ret;
	if (!blocks) {
		dev_err(&spi->dev, "this SPI controller sends too little at once\n");
		return -EOPNOTSUPP;
	}
	mmc = card_alloc_mmc(&spi->dev, sizeof(*host));
	if (!mmc)
		return -ENOMEM;
	host = mmc_priv(mmc);
	host->mmc = mmc;
	host->irq = spi->irq;
	spin_lock_init(&host->irq_lock);
	ret = esp_spi_card_init(&host->card, spi);
	if (ret)
		return ret;
	mmc->ops = &esp_card_ops;
	mmc->f_min = esp_card_clock(spi, 400000);
	mmc->f_max = spi->max_speed_hz;
	mmc->ocr_avail = MMC_VDD_32_33 | MMC_VDD_33_34;
	mmc->max_blk_size = ESP_SPI_CARD_BLOCK_BYTES;
	mmc->max_blk_count = blocks;
	mmc->max_req_size = mmc->max_blk_count * ESP_SPI_CARD_BLOCK_BYTES;
	mmc->max_seg_size = mmc->max_req_size;
	mmc->max_segs = mmc->max_blk_count;
	/* The power sequence, and what else the Device Tree has for the MMC core */
	ret = mmc_of_parse(mmc);
	if (ret)
		goto free_card;
	mmc->caps |= MMC_CAP_SPI;
	mmc->caps &= ~(MMC_CAP_4_BIT_DATA | MMC_CAP_8_BIT_DATA | MMC_CAP_SDIO_IRQ);
	/* A chip which restarts by itself is a new card, and nothing tells us about it. */
	if (!(mmc->caps & MMC_CAP_NONREMOVABLE))
		mmc->caps |= MMC_CAP_NEEDS_POLL;
	/* Without it the core stays at 25 MHz */
	if (spi->max_speed_hz > 25000000)
		mmc->caps |= MMC_CAP_SD_HIGHSPEED;
	mmc->caps2 |= MMC_CAP2_NO_SD | MMC_CAP2_NO_MMC;
	spi_set_drvdata(spi, host);
	if (host->irq > 0) {
		irq_set_status_flags(host->irq, IRQ_NOAUTOEN);
		ret = devm_request_irq(&spi->dev, host->irq, esp_card_interrupt,
				       IRQF_TRIGGER_LOW, dev_name(&spi->dev), host);
		irq_clear_status_flags(host->irq, IRQ_NOAUTOEN);
		if (ret) {
			dev_err(&spi->dev, "no level interrupt on the wire of DAT1: %d\n", ret);
			goto free_card;
		}
		mmc->caps |= MMC_CAP_SDIO_IRQ;
	}
	ret = mmc_add_host(mmc);
	if (ret)
		goto free_irq;
	return 0;

free_irq:
	if (host->irq > 0)
		devm_free_irq(&spi->dev, host->irq, host);
free_card:
	esp_spi_card_exit(&host->card);
	return ret;
}

void esp_spi_card_remove(struct spi_device *spi)
{
	struct esp_card_host *host = spi_get_drvdata(spi);

	mmc_remove_host(host->mmc);
	if (host->irq > 0)
		devm_free_irq(&spi->dev, host->irq, host);
	esp_spi_card_exit(&host->card);
}
