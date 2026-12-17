/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OPLUS_BOOT_H
#define _OPLUS_BOOT_H

#include <linux/string.h>
#include <linux/types.h>

enum {
	MSM_BOOT_MODE__NORMAL,
	MSM_BOOT_MODE__FASTBOOT,
	MSM_BOOT_MODE__RECOVERY,
	MSM_BOOT_MODE__FACTORY,
	MSM_BOOT_MODE__RF,
	MSM_BOOT_MODE__WLAN,
	MSM_BOOT_MODE__MOS,
	MSM_BOOT_MODE__CHARGE,
	MSM_BOOT_MODE__SILENCE,
	MSM_BOOT_MODE__SAU,
	MSM_BOOT_MODE__AGING = 998,
	MSM_BOOT_MODE__SAFE = 999,
};

extern char oplus_ftm_mode[];
extern char bootmode[];

static inline int get_boot_mode(void)
{
	if (!strcmp(oplus_ftm_mode, "factory2"))
		return MSM_BOOT_MODE__FACTORY;
	if (!strcmp(oplus_ftm_mode, "ftmwifi"))
		return MSM_BOOT_MODE__WLAN;
	if (!strcmp(oplus_ftm_mode, "ftmmos"))
		return MSM_BOOT_MODE__MOS;
	if (!strcmp(oplus_ftm_mode, "ftmrf"))
		return MSM_BOOT_MODE__RF;
	if (!strcmp(oplus_ftm_mode, "ftmrecovery"))
		return MSM_BOOT_MODE__RECOVERY;
	if (!strcmp(oplus_ftm_mode, "ftmsilence"))
		return MSM_BOOT_MODE__SILENCE;
	if (!strcmp(oplus_ftm_mode, "ftmsau"))
		return MSM_BOOT_MODE__SAU;
	if (!strcmp(oplus_ftm_mode, "ftmaging"))
		return MSM_BOOT_MODE__AGING;
	if (!strcmp(oplus_ftm_mode, "ftmsafe"))
		return MSM_BOOT_MODE__SAFE;
	if (!strcmp(bootmode, "charger"))
		return MSM_BOOT_MODE__CHARGE;
	return MSM_BOOT_MODE__NORMAL;
}

static inline bool qpnp_is_power_off_charging(void)
{
	return !strcmp(bootmode, "charger");
}

static inline bool qpnp_is_charger_reboot(void)
{
	return false;
}

static inline bool op_is_monitorable_boot(void)
{
	if (get_boot_mode() != MSM_BOOT_MODE__NORMAL)
		return false;
	return !strcmp(bootmode, "normal") || !strcmp(bootmode, "reboot") ||
	       !strcmp(bootmode, "kernel") || !strcmp(bootmode, "rtc");
}

extern int phx_is_normal_mode(void);
extern int phx_is_userdebug(void);
extern int phx_is_boot_from_normal(void);

#endif /* _OPLUS_BOOT_H */
