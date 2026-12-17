/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __QTI_THERMAL_ZONE_INTERNAL_H
#define __QTI_THERMAL_ZONE_INTERNAL_H

#include <linux/slab.h>
#include <linux/thermal.h>

struct thermal_zone_of_device_ops {
	int (*get_temp)(void *, int *);
	int (*get_trend)(void *, int, enum thermal_trend *);
	int (*set_trips)(void *, int, int);
	int (*set_emul_temp)(void *, int);
	int (*set_trip_temp)(void *, int, int);
	int (*change_mode)(void *, enum thermal_device_mode);
};

struct __k618_tz_of_wrap {
	void *orig_data;
	const struct thermal_zone_of_device_ops *of_ops;
	struct thermal_zone_device_ops tz_ops;
};

static inline int __k618_tz_of_get_temp(struct thermal_zone_device *tz, int *temp)
{
	struct __k618_tz_of_wrap *w = thermal_zone_device_priv(tz);

	return (w && w->of_ops && w->of_ops->get_temp) ? w->of_ops->get_temp(w->orig_data, temp) : -EINVAL;
}

static inline int __k618_tz_of_set_trips(struct thermal_zone_device *tz, int low, int high)
{
	struct __k618_tz_of_wrap *w = thermal_zone_device_priv(tz);

	return (w && w->of_ops && w->of_ops->set_trips) ? w->of_ops->set_trips(w->orig_data, low, high) : 0;
}

static inline int __k618_tz_of_get_trend(struct thermal_zone_device *tz,
					 const struct thermal_trip *trip,
					 enum thermal_trend *trend)
{
	struct __k618_tz_of_wrap *w = thermal_zone_device_priv(tz);

	return (w && w->of_ops && w->of_ops->get_trend) ? w->of_ops->get_trend(w->orig_data, 0, trend) : -EINVAL;
}

static inline int __k618_tz_of_change_mode(struct thermal_zone_device *tz, enum thermal_device_mode mode)
{
	struct __k618_tz_of_wrap *w = thermal_zone_device_priv(tz);

	return (w && w->of_ops && w->of_ops->change_mode) ? w->of_ops->change_mode(w->orig_data, mode) : 0;
}

static inline struct thermal_zone_device *
devm_thermal_zone_of_sensor_register(struct device *dev, int sensor_id, void *data,
				     const struct thermal_zone_of_device_ops *ops)
{
	struct __k618_tz_of_wrap *w;

	if (!ops)
		return ERR_PTR(-EINVAL);
	w = devm_kzalloc(dev, sizeof(*w), GFP_KERNEL);
	if (!w)
		return ERR_PTR(-ENOMEM);
	w->orig_data = data;
	w->of_ops = ops;
	if (ops->get_temp)
		w->tz_ops.get_temp = __k618_tz_of_get_temp;
	if (ops->set_trips)
		w->tz_ops.set_trips = __k618_tz_of_set_trips;
	if (ops->get_trend)
		w->tz_ops.get_trend = __k618_tz_of_get_trend;
	if (ops->change_mode)
		w->tz_ops.change_mode = __k618_tz_of_change_mode;
	return devm_thermal_of_zone_register(dev, sensor_id, w, &w->tz_ops);
}

static inline struct thermal_zone_device *
thermal_zone_of_sensor_register(struct device *dev, int sensor_id, void *data,
				const struct thermal_zone_of_device_ops *ops)
{
	return devm_thermal_zone_of_sensor_register(dev, sensor_id, data, ops);
}

static inline void thermal_zone_of_sensor_unregister(struct device *dev,
						     struct thermal_zone_device *tzd)
{
	if (tzd && !IS_ERR(tzd))
		devm_thermal_of_zone_unregister(dev, tzd);
}

static inline int qti_tz_change_mode(struct thermal_zone_device *tz, enum thermal_device_mode mode)
{
	(void)tz;
	(void)mode;
	return 0;
}

static inline void thermal_vendor_hooks_init(void) {}
static inline void thermal_vendor_hooks_exit(void) {}

#endif /* __QTI_THERMAL_ZONE_INTERNAL_H */
