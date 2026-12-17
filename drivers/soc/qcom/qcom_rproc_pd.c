// SPDX-License-Identifier: GPL-2.0-only
/*
 * Regulator-backed proxy Generic Power Domain provider for SM8550 Remoteproc
 * (ADSP: lcx/lmx, CDSP: cx/mxc/nsp, MPSS: cx/mss) on Linux 6.18 GKI.
 */
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/jiffies.h>
#include <linux/kobject.h>
#include <linux/limits.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/regulator/consumer.h>
#include <linux/remoteproc.h>
#include <linux/slab.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>

/* RPMH_REGULATOR_LEVEL_RETENTION = 16, NOM = 256, NOM_L1 = 320, TURBO = 384, MAX = 65535 */
#define QCOM_RPMH_LVL_RETENTION	16
#define QCOM_RPMH_LVL_NOM		256
#define QCOM_RPMH_LVL_NOM_L1		320
#define QCOM_RPMH_LVL_TURBO		384
#define QCOM_RPMH_LVL_MAX		65535

static bool boot_mpss = true;
module_param(boot_mpss, bool, 0644);
MODULE_PARM_DESC(boot_mpss, "Automatically boot MPSS remoteproc after probe");

struct qcom_rproc_pd_desc {
	const char *pd_name;
	const char *supply_name;
	int on_lvl;
};

static const struct qcom_rproc_pd_desc aston_pd_descs[] = {
	[0] = { .pd_name = "aston_rproc_lcx", .supply_name = "lcx", .on_lvl = QCOM_RPMH_LVL_TURBO  },
	[1] = { .pd_name = "aston_rproc_lmx", .supply_name = "lmx", .on_lvl = QCOM_RPMH_LVL_TURBO  },
	[2] = { .pd_name = "aston_rproc_cx",  .supply_name = "cx",  .on_lvl = QCOM_RPMH_LVL_TURBO  },
	[3] = { .pd_name = "aston_rproc_mxc", .supply_name = "mxc", .on_lvl = QCOM_RPMH_LVL_TURBO  },
	[4] = { .pd_name = "aston_rproc_nsp", .supply_name = "nsp", .on_lvl = QCOM_RPMH_LVL_TURBO  },
	[5] = { .pd_name = "aston_rproc_mss", .supply_name = "mss", .on_lvl = QCOM_RPMH_LVL_NOM_L1 },
};

struct qcom_rproc_pd {
	struct generic_pm_domain genpd;
	struct regulator *reg;
	struct device *dev;
	int on_lvl;
	bool enabled;
};

struct aston_dsp_desc {
	const char *name;
	const char *directory;
	const char *loader;
	const char *pas;
};

static const struct aston_dsp_desc aston_dsps[] = {
	{ "adsp", "boot_adsp", "qcom,adsp-loader", "qcom,sm8550-adsp-pas" },
	{ "cdsp", "boot_cdsp", "qcom,cdsp-loader", "qcom,sm8550-cdsp-pas" },
};

struct aston_dsp_boot {
	struct kobj_attribute boot;
	struct attribute *attrs[2];
	struct attribute_group group;
	const char *name;
	phandle handle;
	bool registered;
};

struct qcom_rproc_pd_priv {
	struct device *dev;
	struct genpd_onecell_data onecell;
	struct generic_pm_domain *domains[ARRAY_SIZE(aston_pd_descs)];
	struct qcom_rproc_pd pds[ARRAY_SIZE(aston_pd_descs)];
	struct delayed_work mpss_work;
	struct aston_dsp_boot dsps[ARRAY_SIZE(aston_dsps)];
};

/*
 * Android asks for boot=1 from early-boot and (ADSP only) charger mode.
 * SM8550 PAS already owns auto-boot. A second rproc_boot() would acquire a
 * power reference even on an already running DSP. Confirm that the requested
 * state has actually been reached, without taking ownership of its lifetime.
 */
static int aston_dsp_status(const struct aston_dsp_boot *dsp)
{
	struct rproc *rproc = rproc_get_by_phandle(dsp->handle);
	int ret = -EAGAIN;

	if (!rproc)
		return -EAGAIN;
	/* PAS holds this lock through firmware loading and shutdown. */
	if (!mutex_trylock(&rproc->lock))
		goto put;

	if (!rproc->auto_boot || strcmp(rproc->name, dsp->name))
		ret = -ENODEV;
	else if (rproc->state == RPROC_RUNNING && atomic_read(&rproc->power) > 0)
		ret = 0;
	else if (rproc->state != RPROC_OFFLINE)
		ret = -EIO;

	mutex_unlock(&rproc->lock);
put:
	rproc_put(rproc);
	return ret;
}

static ssize_t aston_dsp_boot_store(struct kobject *kobj, struct kobj_attribute *attr,
				    const char *buf, size_t count)
{
	struct aston_dsp_boot *dsp = container_of(attr, struct aston_dsp_boot, boot);
	unsigned long deadline = jiffies + msecs_to_jiffies(3000);
	int ret;

	if ((count != 1 && count != 2) || buf[0] != '1' ||
	    (count == 2 && buf[1] != '\n'))
		return -EINVAL;

	/* The vendor script only retries file existence, never the write. */
	for (;;) {
		ret = aston_dsp_status(dsp);
		if (ret != -EAGAIN)
			break;
		if (time_after_eq(jiffies, deadline)) {
			ret = -ETIMEDOUT;
			break;
		}
		if (msleep_interruptible(20))
			return -EINTR;
	}

	if (ret) {
		pr_warn_ratelimited("qcom_rproc_pd: %s auto-boot check failed: %d\n",
				    dsp->name, ret);
		return ret;
	}
	pr_info_ratelimited("qcom_rproc_pd: %s auto-boot confirmed\n", dsp->name);
	return count;
}

static int aston_dsp_boot_register(struct aston_dsp_boot *dsp,
				   const struct aston_dsp_desc *desc,
				   struct device_node *provider)
{
	struct device_node *loader, *pas;
	struct of_phandle_args pd;
	struct kernfs_node *existing;
	int ret = -ENODEV;

	loader = of_find_compatible_node(NULL, NULL, desc->loader);
	if (!of_device_is_available(loader)) {
		of_node_put(loader);
		return -ENODEV;
	}
	pas = of_parse_phandle(loader, "qcom,rproc-handle", 0);
	of_node_put(loader);
	if (!of_device_is_available(pas) || !pas->phandle ||
	    !of_device_is_compatible(pas, desc->pas))
		goto put_pas;
	if (of_parse_phandle_with_args(pas, "power-domains", "#power-domain-cells", 0, &pd))
		goto put_pas;
	if (pd.np == provider) {
		dsp->handle = pas->phandle;
		ret = 0;
	}
	of_node_put(pd.np);
put_pas:
	of_node_put(pas);
	if (ret)
		return ret;

	/* Never replace or remove a directory owned by a native loader. */
	existing = sysfs_get_dirent(kernel_kobj->sd, desc->directory);
	if (existing) {
		sysfs_put(existing);
		return -EEXIST;
	}

	dsp->name = desc->name;
	sysfs_attr_init(&dsp->boot.attr);
	dsp->boot.attr.name = "boot";
	dsp->boot.attr.mode = 0200;
	dsp->boot.store = aston_dsp_boot_store;
	dsp->attrs[0] = &dsp->boot.attr;
	dsp->group.attrs = dsp->attrs;
	dsp->group.name = desc->directory;
	ret = sysfs_create_group(kernel_kobj, &dsp->group);
	dsp->registered = !ret;
	return ret;
}

static int qcom_rproc_pd_power_on(struct generic_pm_domain *domain)
{
	struct qcom_rproc_pd *pd = container_of(domain, struct qcom_rproc_pd, genpd);
	int ret;

	ret = regulator_set_voltage(pd->reg, pd->on_lvl, QCOM_RPMH_LVL_MAX);
	if (ret && pd->on_lvl > QCOM_RPMH_LVL_NOM)
		ret = regulator_set_voltage(pd->reg, QCOM_RPMH_LVL_NOM, QCOM_RPMH_LVL_MAX);
	if (ret && pd->on_lvl > QCOM_RPMH_LVL_RETENTION)
		ret = regulator_set_voltage(pd->reg, QCOM_RPMH_LVL_RETENTION, QCOM_RPMH_LVL_MAX);
	if (ret) {
		dev_err(pd->dev, "%s: set_voltage %d failed: %d\n", domain->name, pd->on_lvl, ret);
		return ret;
	}

	if (!pd->enabled) {
		ret = regulator_enable(pd->reg);
		if (ret) {
			dev_err(pd->dev, "%s: regulator_enable failed: %d\n", domain->name, ret);
			regulator_set_voltage(pd->reg, QCOM_RPMH_LVL_RETENTION, QCOM_RPMH_LVL_MAX);
			return ret;
		}
		pd->enabled = true;
	}

	return 0;
}

static int qcom_rproc_pd_power_off(struct generic_pm_domain *domain)
{
	struct qcom_rproc_pd *pd = container_of(domain, struct qcom_rproc_pd, genpd);

	if (pd->enabled) {
		regulator_disable(pd->reg);
		pd->enabled = false;
	}
	regulator_set_voltage(pd->reg, QCOM_RPMH_LVL_RETENTION, QCOM_RPMH_LVL_MAX);
	return 0;
}

static void aston_mpss_boot_work(struct work_struct *work)
{
	struct qcom_rproc_pd_priv *priv =
		container_of(to_delayed_work(work), struct qcom_rproc_pd_priv, mpss_work);
	struct device_node *np;
	struct rproc *rproc;
	int ret;

	if (!boot_mpss)
		return;

	np = of_find_compatible_node(NULL, NULL, "qcom,sm8550-mpss-pas");
	if (!np) {
		dev_warn(priv->dev, "mpss node not found\n");
		return;
	}

	rproc = rproc_get_by_phandle(np->phandle);
	of_node_put(np);
	if (!rproc) {
		dev_info(priv->dev, "mpss rproc not ready yet, retrying in 2s\n");
		schedule_delayed_work(&priv->mpss_work, msecs_to_jiffies(2000));
		return;
	}

	if (READ_ONCE(rproc->state) == RPROC_OFFLINE) {
		dev_info(priv->dev, "booting MPSS remoteproc (%s)...\n", rproc->name);
		ret = rproc_boot(rproc);
		dev_info(priv->dev, "MPSS rproc_boot returned %d (state=%d)\n",
			 ret, READ_ONCE(rproc->state));
	}
	rproc_put(rproc);
}

static int qcom_rproc_pd_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct qcom_rproc_pd_priv *priv;
	size_t i;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->dev = dev;
	INIT_DELAYED_WORK(&priv->mpss_work, aston_mpss_boot_work);

	for (i = 0; i < ARRAY_SIZE(aston_pd_descs); i++) {
		struct qcom_rproc_pd *pd = &priv->pds[i];

		pd->dev = dev;
		pd->on_lvl = aston_pd_descs[i].on_lvl;
		pd->reg = devm_regulator_get(dev, aston_pd_descs[i].supply_name);
		if (IS_ERR(pd->reg))
			return dev_err_probe(dev, PTR_ERR(pd->reg),
					     "failed to get %s supply\n",
					     aston_pd_descs[i].supply_name);

		pd->genpd.name = aston_pd_descs[i].pd_name;
		pd->genpd.power_on = qcom_rproc_pd_power_on;
		pd->genpd.power_off = qcom_rproc_pd_power_off;

		/*
		 * Pre-enable CX (2) and MSS (5) before PAS load so TZ PIL init
		 * has active VDD_CX / VDD_MODEM rails during qcom_pas_load().
		 */
		if (i == 2 || i == 5) {
			ret = qcom_rproc_pd_power_on(&pd->genpd);
			if (ret)
				return dev_err_probe(dev, ret, "pre-power %s failed\n",
						     pd->genpd.name);
			ret = pm_genpd_init(&pd->genpd, NULL, false);
		} else {
			ret = pm_genpd_init(&pd->genpd, NULL, true);
		}
		if (ret)
			return dev_err_probe(dev, ret, "pm_genpd_init %s failed\n",
					     pd->genpd.name);

		priv->domains[i] = &pd->genpd;
	}

	priv->onecell.domains = priv->domains;
	priv->onecell.num_domains = ARRAY_SIZE(aston_pd_descs);

	/*
	 * MPSS TZ PIL (0x26 / 0x04) requires metadata buffers below 4 GB.
	 * Attach qcom,scm to the 32-bit system_cma pool and set a 32-bit
	 * coherent DMA mask before remoteproc deferred probes run.
	 */
	{
		struct device_node *scm_np = of_find_compatible_node(NULL, NULL, "qcom,scm");

		if (scm_np) {
			struct platform_device *scm_pdev = of_find_device_by_node(scm_np);

			if (scm_pdev) {
				int r1 = of_reserved_mem_device_init_by_idx(&scm_pdev->dev,
									    scm_np, 0);
				int r2 = dma_set_mask_and_coherent(&scm_pdev->dev,
								   DMA_BIT_MASK(32));
				dev_info(dev, "qcom,scm 32-bit CMA setup: rmem=%d mask=%d\n",
					 r1, r2);
				put_device(&scm_pdev->dev);
			}
			of_node_put(scm_np);
		}
	}

	ret = of_genpd_add_provider_onecell(dev->of_node, &priv->onecell);
	if (ret)
		return dev_err_probe(dev, ret, "of_genpd_add_provider_onecell failed\n");

	platform_set_drvdata(pdev, priv);
	dev_info(dev, "registered %zu proxy power domains for ADSP/CDSP/MPSS\n",
		 ARRAY_SIZE(aston_pd_descs));

	if (boot_mpss)
		schedule_delayed_work(&priv->mpss_work, msecs_to_jiffies(2500));

	/* Optional legacy ABI failures must not break the domain provider. */
	for (i = 0; i < ARRAY_SIZE(aston_dsps); i++) {
		ret = aston_dsp_boot_register(&priv->dsps[i], &aston_dsps[i], dev->of_node);
		if (ret && ret != -ENODEV && ret != -EEXIST)
			dev_warn(dev, "%s boot attribute failed: %d\n", aston_dsps[i].name, ret);
	}

	return 0;
}

static void qcom_rproc_pd_remove(struct platform_device *pdev)
{
	struct qcom_rproc_pd_priv *priv = platform_get_drvdata(pdev);
	size_t i;

	for (i = ARRAY_SIZE(aston_dsps); i > 0; i--)
		if (priv->dsps[i - 1].registered)
			sysfs_remove_group(kernel_kobj, &priv->dsps[i - 1].group);
	cancel_delayed_work_sync(&priv->mpss_work);
	of_genpd_del_provider(pdev->dev.of_node);
}

static const struct of_device_id qcom_rproc_pd_match[] = {
	{ .compatible = "qcom,aston-rproc-pds" },
	{ }
};
MODULE_DEVICE_TABLE(of, qcom_rproc_pd_match);

static struct platform_driver qcom_rproc_pd_driver = {
	.probe = qcom_rproc_pd_probe,
	.remove = qcom_rproc_pd_remove,
	.driver = {
		.name = "qcom_rproc_pd",
		.of_match_table = qcom_rproc_pd_match,
	},
};
module_platform_driver(qcom_rproc_pd_driver);

MODULE_DESCRIPTION("Aston SM8550 Remoteproc Proxy GenPD Provider");
MODULE_LICENSE("GPL");
