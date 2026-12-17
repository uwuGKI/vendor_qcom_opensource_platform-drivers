// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2014-2021, The Linux Foundation. All rights reserved.
 */
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/slab.h>
#include <linux/soc/qcom/smem_state.h>
#include <linux/suspend.h>

/* Firmware uses bit 12 independently of the DT state specifier's bit. */
#define AWAKE_BIT BIT(12)

struct smp2p_state {
	struct qcom_smem_state *state;
	struct wakeup_source *notify_ws;
	struct notifier_block nb;
	struct device *dev;
};

static int sleepstate_pm_notifier(struct notifier_block *nb,
				  unsigned long event, void *unused)
{
	struct smp2p_state *info = container_of(nb, struct smp2p_state, nb);
	int ret;

	switch (event) {
	case PM_SUSPEND_PREPARE:
		ret = qcom_smem_state_update_bits(info->state, AWAKE_BIT, 0);
		break;
	case PM_POST_SUSPEND:
		ret = qcom_smem_state_update_bits(info->state, AWAKE_BIT, AWAKE_BIT);
		break;
	default:
		return NOTIFY_DONE;
	}
	if (ret)
		dev_err(info->dev, "sleep state update failed: %d\n", ret);
	return notifier_from_errno(ret);
}

static irqreturn_t smp2p_sleepstate_handler(int irq, void *context)
{
	struct smp2p_state *info = context;

	__pm_wakeup_event(info->notify_ws, 200);
	return IRQ_HANDLED;
}

static void smp2p_sleepstate_remove_notifier(void *data)
{
	struct smp2p_state *info = data;
	int ret;

	unregister_pm_notifier(&info->nb);
	ret = qcom_smem_state_update_bits(info->state, AWAKE_BIT, AWAKE_BIT);
	if (ret)
		dev_warn(info->dev, "awake state restore failed: %d\n", ret);
}

static void smp2p_sleepstate_remove_wakeup_source(void *data)
{
	wakeup_source_unregister(data);
}

static int smp2p_sleepstate_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct smp2p_state *info;
	unsigned int bit;
	int irq, ret;

	info = devm_kzalloc(dev, sizeof(*info), GFP_KERNEL);
	if (!info)
		return -ENOMEM;
	info->dev = dev;
	info->state = devm_qcom_smem_state_get(dev, NULL, &bit);
	if (IS_ERR(info->state))
		return dev_err_probe(dev, PTR_ERR(info->state), "failed to get sleep state\n");
	irq = platform_get_irq_byname(pdev, "smp2p-sleepstate-in");
	if (irq < 0)
		return irq;
	info->notify_ws = wakeup_source_register(dev, "smp2p-sleepstate");
	if (!info->notify_ws)
		return -ENOMEM;
	ret = devm_add_action_or_reset(dev, smp2p_sleepstate_remove_wakeup_source,
				       info->notify_ws);
	if (ret)
		return ret;
	/* Devres releases the IRQ before releasing its wakeup source. */
	ret = devm_request_threaded_irq(dev, irq, NULL, smp2p_sleepstate_handler,
					IRQF_ONESHOT | IRQF_TRIGGER_RISING,
					"smp2p_sleepstate", info);
	if (ret)
		return ret;
	ret = qcom_smem_state_update_bits(info->state, AWAKE_BIT, AWAKE_BIT);
	if (ret)
		return ret;
	info->nb.notifier_call = sleepstate_pm_notifier;
	info->nb.priority = INT_MAX;
	ret = register_pm_notifier(&info->nb);
	if (ret)
		return ret;
	return devm_add_action_or_reset(dev, smp2p_sleepstate_remove_notifier, info);
}

static const struct of_device_id smp2p_slst_match_table[] = {
	{ .compatible = "qcom,smp2p-sleepstate" },
	{}
};
MODULE_DEVICE_TABLE(of, smp2p_slst_match_table);

static struct platform_driver smp2p_sleepstate_driver = {
	.probe = smp2p_sleepstate_probe,
	.driver = {
		.name = "smp2p_sleepstate",
		.of_match_table = smp2p_slst_match_table,
	},
};
module_platform_driver(smp2p_sleepstate_driver);

MODULE_DESCRIPTION("SMP2P SLEEP STATE");
MODULE_LICENSE("GPL v2");
