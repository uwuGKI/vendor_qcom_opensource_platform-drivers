// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020-2021, The Linux Foundation. All rights reserved.
 */

#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/mailbox_controller.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>

#define RIMPS_CHANNELS 2
#define RIMPS_SEND_IRQ_OFFSET 0xc
#define RIMPS_SEND_IRQ_VAL BIT(28)
#define RIMPS_CLEAR_IRQ_OFFSET 0x308
#define RIMPS_STATUS_IRQ_OFFSET 0x30c
#define RIMPS_IRQ_VAL BIT(3)
#define RIMPS_CLOCK_DOMAIN_OFFSET 0x1000

struct qcom_rimps_channel {
	spinlock_t lock;
	bool active;
};

struct qcom_rimps_ipc {
	struct mbox_controller mbox;
	struct mbox_chan chans[RIMPS_CHANNELS];
	struct qcom_rimps_channel channels[RIMPS_CHANNELS];
	void __iomem *tx;
	void __iomem *rx;
	int irq;
};

static irqreturn_t qcom_rimps_rx_interrupt(int irq, void *private)
{
	struct qcom_rimps_ipc *rimps = private;
	irqreturn_t handled = IRQ_NONE;
	unsigned long flags;
	unsigned int i;

	for (i = 0; i < RIMPS_CHANNELS; i++) {
		struct qcom_rimps_channel *channel = &rimps->channels[i];
		void __iomem *base = rimps->rx + i * RIMPS_CLOCK_DOMAIN_OFFSET;

		if (!(readl(base + RIMPS_STATUS_IRQ_OFFSET) & RIMPS_IRQ_VAL))
			continue;
		writel(RIMPS_IRQ_VAL, base + RIMPS_CLEAR_IRQ_OFFSET);
		/* Drain the acknowledgement before delivering the shared-memory reply. */
		readl(base + RIMPS_CLEAR_IRQ_OFFSET);
		handled = IRQ_HANDLED;
		spin_lock_irqsave(&channel->lock, flags);
		if (channel->active)
			mbox_chan_received_data(&rimps->chans[i], NULL);
		spin_unlock_irqrestore(&channel->lock, flags);
	}
	return handled;
}

static int qcom_rimps_startup(struct mbox_chan *chan)
{
	struct qcom_rimps_channel *channel = chan->con_priv;
	unsigned long flags;

	spin_lock_irqsave(&channel->lock, flags);
	channel->active = true;
	spin_unlock_irqrestore(&channel->lock, flags);
	return 0;
}

static void qcom_rimps_shutdown(struct mbox_chan *chan)
{
	struct qcom_rimps_channel *channel = chan->con_priv;
	unsigned long flags;

	spin_lock_irqsave(&channel->lock, flags);
	channel->active = false;
	spin_unlock_irqrestore(&channel->lock, flags);
}

static int qcom_rimps_send_data(struct mbox_chan *chan, void *data)
{
	struct qcom_rimps_ipc *rimps =
		container_of(chan->mbox, struct qcom_rimps_ipc, mbox);

	writel(RIMPS_SEND_IRQ_VAL, rimps->tx + RIMPS_SEND_IRQ_OFFSET);
	return 0;
}

static struct mbox_chan *qcom_rimps_xlate(struct mbox_controller *mbox,
					const struct of_phandle_args *args)
{
	if (args->args_count != 1 || args->args[0] >= mbox->num_chans)
		return ERR_PTR(-EINVAL);
	return &mbox->chans[args->args[0]];
}

static const struct mbox_chan_ops rimps_mbox_ops = {
	.send_data = qcom_rimps_send_data,
	.startup = qcom_rimps_startup,
	.shutdown = qcom_rimps_shutdown,
};

static void qcom_rimps_stop_irq(void *private)
{
	struct qcom_rimps_ipc *rimps = private;

	disable_irq(rimps->irq);
}

static int qcom_rimps_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct qcom_rimps_ipc *rimps;
	struct resource *resource;
	unsigned int i;
	int ret;

	rimps = devm_kzalloc(dev, sizeof(*rimps), GFP_KERNEL);
	if (!rimps)
		return -ENOMEM;
	resource = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!resource || resource_size(resource) < RIMPS_SEND_IRQ_OFFSET + sizeof(u32))
		return -EINVAL;
	rimps->tx = devm_ioremap_resource(dev, resource);
	if (IS_ERR(rimps->tx))
		return PTR_ERR(rimps->tx);
	resource = platform_get_resource(pdev, IORESOURCE_MEM, 1);
	if (!resource || resource_size(resource) < RIMPS_CLOCK_DOMAIN_OFFSET +
						 RIMPS_STATUS_IRQ_OFFSET + sizeof(u32))
		return -EINVAL;
	/* The IRQ banks share the EPSS register resource with qcom-cpufreq-hw. */
	rimps->rx = devm_ioremap(dev, resource->start, resource_size(resource));
	if (!rimps->rx)
		return -ENOMEM;
	rimps->irq = platform_get_irq(pdev, 0);
	if (rimps->irq < 0)
		return rimps->irq;
	for (i = 0; i < RIMPS_CHANNELS; i++) {
		spin_lock_init(&rimps->channels[i].lock);
		rimps->chans[i].con_priv = &rimps->channels[i];
		writel(RIMPS_IRQ_VAL, rimps->rx + RIMPS_CLEAR_IRQ_OFFSET +
					 i * RIMPS_CLOCK_DOMAIN_OFFSET);
	}
	ret = devm_request_irq(dev, rimps->irq, qcom_rimps_rx_interrupt,
			      IRQF_TRIGGER_HIGH | IRQF_NO_SUSPEND | IRQF_NO_AUTOEN,
			      "qcom_rimps", rimps);
	if (ret)
		return ret;
	rimps->mbox.dev = dev;
	rimps->mbox.num_chans = RIMPS_CHANNELS;
	rimps->mbox.chans = rimps->chans;
	rimps->mbox.ops = &rimps_mbox_ops;
	rimps->mbox.of_xlate = qcom_rimps_xlate;
	ret = devm_mbox_controller_register(dev, &rimps->mbox);
	if (ret)
		return ret;
	enable_irq(rimps->irq);
	return devm_add_action_or_reset(dev, qcom_rimps_stop_irq, rimps);
}

static const struct of_device_id qcom_rimps_match[] = {
	{ .compatible = "qcom,rimps" },
	{}
};
MODULE_DEVICE_TABLE(of, qcom_rimps_match);

static struct platform_driver qcom_rimps_driver = {
	.probe = qcom_rimps_probe,
	.driver = {
		.name = "qcom_rimps",
		.of_match_table = qcom_rimps_match,
	},
};
module_platform_driver(qcom_rimps_driver);
MODULE_DESCRIPTION("QTI RIMPS mailbox controller");
MODULE_LICENSE("GPL v2");
