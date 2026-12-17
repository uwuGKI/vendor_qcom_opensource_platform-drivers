// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2018-2021 The Linux Foundation. All rights reserved.
 * Copyright (c) 2022 Qualcomm Innovation Center, Inc. All rights reserved.
 * Copyright (c) 2026 Aston kernel contributors.
 */

#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/overflow.h>
#include <linux/platform_device.h>
#include <linux/remoteproc/qcom_rproc.h>
#include <linux/slab.h>
#include <linux/soc/qcom/smem.h>
#include <soc/qcom/qcom_ramdump.h>

#define SMEM_SSR_REASON_MSS0 421
#define SMEM_SSR_DATA_MSS0 611
#define SMEM_MODEM 1

struct microdump {
	struct device *dev;
	struct notifier_block notifier;
	void *cookie;
};

static int enable_microdump;
module_param(enable_microdump, int, 0644);
static int start_qcomdump;
module_param(start_qcomdump, int, 0644);
static DEFINE_MUTEX(microdump_lock);

static int microdump_collect(struct microdump *dump)
{
	struct qcom_dump_segment reason = { }, data = { };
	size_t total;
	LIST_HEAD(segments);
	int ret;

	if (!READ_ONCE(enable_microdump))
		return 0;
	/* Keep the original reason-then-data raw dump order. */
	reason.va = qcom_smem_get(QCOM_SMEM_HOST_ANY, SMEM_SSR_REASON_MSS0, &reason.size);
	if (IS_ERR(reason.va))
		return PTR_ERR(reason.va);
	data.va = qcom_smem_get(SMEM_MODEM, SMEM_SSR_DATA_MSS0, &data.size);
	if (IS_ERR(data.va))
		return PTR_ERR(data.va);
	if (!reason.va || !data.va || !reason.size || !data.size)
		return -ENODATA;
	if (check_add_overflow(reason.size, data.size, &total))
		return -EOVERFLOW;
	list_add_tail(&reason.node, &segments);
	list_add_tail(&data.node, &segments);
	mutex_lock(&microdump_lock);
	WRITE_ONCE(start_qcomdump, 1);
	ret = qcom_dump(&segments, dump->dev);
	WRITE_ONCE(start_qcomdump, 0);
	mutex_unlock(&microdump_lock);
	return ret;
}

static int microdump_notify(struct notifier_block *nb, unsigned long action, void *payload)
{
	struct microdump *dump = container_of(nb, struct microdump, notifier);
	struct qcom_ssr_notify_data *info = payload;
	int ret;

	if (action != QCOM_SSR_BEFORE_SHUTDOWN || !info || !info->crashed)
		return NOTIFY_DONE;
	ret = microdump_collect(dump);
	if (ret)
		dev_err(dump->dev, "modem microdump failed: %d\n", ret);
	return NOTIFY_OK;
}

static int microdump_probe(struct platform_device *pdev)
{
	struct microdump *dump;

	dump = devm_kzalloc(&pdev->dev, sizeof(*dump), GFP_KERNEL);
	if (!dump)
		return -ENOMEM;
	dump->dev = &pdev->dev;
	dump->notifier.notifier_call = microdump_notify;
	dump->cookie = qcom_register_ssr_notifier("mpss", &dump->notifier);
	if (IS_ERR(dump->cookie))
		return PTR_ERR(dump->cookie);
	if (!dump->cookie)
		return -ENODEV;
	platform_set_drvdata(pdev, dump);
	return 0;
}

static void microdump_remove(struct platform_device *pdev)
{
	struct microdump *dump = platform_get_drvdata(pdev);

	/* Native SSR is SRCU and waits for any synchronous qcom_dump to finish. */
	qcom_unregister_ssr_notifier(dump->cookie, &dump->notifier);
}

static const struct of_device_id microdump_match[] = {
	{ .compatible = "qcom,microdump_modem" },
	{ }
};
MODULE_DEVICE_TABLE(of, microdump_match);

static struct platform_driver microdump_driver = {
	.probe = microdump_probe,
	.remove = microdump_remove,
	.driver = {
		.name = "msm_microdump_modem",
		.of_match_table = microdump_match,
	},
};
module_platform_driver(microdump_driver);

MODULE_DESCRIPTION("Modem SMEM microdump collector");
MODULE_LICENSE("GPL v2");
