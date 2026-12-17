// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2022, Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/rpmsg.h>
#include <linux/spinlock.h>
#include <linux/unaligned.h>
#include <dt-bindings/mailbox/qcom-ipcc.h>

#include "qcom_ipc_lite.h"

#define IPCLITE_GLINK_GUID      "ipcliteglink-apps-dsp"
static struct rpmsg_device *ipc_rpdev;
static DEFINE_MUTEX(ipc_channel_lock);
static DEFINE_SPINLOCK(ipc_client_lock);
static IPCC_Client ipc_callback;
static void *ipc_priv;

int ipc_lite_register_client(IPCC_Client cb_func_ptr, void *priv)
{
	unsigned long flags;
	int ret = 0;

	if (!cb_func_ptr)
		return -EINVAL;

	spin_lock_irqsave(&ipc_client_lock, flags);
	if (ipc_callback) {
		ret = -EBUSY;
	} else {
		ipc_callback = cb_func_ptr;
		ipc_priv = priv;
	}
	spin_unlock_irqrestore(&ipc_client_lock, flags);

	return ret;
}
EXPORT_SYMBOL(ipc_lite_register_client);

void ipc_lite_unregister_client(IPCC_Client cb_func_ptr, void *priv)
{
	unsigned long flags;

	spin_lock_irqsave(&ipc_client_lock, flags);
	if (ipc_callback == cb_func_ptr && ipc_priv == priv) {
		ipc_callback = NULL;
		ipc_priv = NULL;
	}
	spin_unlock_irqrestore(&ipc_client_lock, flags);
}
EXPORT_SYMBOL(ipc_lite_unregister_client);

int ipc_lite_msg_send(int32_t client_id, uint64_t data, int allow_wait)
{
	__le64 payload = cpu_to_le64(data);
	int ret;

	/* RPMsg tears down the endpoint after the remove callback returns. */
	mutex_lock(&ipc_channel_lock);
	if (!ipc_rpdev)
		ret = -ENODEV;
	else if (allow_wait)
		ret = rpmsg_send(ipc_rpdev->ept, &payload, sizeof(payload));
	else
		ret = rpmsg_trysend(ipc_rpdev->ept, &payload, sizeof(payload));
	mutex_unlock(&ipc_channel_lock);

	return ret;
}
EXPORT_SYMBOL(ipc_lite_msg_send);

static int ipc_lite_rpmsg_callback(struct rpmsg_device *rpdev,
	void *data, int len, void *priv, u32 addr)
{
	unsigned long flags;
	int ret = 0;

	if (len != sizeof(u64))
		return -EINVAL;

	spin_lock_irqsave(&ipc_client_lock, flags);
	if (ipc_callback && rpdev == READ_ONCE(ipc_rpdev))
		ret = ipc_callback(IPCC_CLIENT_CDSP, get_unaligned_le64(data),
				   ipc_priv);
	spin_unlock_irqrestore(&ipc_client_lock, flags);

	return ret;
}

static int ipc_lite_rpmsg_probe(struct rpmsg_device *rpdev)
{
	int ret = 0;

	mutex_lock(&ipc_channel_lock);
	if (ipc_rpdev)
		ret = -EBUSY;
	else
		WRITE_ONCE(ipc_rpdev, rpdev);
	mutex_unlock(&ipc_channel_lock);

	return ret;
}

static void ipc_lite_rpmsg_remove(struct rpmsg_device *rpdev)
{
	mutex_lock(&ipc_channel_lock);
	WRITE_ONCE(ipc_rpdev, NULL);
	mutex_unlock(&ipc_channel_lock);
}

static const struct rpmsg_device_id ipc_lite_rpmsg_id_table[] = {
	{ IPCLITE_GLINK_GUID },
	{ },
};
MODULE_DEVICE_TABLE(rpmsg, ipc_lite_rpmsg_id_table);

static struct rpmsg_driver ipc_lite_rpmsg_client = {
	.id_table = ipc_lite_rpmsg_id_table,
	.probe = ipc_lite_rpmsg_probe,
	.remove = ipc_lite_rpmsg_remove,
	.callback = ipc_lite_rpmsg_callback,
	.drv = {
		.name = "qcom,msm_ipclite_rpmsg",
	},
};

module_rpmsg_driver(ipc_lite_rpmsg_client);

MODULE_DESCRIPTION("Qualcomm CDSP IPC Lite RPMsg transport");
MODULE_LICENSE("GPL v2");
