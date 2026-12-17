/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2022, Qualcomm Innovation Center, Inc. All rights reserved.
 */

#ifndef _QCOM_IPC_LITE_H_
#define _QCOM_IPC_LITE_H_

#include <linux/types.h>

typedef int (*IPCC_Client)(u32 client_id, u64 data, void *priv);

/* The RPMsg send operation requires process context. */
int ipc_lite_msg_send(s32 client_id, u64 data, int allow_wait);

/* The receive callback runs in atomic context and must not sleep. */
int ipc_lite_register_client(IPCC_Client cb_func_ptr, void *priv);
void ipc_lite_unregister_client(IPCC_Client cb_func_ptr, void *priv);

#endif
