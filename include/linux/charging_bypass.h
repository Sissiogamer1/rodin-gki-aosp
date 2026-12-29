/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2026 Sissiogamer1 <sissiogamer1@proton.me>
 *
 * Internal interface between the rodin/klee charging bypass driver and the
 * sysfs accessor. Built-in only; nothing here is exported to modules.
 */
#ifndef _LINUX_CHARGING_BYPASS_H
#define _LINUX_CHARGING_BYPASS_H

#include <linux/types.h>

#define CHARGING_SUPPLY_MIVR_MIN_MV	3900
#define CHARGING_SUPPLY_MIVR_MAX_MV	4600

enum charging_supply_attr {
	CHARGING_SUPPLY_SMART_CHG,
	CHARGING_SUPPLY_CP_RUN_STATE,
	CHARGING_SUPPLY_USB_ONLINE,
	CHARGING_SUPPLY_USB_SUSPEND,
	CHARGING_SUPPLY_VBUS,
	CHARGING_SUPPLY_MIVR,
};

int charging_supply_read(enum charging_supply_attr attr, int *value);
int charging_supply_set_nav_pause(bool pause);
int charging_supply_set_mivr(int millivolts);

#endif /* _LINUX_CHARGING_BYPASS_H */
