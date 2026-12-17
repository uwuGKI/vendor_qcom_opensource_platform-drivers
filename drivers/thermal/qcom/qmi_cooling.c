// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2017-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2021-2022, Qualcomm Innovation Center, Inc. All rights reserved.
 */

#define pr_fmt(fmt) "%s:%s " fmt, KBUILD_MODNAME, __func__

#include <linux/err.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/proc_fs.h>
#include <linux/slab.h>
#include <linux/thermal.h>
#include <linux/uaccess.h>

#include "thermal_qmi.h"
#include "thermal_mitigation_device_service_v01.h"

#define HORAE_QMI_NUM 4
#define HORAE_BUF_LEN 256

struct qmi_cooling_device {
	struct device_node *np;
	char name[QMI_TMD_MITIGATION_DEV_ID_LENGTH_MAX_V01];
	char qmi_name[QMI_TMD_MITIGATION_DEV_ID_LENGTH_MAX_V01 + 1];
	struct list_head node;
	struct thermal_cooling_device *cdev;
	struct qmi_tmd_instance *tmd;
	u32 generation;
	unsigned int state;
	unsigned int desired_state;
	unsigned int max_level;
	bool state_confirmed;
	bool horae_control;
};

struct qmi_tmd_instance {
	struct thermal_qmi_client client;
	struct qmi_tmd_driver *driver;
	u32 id;
	struct list_head cdevs;
};

struct qmi_tmd_driver {
	struct device *dev;
	struct qmi_tmd_instance *instances;
	unsigned int count;
	struct proc_dir_entry *horae_entry;
	struct mutex horae_lock;
	struct qmi_cooling_device *horae[HORAE_QMI_NUM];
};

static const char * const horae_names[HORAE_QMI_NUM] = {
	"modem_skin", "modem_pa", "modem_tj", "modem_nr_dsc",
};

static const char device_clients[][QMI_TMD_MITIGATION_DEV_ID_LENGTH_MAX_V01] = {
	{"pa"},
	{"pa_fr1"},
	{"cx_vdd_limit"},
	{"modem"},
	{"modem_current"},
	{"modem_skin"},
	{"modem_bw"},
	{"modem_bw_backoff"},
	{"vbatt_low"},
	{"charge_state"},
	{"mmw0"},
	{"mmw1"},
	{"mmw2"},
	{"mmw3"},
	{"mmw_skin0"},
	{"mmw_skin1"},
	{"mmw_skin2"},
	{"mmw_skin3"},
	{"wlan"},
	{"wlan_bw"},
	{"mmw_skin0_dsc"},
	{"mmw_skin1_dsc"},
	{"mmw_skin2_dsc"},
	{"mmw_skin3_dsc"},
	{"modem_skin_lte_dsc"},
	{"modem_skin_nr_dsc"},
	{"pa_dsc"},
	{"pa_fr1_dsc"},
	{"cdsp_sw"},
	{"cdsp_hw"},
	{"cpuv_restriction_cold"},
	{"cpr_cold"},
	{"modem_lte_dsc"},
	{"modem_nr_dsc"},
	{"modem_nr_scg_dsc"},
	{"sdr0_lte_dsc"},
	{"sdr1_lte_dsc"},
	{"sdr0_nr_dsc"},
	{"sdr1_nr_dsc"},
	{"sdr0_nr_scg_dsc"},
	{"sdr1_nr_scg_dsc"},
	{"pa_lte_sdr0_dsc"},
	{"pa_lte_sdr1_dsc"},
	{"pa_nr_sdr0_dsc"},
	{"pa_nr_sdr1_dsc"},
	{"pa_nr_sdr0_scg_dsc"},
	{"pa_nr_sdr1_scg_dsc"},
	{"mmw0_dsc"},
	{"mmw1_dsc"},
	{"mmw2_dsc"},
	{"mmw3_dsc"},
	{"mmw_ific_dsc"},
	{"modem_lte_sub1_dsc"},
	{"modem_nr_sub1_dsc"},
	{"modem_nr_scg_sub1_dsc"},
	{"sdr0_lte_sub1_dsc"},
	{"sdr1_lte_sub1_dsc"},
	{"sdr0_nr_sub1_dsc"},
	{"sdr1_nr_sub1_dsc"},
	{"pa_lte_sdr0_sub1_dsc"},
	{"pa_lte_sdr1_sub1_dsc"},
	{"pa_nr_sdr0_sub1_dsc"},
	{"pa_nr_sdr1_sub1_dsc"},
	{"pa_nr_sdr0_scg_sub1_dsc"},
	{"pa_nr_sdr1_scg_sub1_dsc"},
	{"mmw0_sub1_dsc"},
	{"mmw1_sub1_dsc"},
	{"mmw2_sub1_dsc"},
	{"mmw3_sub1_dsc"},
	{"mmw_ific_sub1_dsc"},
	{"tmd_rf_cal"},
};

static int qmi_get_max_state(struct thermal_cooling_device *cdev,
			     unsigned long *state)
{
	struct qmi_cooling_device *qdev = cdev->devdata;

	*state = READ_ONCE(qdev->max_level);
	return 0;
}

static int qmi_get_cur_state(struct thermal_cooling_device *cdev,
			     unsigned long *state)
{
	struct qmi_cooling_device *qdev = cdev->devdata;

	*state = READ_ONCE(qdev->state);
	return 0;
}

static int qmi_tmd_send_state_request(struct qmi_cooling_device *qdev,
				      unsigned int target_state)
{
	struct tmd_set_mitigation_level_req_msg_v01 req = {};
	struct tmd_set_mitigation_level_resp_msg_v01 resp = {};

	strscpy(req.mitigation_dev_id.mitigation_dev_id, qdev->qmi_name,
		sizeof(req.mitigation_dev_id.mitigation_dev_id));
	req.mitigation_level = target_state;
	return thermal_qmi_request(&qdev->tmd->client, qdev->generation,
		QMI_TMD_SET_MITIGATION_LEVEL_REQ_V01,
		TMD_SET_MITIGATION_LEVEL_REQ_MSG_V01_MAX_MSG_LEN,
		tmd_set_mitigation_level_req_msg_v01_ei, &req,
		tmd_set_mitigation_level_resp_msg_v01_ei, &resp, &resp.resp);
}

static int qmi_apply_state(struct qmi_cooling_device *qdev,
			   unsigned long state, bool from_horae)
{
	struct thermal_qmi_client *client = &qdev->tmd->client;
	int ret = 0;

	mutex_lock(&client->request_lock);
	if (!from_horae && qdev->horae_control)
		goto unlock;
	if (state > qdev->max_level) {
		ret = -EINVAL;
		goto unlock;
	}
	if (from_horae && !state)
		qdev->horae_control = false;
	/* Preserve the desired level across timeouts and remote service restarts. */
	WRITE_ONCE(qdev->desired_state, state);
	if (!qdev->state_confirmed || qdev->state != state) {
		ret = qmi_tmd_send_state_request(qdev, state);
		if (!ret) {
			WRITE_ONCE(qdev->state, state);
			qdev->state_confirmed = true;
		} else if (ret == -ENOTCONN) {
			qdev->state_confirmed = false;
			ret = 0;
		} else {
			qdev->state_confirmed = false;
		}
	}
	if (from_horae && !ret)
		qdev->horae_control = state != 0;
unlock:
	mutex_unlock(&client->request_lock);
	return ret;
}

static int qmi_set_cur_state(struct thermal_cooling_device *cdev,
			     unsigned long state)
{
	return qmi_apply_state(cdev->devdata, state, false);
}

static const struct thermal_cooling_device_ops qmi_device_ops = {
	.get_max_state = qmi_get_max_state,
	.get_cur_state = qmi_get_cur_state,
	.set_cur_state = qmi_set_cur_state,
};

static ssize_t horae_qmi_write(struct file *file, const char __user *buf,
			       size_t count, loff_t *pos)
{
	struct qmi_tmd_driver *driver = pde_data(file_inode(file));
	struct qmi_cooling_device *qdev;
	char input[HORAE_BUF_LEN + 1], name[32], value[32], extra;
	unsigned long state;
	int i, ret;

	if (!count)
		return 0;
	if (count > HORAE_BUF_LEN)
		return -E2BIG;
	if (copy_from_user(input, buf, count))
		return -EFAULT;
	input[count] = '\0';
	if (sscanf(input, "%31s %31s %c", name, value, &extra) != 2)
		return -EINVAL;
	ret = kstrtoul(value, 10, &state);
	if (ret)
		return ret;
	for (i = 0; i < HORAE_QMI_NUM; i++) {
		if (!strcmp(name, horae_names[i]))
			break;
	}
	if (i == HORAE_QMI_NUM)
		return -EINVAL;

	mutex_lock(&driver->horae_lock);
	qdev = driver->horae[i];
	if (!qdev) {
		ret = -ENODEV;
	} else {
		mutex_lock(&qdev->cdev->lock);
		ret = qmi_apply_state(qdev, state, true);
		mutex_unlock(&qdev->cdev->lock);
	}
	mutex_unlock(&driver->horae_lock);
	return ret ? ret : count;
}

static const struct proc_ops proc_horae_qmi_fops = {
	.proc_write = horae_qmi_write,
};

static int qmi_register_cooling_device(struct qmi_cooling_device *qdev)
{
	struct qmi_tmd_driver *driver = qdev->tmd->driver;
	struct thermal_cooling_device *cdev;
	int i;

	cdev = thermal_of_cooling_device_register(qdev->np, qdev->name,
						  qdev, &qmi_device_ops);
	if (IS_ERR(cdev))
		return PTR_ERR(cdev);
	qdev->cdev = cdev;

	if (qdev->tmd->id)
		return 0;
	mutex_lock(&driver->horae_lock);
	for (i = 0; i < HORAE_QMI_NUM; i++) {
		if (!strcmp(qdev->name, horae_names[i]))
			driver->horae[i] = qdev;
	}
	mutex_unlock(&driver->horae_lock);
	return 0;
}

static int qmi_tmd_update_device(struct qmi_tmd_instance *tmd,
		const struct tmd_mitigation_dev_list_type_v01 *device,
		u32 generation)
{
	struct thermal_qmi_client *client = &tmd->client;
	struct qmi_cooling_device *qdev;
	int ret = 0;

	list_for_each_entry(qdev, &tmd->cdevs, node) {
		if (strncasecmp(qdev->qmi_name,
			device->mitigation_dev_id.mitigation_dev_id,
			QMI_TMD_MITIGATION_DEV_ID_LENGTH_MAX_V01))
			continue;

		mutex_lock(&client->request_lock);
		spin_lock(&client->state_lock);
		if (!thermal_qmi_available(client, generation)) {
			spin_unlock(&client->state_lock);
			mutex_unlock(&client->request_lock);
			return -ENOTCONN;
		}
		qdev->generation = generation;
		qdev->state_confirmed = false;
		spin_unlock(&client->state_lock);
		WRITE_ONCE(qdev->max_level, device->max_mitigation_level);
		WRITE_ONCE(qdev->desired_state,
			   min(qdev->desired_state, qdev->max_level));
		WRITE_ONCE(qdev->state, min(qdev->state, qdev->max_level));
		ret = qmi_tmd_send_state_request(qdev, qdev->desired_state);
		if (!ret) {
			WRITE_ONCE(qdev->state, qdev->desired_state);
			qdev->state_confirmed = true;
		}
		mutex_unlock(&client->request_lock);
		if (ret)
			dev_warn(tmd->driver->dev, "restore %s state failed: %d\n",
				 qdev->name, ret);
		if (!qdev->cdev)
			ret = qmi_register_cooling_device(qdev);
		else
			thermal_cooling_device_update(qdev->cdev);
		break;
	}
	return ret;
}

static int verify_devices_and_register(struct qmi_tmd_instance *tmd)
{
	struct thermal_qmi_client *client = &tmd->client;
	struct tmd_get_mitigation_device_list_req_msg_v01 req = {};
	struct tmd_get_mitigation_device_list_resp_msg_v01 *resp;
	u32 generation;
	unsigned int i;
	int ret;

	resp = kzalloc(sizeof(*resp), GFP_KERNEL);
	if (!resp)
		return -ENOMEM;
	spin_lock(&client->state_lock);
	generation = client->generation;
	spin_unlock(&client->state_lock);
	mutex_lock(&client->request_lock);
	ret = thermal_qmi_request(client, generation,
		QMI_TMD_GET_MITIGATION_DEVICE_LIST_REQ_V01,
		TMD_GET_MITIGATION_DEVICE_LIST_REQ_MSG_V01_MAX_MSG_LEN,
		tmd_get_mitigation_device_list_req_msg_v01_ei, &req,
		tmd_get_mitigation_device_list_resp_msg_v01_ei, resp, &resp->resp);
	mutex_unlock(&client->request_lock);
	if (ret)
		goto out;

	if (!resp->mitigation_device_list_valid ||
	    resp->mitigation_device_list_len > ARRAY_SIZE(resp->mitigation_device_list) ||
	    (resp->mitigation_device_list_ext01_valid &&
	     resp->mitigation_device_list_ext01_len >
				ARRAY_SIZE(resp->mitigation_device_list_ext01))) {
		ret = -EPROTO;
		goto out;
	}
	for (i = 0; i < resp->mitigation_device_list_len; i++) {
		ret = qmi_tmd_update_device(tmd, &resp->mitigation_device_list[i],
					   generation);
		if (ret)
			goto out;
	}
	if (resp->mitigation_device_list_ext01_valid) {
		for (i = 0; i < resp->mitigation_device_list_ext01_len; i++) {
			ret = qmi_tmd_update_device(tmd,
				&resp->mitigation_device_list_ext01[i], generation);
			if (ret)
				goto out;
		}
	}
out:
	kfree(resp);
	return ret;
}

static void qmi_tmd_svc_arrive(struct work_struct *work)
{
	struct thermal_qmi_client *client =
		container_of(work, struct thermal_qmi_client, service_work);
	struct qmi_tmd_instance *tmd =
		container_of(client, struct qmi_tmd_instance, client);
	int ret = verify_devices_and_register(tmd);

	if (ret && ret != -ENOTCONN)
		dev_err(tmd->driver->dev, "QMI cooling instance %#x failed: %d\n",
			tmd->id, ret);
}

static void qmi_tmd_cleanup(struct qmi_tmd_driver *driver)
{
	struct qmi_cooling_device *qdev;
	unsigned int i;

	/* proc_remove waits for active writers before any cdev is removed. */
	proc_remove(driver->horae_entry);
	for (i = 0; i < driver->count; i++) {
		struct qmi_tmd_instance *tmd = &driver->instances[i];

		thermal_qmi_stop(&tmd->client);
		list_for_each_entry(qdev, &tmd->cdevs, node) {
			if (qdev->cdev)
				thermal_cooling_device_unregister(qdev->cdev);
			of_node_put(qdev->np);
		}
	}
}

static int of_get_qmi_tmd_platform_data(struct qmi_tmd_driver *driver)
{
	struct device *dev = driver->dev;
	struct qmi_tmd_instance *tmd;
	struct qmi_cooling_device *qdev;
	int count, i, ret;

	count = of_get_available_child_count(dev->of_node);
	if (!count)
		return -EINVAL;
	driver->instances = devm_kcalloc(dev, count, sizeof(*tmd), GFP_KERNEL);
	if (!driver->instances)
		return -ENOMEM;

	for_each_available_child_of_node_scoped(dev->of_node, np) {
		tmd = &driver->instances[driver->count++];
		tmd->driver = driver;
		INIT_LIST_HEAD(&tmd->cdevs);
		thermal_qmi_init(&tmd->client, qmi_tmd_svc_arrive);
		ret = of_property_read_u32(np, "qcom,instance-id", &tmd->id);
		if (ret)
			return ret;
		for_each_available_child_of_node_scoped(np, child) {
			const char *name;

			ret = of_property_read_string(child, "qcom,qmi-dev-name", &name);
			if (ret)
				return ret;
			for (i = 0; i < ARRAY_SIZE(device_clients); i++) {
				if (!strcmp(device_clients[i], name))
					break;
			}
			if (i == ARRAY_SIZE(device_clients))
				return dev_err_probe(dev, -EINVAL,
						     "Unknown QMI cooling device %s\n", name);
			qdev = devm_kzalloc(dev, sizeof(*qdev), GFP_KERNEL);
			if (!qdev)
				return -ENOMEM;
			strscpy(qdev->name, child->name, sizeof(qdev->name));
			strscpy(qdev->qmi_name, name, sizeof(qdev->qmi_name));
			qdev->tmd = tmd;
			qdev->np = of_node_get(child);
			list_add_tail(&qdev->node, &tmd->cdevs);
		}
	}
	return 0;
}

static int qmi_device_probe(struct platform_device *pdev)
{
	struct qmi_tmd_driver *driver;
	unsigned int i;
	int ret;

	driver = devm_kzalloc(&pdev->dev, sizeof(*driver), GFP_KERNEL);
	if (!driver)
		return -ENOMEM;
	driver->dev = &pdev->dev;
	mutex_init(&driver->horae_lock);
	platform_set_drvdata(pdev, driver);
	ret = of_get_qmi_tmd_platform_data(driver);
	if (ret)
		goto cleanup;

	for (i = 0; i < driver->count; i++) {
		struct qmi_tmd_instance *tmd = &driver->instances[i];

		if (list_empty(&tmd->cdevs))
			continue;
		ret = qmi_handle_init(&tmd->client.handle,
			TMD_GET_MITIGATION_DEVICE_LIST_RESP_MSG_V01_MAX_MSG_LEN,
			&thermal_qmi_ops, NULL);
		if (ret)
			goto cleanup;
		tmd->client.initialized = true;
		ret = qmi_add_lookup(&tmd->client.handle, TMD_SERVICE_ID_V01,
				     TMD_SERVICE_VERS_V01, tmd->id);
		if (ret)
			goto cleanup;
	}
	driver->horae_entry = proc_create_data("horae_qmi", 0666, NULL,
					     &proc_horae_qmi_fops, driver);
	if (!driver->horae_entry) {
		ret = -ENOMEM;
		goto cleanup;
	}
	return 0;
cleanup:
	qmi_tmd_cleanup(driver);
	return ret;
}

static void qmi_device_remove(struct platform_device *pdev)
{
	qmi_tmd_cleanup(platform_get_drvdata(pdev));
}

static const struct of_device_id qmi_device_match[] = {
	{ .compatible = "qcom,qmi-cooling-devices" },
	{}
};
MODULE_DEVICE_TABLE(of, qmi_device_match);

static struct platform_driver qmi_device_driver = {
	.probe = qmi_device_probe,
	.remove = qmi_device_remove,
	.driver = {
		.name = "qmi-cooling-device",
		.of_match_table = qmi_device_match,
	},
};
module_platform_driver(qmi_device_driver);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("QTI QMI cooling device driver");
