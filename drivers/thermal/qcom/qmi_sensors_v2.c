// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2021-2022, Qualcomm Innovation Center, Inc. All rights reserved.
 */

#define pr_fmt(fmt) "%s:%s " fmt, KBUILD_MODNAME, __func__

#include <linux/err.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/suspend.h>
#include <linux/thermal.h>

#include "thermal_qmi.h"
#include "thermal_sensor_service_v02.h"
#include "qmi_sensors.h"

struct qmi_sensor {
	char qmi_name[QMI_CLIENT_NAME_LENGTH];
	struct list_head node;
	struct thermal_zone_device *tz;
	struct qmi_ts_instance *ts;
	enum qmi_ts_sensor type;
	int last_reading;
	int high_thresh;
	int low_thresh;
	u32 generation;
	u32 sample_generation;
	bool reading_valid;
	bool enabled;
	struct work_struct notify_work;
};

struct qmi_ts_instance {
	struct thermal_qmi_client client;
	struct qmi_ts_driver *driver;
	u32 id;
	struct list_head sensors;
};

struct qmi_ts_driver {
	struct device *dev;
	struct qmi_ts_instance *instances;
	unsigned int count;
	atomic_t in_suspend;
	struct notifier_block pm_nb;
};

static int qmi_sensor_pm_notify(struct notifier_block *nb,
				unsigned long mode, void *unused)
{
	struct qmi_ts_driver *driver =
		container_of(nb, struct qmi_ts_driver, pm_nb);

	switch (mode) {
	case PM_HIBERNATION_PREPARE:
	case PM_RESTORE_PREPARE:
	case PM_SUSPEND_PREPARE:
		atomic_set(&driver->in_suspend, 1);
		break;
	case PM_POST_HIBERNATION:
	case PM_POST_RESTORE:
	case PM_POST_SUSPEND:
		atomic_set(&driver->in_suspend, 0);
		break;
	}
	return NOTIFY_OK;
}

static void qmi_ts_thresh_notify(struct work_struct *work)
{
	struct qmi_sensor *sensor = container_of(work, struct qmi_sensor,
					       notify_work);

	/* Removal drains this work before unregistering the zone. */
	thermal_zone_device_update(sensor->tz, THERMAL_TRIP_VIOLATED);
}

static void qmi_ts_ind_cb_v02(struct qmi_handle *qmi, struct sockaddr_qrtr *sq,
			    struct qmi_txn *txn, const void *decoded)
{
	struct thermal_qmi_client *client =
		container_of(qmi, struct thermal_qmi_client, handle);
	struct qmi_ts_instance *ts =
		container_of(client, struct qmi_ts_instance, client);
	const struct ts_temp_report_ind_msg_v02 *report = decoded;
	struct qmi_sensor *sensor;
	bool changed;

	if (!report->temp_valid)
		return;

	spin_lock(&client->state_lock);
	if (client->stopping || !client->connected ||
	    sq->sq_node != client->address.sq_node ||
	    sq->sq_port != client->address.sq_port)
		goto unlock;

	list_for_each_entry(sensor, &ts->sensors, node) {
		if (strncasecmp(sensor->qmi_name, report->sensor_id.sensor_id,
				QMI_TS_SENSOR_ID_LENGTH_MAX_V02))
			continue;
		changed = !sensor->reading_valid ||
			  sensor->last_reading != report->temp;
		sensor->last_reading = report->temp;
		sensor->reading_valid = true;
		sensor->sample_generation = client->generation;
		/* A get_temp reply must not endlessly trigger another get_temp. */
		if (sensor->tz && sensor->enabled &&
		    (changed || report->report_type !=
				QMI_TS_TEMP_REPORT_CURRENT_TEMP_V02) &&
		    (report->temp >= sensor->high_thresh ||
		     report->temp <= sensor->low_thresh))
			queue_work(system_highpri_wq, &sensor->notify_work);
		break;
	}
unlock:
	spin_unlock(&client->state_lock);
}

static int qmi_ts_request(struct qmi_sensor *sensor, bool current_temp)
{
	struct thermal_qmi_client *client = &sensor->ts->client;
	struct ts_register_notification_temp_req_msg_v02 req = {};
	struct ts_register_notification_temp_resp_msg_v02 resp = {};
	u32 generation;

	lockdep_assert_held(&client->request_lock);
	strscpy(req.sensor_id.sensor_id, sensor->qmi_name,
		sizeof(req.sensor_id.sensor_id));
	spin_lock(&client->state_lock);
	generation = sensor->generation;
	if (current_temp) {
		req.send_current_temp_report = 1;
		req.seq_num_valid = true;
	} else {
		req.temp_threshold_high_valid = sensor->enabled &&
			sensor->high_thresh != INT_MAX;
		req.temp_threshold_high = sensor->high_thresh;
		req.temp_threshold_low_valid = sensor->enabled &&
			sensor->low_thresh != -INT_MAX;
		req.temp_threshold_low = sensor->low_thresh;
	}
	spin_unlock(&client->state_lock);

	return thermal_qmi_request(client, generation,
		QMI_TS_REGISTER_NOTIFICATION_TEMP_REQ_V02,
		TS_REGISTER_NOTIFICATION_TEMP_REQ_MSG_V02_MAX_MSG_LEN,
		ts_register_notification_temp_req_msg_v02_ei, &req,
		ts_register_notification_temp_resp_msg_v02_ei, &resp, &resp.resp);
}

static int qmi_sensor_read(struct thermal_zone_device *tz, int *temp)
{
	struct qmi_sensor *sensor = thermal_zone_device_priv(tz);
	struct thermal_qmi_client *client = &sensor->ts->client;
	bool suspended;
	int ret = 0;

	mutex_lock(&client->request_lock);
	suspended = atomic_read(&sensor->ts->driver->in_suspend) != 0;
	if (!suspended)
		ret = qmi_ts_request(sensor, true);
	spin_lock(&client->state_lock);
	if (suspended) {
		if (!sensor->reading_valid)
			ret = -EAGAIN;
		else
			*temp = sensor->last_reading;
	} else if (!ret) {
		if (!client->connected || client->stopping)
			ret = -ENOTCONN;
		else if (!sensor->reading_valid ||
			 sensor->sample_generation != client->generation)
			ret = -EAGAIN;
		else
			*temp = sensor->last_reading;
	}
	spin_unlock(&client->state_lock);
	mutex_unlock(&client->request_lock);
	return ret;
}

static int qmi_sensor_set_trips(struct thermal_zone_device *tz, int low, int high)
{
	struct qmi_sensor *sensor = thermal_zone_device_priv(tz);
	struct thermal_qmi_client *client = &sensor->ts->client;
	int ret;

	mutex_lock(&client->request_lock);
	spin_lock(&client->state_lock);
	sensor->low_thresh = low;
	sensor->high_thresh = high;
	spin_unlock(&client->state_lock);
	ret = qmi_ts_request(sensor, false);
	mutex_unlock(&client->request_lock);
	/* The service worker restores the cached thresholds on reconnection. */
	return ret == -ENOTCONN ? 0 : ret;
}

static int qmi_sensor_change_mode(struct thermal_zone_device *tz,
				  enum thermal_device_mode mode)
{
	struct qmi_sensor *sensor = thermal_zone_device_priv(tz);
	struct thermal_qmi_client *client = &sensor->ts->client;

	mutex_lock(&client->request_lock);
	spin_lock(&client->state_lock);
	sensor->enabled = mode == THERMAL_DEVICE_ENABLED;
	spin_unlock(&client->state_lock);
	qmi_ts_request(sensor, false);
	mutex_unlock(&client->request_lock);
	return 0;
}

static const struct thermal_zone_device_ops qmi_sensor_ops = {
	.get_temp = qmi_sensor_read,
	.set_trips = qmi_sensor_set_trips,
	.change_mode = qmi_sensor_change_mode,
};

static const struct qmi_msg_handler handlers[] = {
	{
		.type = QMI_INDICATION,
		.msg_id = QMI_TS_TEMP_REPORT_IND_V02,
		.ei = ts_temp_report_ind_msg_v02_ei,
		.decoded_size = sizeof(struct ts_temp_report_ind_msg_v02),
		.fn = qmi_ts_ind_cb_v02,
	},
	{}
};

static int qmi_register_sensor_device(struct qmi_sensor *sensor)
{
	struct thermal_qmi_client *client = &sensor->ts->client;
	struct thermal_zone_device *tz;

	/* Registration calls get_temp and set_trips before returning the zone. */
	tz = devm_thermal_of_zone_register(sensor->ts->driver->dev,
			sensor->type + sensor->ts->id, sensor, &qmi_sensor_ops);
	if (IS_ERR(tz))
		return PTR_ERR(tz);

	spin_lock(&client->state_lock);
	sensor->tz = tz;
	if (!client->stopping)
		queue_work(system_highpri_wq, &sensor->notify_work);
	spin_unlock(&client->state_lock);
	return 0;
}

static int verify_sensor_and_register(struct qmi_ts_instance *ts)
{
	struct thermal_qmi_client *client = &ts->client;
	struct ts_get_total_num_of_sensors_req_msg_v02 total_req = {};
	struct ts_get_total_num_of_sensors_resp_msg_v02 total_resp = {};
	struct ts_get_sensor_list_req_msg_v02 list_req = {};
	struct ts_get_sensor_list_resp_msg_v02 *list_resp;
	struct qmi_sensor *sensor;
	u32 generation, pages, i, j;
	int ret;

	spin_lock(&client->state_lock);
	generation = client->generation;
	spin_unlock(&client->state_lock);
	mutex_lock(&client->request_lock);
	ret = thermal_qmi_request(client, generation,
		QMI_TS_GET_TOTAL_NUM_OF_SENSORS_REQ_V02,
		TS_GET_TOTAL_NUM_OF_SENSORS_REQ_MSG_V02_MAX_MSG_LEN,
		ts_get_total_num_of_sensors_req_msg_v02_ei, &total_req,
		ts_get_total_num_of_sensors_resp_msg_v02_ei, &total_resp,
		&total_resp.resp);
	mutex_unlock(&client->request_lock);
	if (ret)
		return ret;

	list_resp = kzalloc(sizeof(*list_resp), GFP_KERNEL);
	if (!list_resp)
		return -ENOMEM;
	pages = DIV_ROUND_UP_ULL(total_resp.total_num_sensors,
				QMI_TS_SENSOR_LIST_MAX_V02);
	for (i = 0; i < pages; i++) {
		list_req.list_index = i;
		memset(list_resp, 0, sizeof(*list_resp));
		mutex_lock(&client->request_lock);
		ret = thermal_qmi_request(client, generation,
			QMI_TS_GET_SENSOR_LIST_REQ_V02,
			TS_GET_SENSOR_LIST_REQ_MSG_V02_MAX_MSG_LEN,
			ts_get_sensor_list_req_msg_v02_ei, &list_req,
			ts_get_sensor_list_resp_msg_v02_ei, list_resp,
			&list_resp->resp);
		mutex_unlock(&client->request_lock);
		if (ret)
			break;
		if (!list_resp->sensor_list_valid ||
		    list_resp->sensor_list_len > ARRAY_SIZE(list_resp->sensor_list)) {
			ret = -EPROTO;
			break;
		}
		for (j = 0; j < list_resp->sensor_list_len; j++) {
			list_for_each_entry(sensor, &ts->sensors, node) {
				if (strncasecmp(sensor->qmi_name,
					list_resp->sensor_list[j].sensor_id,
					QMI_TS_SENSOR_ID_LENGTH_MAX_V02))
					continue;
				mutex_lock(&client->request_lock);
				spin_lock(&client->state_lock);
				if (!thermal_qmi_available(client, generation)) {
					spin_unlock(&client->state_lock);
					mutex_unlock(&client->request_lock);
					ret = -ENOTCONN;
					goto out;
				}
				sensor->generation = generation;
				spin_unlock(&client->state_lock);
				qmi_ts_request(sensor, true);
				qmi_ts_request(sensor, false);
				mutex_unlock(&client->request_lock);
				if (!sensor->tz) {
					ret = qmi_register_sensor_device(sensor);
					if (ret && ret != -ENODEV)
						dev_err(ts->driver->dev,
							"sensor %s registration failed: %d\n",
							sensor->qmi_name, ret);
				}
				break;
			}
		}
	}
out:
	kfree(list_resp);
	return ret;
}

static void qmi_ts_svc_arrive(struct work_struct *work)
{
	struct thermal_qmi_client *client =
		container_of(work, struct thermal_qmi_client, service_work);
	struct qmi_ts_instance *ts =
		container_of(client, struct qmi_ts_instance, client);
	int ret = verify_sensor_and_register(ts);

	if (ret && ret != -ENOTCONN && ret != -ENODEV)
		dev_err(ts->driver->dev, "QMI sensor instance %#x failed: %d\n",
			ts->id, ret);
}

static void qmi_ts_cleanup(struct qmi_ts_driver *driver)
{
	struct qmi_sensor *sensor;
	unsigned int i;

	for (i = 0; i < driver->count; i++) {
		struct qmi_ts_instance *ts = &driver->instances[i];

		thermal_qmi_stop(&ts->client);
		list_for_each_entry(sensor, &ts->sensors, node) {
			cancel_work_sync(&sensor->notify_work);
			if (sensor->tz)
				devm_thermal_of_zone_unregister(driver->dev, sensor->tz);
		}
	}
}

static int of_get_qmi_ts_platform_data(struct qmi_ts_driver *driver)
{
	struct device *dev = driver->dev;
	struct qmi_ts_instance *ts;
	struct qmi_sensor *sensor;
	int count, i, j, ret;

	count = of_get_available_child_count(dev->of_node);
	if (!count)
		return -EINVAL;
	driver->instances = devm_kcalloc(dev, count, sizeof(*ts), GFP_KERNEL);
	if (!driver->instances)
		return -ENOMEM;

	for_each_available_child_of_node_scoped(dev->of_node, np) {
		ts = &driver->instances[driver->count++];
		ts->driver = driver;
		INIT_LIST_HEAD(&ts->sensors);
		thermal_qmi_init(&ts->client, qmi_ts_svc_arrive);
		ret = of_property_read_u32(np, "qcom,instance-id", &ts->id);
		if (ret)
			return ret;
		if (ts->id > INT_MAX - QMI_TS_MAX_NR)
			return -EINVAL;
		count = of_property_count_strings(np, "qcom,qmi-sensor-names");
		if (count <= 0)
			return -EINVAL;
		for (i = 0; i < count; i++) {
			const char *name;

			ret = of_property_read_string_index(np,
					"qcom,qmi-sensor-names", i, &name);
			if (ret)
				return ret;
			for (j = 0; j < QMI_TS_MAX_NR; j++) {
				if (!strcmp(sensor_clients[j], name))
					break;
			}
			if (j == QMI_TS_MAX_NR)
				return dev_err_probe(dev, -EINVAL,
						     "Unknown QMI sensor %s\n", name);
			sensor = devm_kzalloc(dev, sizeof(*sensor), GFP_KERNEL);
			if (!sensor)
				return -ENOMEM;
			strscpy(sensor->qmi_name, name, sizeof(sensor->qmi_name));
			sensor->type = j;
			sensor->ts = ts;
			sensor->high_thresh = INT_MAX;
			sensor->low_thresh = -INT_MAX;
			INIT_WORK(&sensor->notify_work, qmi_ts_thresh_notify);
			list_add_tail(&sensor->node, &ts->sensors);
		}
	}
	return 0;
}

static int qmi_sens_device_probe(struct platform_device *pdev)
{
	struct qmi_ts_driver *driver;
	unsigned int i;
	int ret;

	driver = devm_kzalloc(&pdev->dev, sizeof(*driver), GFP_KERNEL);
	if (!driver)
		return -ENOMEM;
	driver->dev = &pdev->dev;
	driver->pm_nb.notifier_call = qmi_sensor_pm_notify;
	atomic_set(&driver->in_suspend, 0);
	platform_set_drvdata(pdev, driver);
	ret = of_get_qmi_ts_platform_data(driver);
	if (ret)
		goto cleanup;
	ret = register_pm_notifier(&driver->pm_nb);
	if (ret)
		goto cleanup;
	for (i = 0; i < driver->count; i++) {
		struct qmi_ts_instance *ts = &driver->instances[i];

		ret = qmi_handle_init(&ts->client.handle,
			TS_GET_SENSOR_LIST_RESP_MSG_V02_MAX_MSG_LEN,
			&thermal_qmi_ops, handlers);
		if (ret)
			goto unregister_pm;
		ts->client.initialized = true;
		ret = qmi_add_lookup(&ts->client.handle, TS_SERVICE_ID_V02,
				     TS_SERVICE_VERS_V02, ts->id);
		if (ret)
			goto unregister_pm;
	}
	return 0;
unregister_pm:
	unregister_pm_notifier(&driver->pm_nb);
cleanup:
	qmi_ts_cleanup(driver);
	return ret;
}

static void qmi_sens_device_remove(struct platform_device *pdev)
{
	struct qmi_ts_driver *driver = platform_get_drvdata(pdev);

	unregister_pm_notifier(&driver->pm_nb);
	qmi_ts_cleanup(driver);
}

static const struct of_device_id qmi_sens_device_match[] = {
	{ .compatible = "qcom,qmi-sensors" },
	{}
};
MODULE_DEVICE_TABLE(of, qmi_sens_device_match);

static struct platform_driver qmi_sens_device_driver = {
	.probe = qmi_sens_device_probe,
	.remove = qmi_sens_device_remove,
	.driver = {
		.name = "qmi-therm-sensors-v2",
		.of_match_table = qmi_sens_device_match,
	},
};
module_platform_driver(qmi_sens_device_driver);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("QTI QMI v2 thermal sensors");
