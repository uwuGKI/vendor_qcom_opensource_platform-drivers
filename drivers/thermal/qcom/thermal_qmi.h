/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef QTI_THERMAL_QMI_H
#define QTI_THERMAL_QMI_H

#include <linux/mutex.h>
#include <linux/soc/qcom/qmi.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

struct thermal_qmi_client {
	struct qmi_handle handle;
	/* Serialize requests and drain callers before releasing the handle. */
	struct mutex request_lock;
	/* Receive callbacks must never wait for a request to finish. */
	spinlock_t state_lock;
	struct sockaddr_qrtr address;
	u32 generation;
	bool connected;
	bool stopping;
	bool initialized;
	struct work_struct service_work;
};

static inline bool thermal_qmi_available(struct thermal_qmi_client *client,
					u32 generation)
{
	lockdep_assert_held(&client->state_lock);
	return !client->stopping && client->connected &&
		client->generation == generation;
}

static inline int thermal_qmi_new_server(struct qmi_handle *qmi,
					 struct qmi_service *service)
{
	struct thermal_qmi_client *client =
		container_of(qmi, struct thermal_qmi_client, handle);

	spin_lock(&client->state_lock);
	if (!client->stopping) {
		client->address.sq_family = AF_QIPCRTR;
		client->address.sq_node = service->node;
		client->address.sq_port = service->port;
		client->generation++;
		client->connected = true;
		queue_work(system_highpri_wq, &client->service_work);
	}
	spin_unlock(&client->state_lock);
	return 0;
}

static inline void thermal_qmi_del_server(struct qmi_handle *qmi,
					  struct qmi_service *service)
{
	struct thermal_qmi_client *client =
		container_of(qmi, struct thermal_qmi_client, handle);

	spin_lock(&client->state_lock);
	if (client->address.sq_node == service->node &&
	    client->address.sq_port == service->port) {
		client->connected = false;
		client->generation++;
	}
	spin_unlock(&client->state_lock);
}

static inline void thermal_qmi_net_reset(struct qmi_handle *qmi)
{
	struct thermal_qmi_client *client =
		container_of(qmi, struct thermal_qmi_client, handle);

	spin_lock(&client->state_lock);
	if (!client->stopping && client->connected)
		queue_work(system_highpri_wq, &client->service_work);
	spin_unlock(&client->state_lock);
}

static const struct qmi_ops thermal_qmi_ops = {
	.new_server = thermal_qmi_new_server,
	.del_server = thermal_qmi_del_server,
	.net_reset = thermal_qmi_net_reset,
};

static inline void thermal_qmi_init(struct thermal_qmi_client *client,
				   work_func_t service_work)
{
	mutex_init(&client->request_lock);
	spin_lock_init(&client->state_lock);
	INIT_WORK(&client->service_work, service_work);
}

static inline int thermal_qmi_request(struct thermal_qmi_client *client,
				      u32 generation, int msg_id, size_t len,
				      const struct qmi_elem_info *req_ei,
				      const void *req,
				      const struct qmi_elem_info *resp_ei,
				      void *resp,
				      struct qmi_response_type_v01 *result)
{
	struct sockaddr_qrtr address;
	struct qmi_txn txn;
	int ret;

	lockdep_assert_held(&client->request_lock);
	spin_lock(&client->state_lock);
	if (!thermal_qmi_available(client, generation)) {
		spin_unlock(&client->state_lock);
		return -ENOTCONN;
	}
	address = client->address;
	spin_unlock(&client->state_lock);

	ret = qmi_txn_init(&client->handle, &txn, resp_ei, resp);
	if (ret)
		return ret;

	ret = qmi_send_request(&client->handle, &address, &txn, msg_id,
			       len, req_ei, req);
	if (ret) {
		qmi_txn_cancel(&txn);
		return ret;
	}

	ret = qmi_txn_wait(&txn, msecs_to_jiffies(100));
	if (ret)
		return ret;

	spin_lock(&client->state_lock);
	if (!thermal_qmi_available(client, generation))
		ret = -ENOTCONN;
	spin_unlock(&client->state_lock);
	if (ret)
		return ret;

	return result->result == QMI_RESULT_SUCCESS_V01 ? 0 : -EREMOTEIO;
}

static inline void thermal_qmi_stop(struct thermal_qmi_client *client)
{
	spin_lock(&client->state_lock);
	client->stopping = true;
	client->connected = false;
	spin_unlock(&client->state_lock);
	cancel_work_sync(&client->service_work);

	/* New callers see stopping. Wait for the last outstanding transaction. */
	mutex_lock(&client->request_lock);
	mutex_unlock(&client->request_lock);
	if (client->initialized) {
		qmi_handle_release(&client->handle);
		client->initialized = false;
	}
}

#endif
