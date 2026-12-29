// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2026 Sissiogamer1 <sissiogamer1@proton.me>
 *
 * Access to the vendor power supply attributes used by the charging
 * bypass driver. These values are exposed as custom sysfs attributes by
 * the vendor charger modules rather than as power_supply properties.
 */
#include <linux/charging_bypass.h>
#include <linux/gfp.h>
#include <linux/kernel.h>
#include <linux/kernfs.h>
#include <linux/kobject.h>
#include <linux/kstrtox.h>
#include <linux/mm.h>
#include <linux/power_supply.h>
#include <linux/sprintf.h>
#include <linux/string.h>
#include <linux/sysfs.h>

#include "sysfs.h"
#include "../kernfs/kernfs-internal.h"

static const struct {
	const char *supply;
	const char *attr;
} charging_supply_attrs[] = {
	[CHARGING_SUPPLY_SMART_CHG]	= { "battery", "smart_chg" },
	[CHARGING_SUPPLY_CP_RUN_STATE]	= { "usb", "cp_sm_run_state" },
	[CHARGING_SUPPLY_USB_ONLINE]	= { "usb", "online" },
	[CHARGING_SUPPLY_USB_SUSPEND]	= { "usb", "input_suspend" },
	[CHARGING_SUPPLY_VBUS]		= { "usb", "pmic_vbus" },
	[CHARGING_SUPPLY_MIVR]		= { "primary_chg", "input_voltage_limit" },
};

static int charging_supply_call(const char *supply, const char *attr,
				const char *write_buf, size_t write_len,
				int *value)
{
	struct power_supply *psy;
	struct kernfs_node *kn, *parent;
	struct kobject *kobj;
	const struct sysfs_ops *ops;
	char *buf;
	ssize_t len;
	int ret;

	psy = power_supply_get_by_name(supply);
	if (!psy)
		return -ENODEV;
	kobj = &psy->dev.kobj;

	/*
	 * device_del() can remove the sysfs tree while the power supply
	 * reference is still held. Take the parent reference while
	 * synchronizing with sysfs_remove_dir().
	 */
	spin_lock(&sysfs_symlink_target_lock);
	parent = kobj->sd;
	if (parent)
		kernfs_get(parent);
	spin_unlock(&sysfs_symlink_target_lock);
	if (!parent) {
		ret = -ENODEV;
		goto out_psy;
	}

	kn = sysfs_get_dirent(parent, attr);
	kernfs_put(parent);
	if (!kn) {
		ret = -ENOENT;
		goto out_psy;
	}
	if (!kernfs_get_active(kn)) {
		ret = -ENODEV;
		goto out_kn;
	}

	ops = kobj->ktype ? kobj->ktype->sysfs_ops : NULL;
	if (kernfs_type(kn) != KERNFS_FILE || !kn->parent ||
	    kn->parent->priv != kobj || !kn->priv || !ops) {
		ret = -EOPNOTSUPP;
		goto out_active;
	}

	if (write_buf) {
		if (!ops->store || !(kn->mode & 0200)) {
			ret = -EACCES;
			goto out_active;
		}
		len = ops->store(kobj, kn->priv, write_buf, write_len);
		if (len < 0)
			ret = len;
		else
			ret = len == write_len ? 0 : -EIO;
	} else if (!value) {
		ret = -EINVAL;
	} else if (!ops->show || !(kn->mode & 0400)) {
		ret = -EACCES;
	} else {
		buf = (char *)get_zeroed_page(GFP_KERNEL);
		if (!buf) {
			ret = -ENOMEM;
			goto out_active;
		}
		len = ops->show(kobj, kn->priv, buf);
		if (len <= 0)
			ret = len ? len : -EIO;
		else if (len >= PAGE_SIZE)
			ret = -EOVERFLOW;
		else
			ret = kstrtoint(buf, 0, value);
		free_page((unsigned long)buf);
	}

out_active:
	kernfs_put_active(kn);
out_kn:
	kernfs_put(kn);
out_psy:
	power_supply_put(psy);
	return ret;
}

int charging_supply_read(enum charging_supply_attr attr, int *value)
{
	if ((unsigned int)attr >= ARRAY_SIZE(charging_supply_attrs) ||
	    !charging_supply_attrs[attr].supply)
		return -EINVAL;

	return charging_supply_call(charging_supply_attrs[attr].supply,
				    charging_supply_attrs[attr].attr,
				    NULL, 0, value);
}

int charging_supply_set_nav_pause(bool pause)
{
	return charging_supply_call("battery", "smart_chg",
				    pause ? "3\n" : "2\n", 2, NULL);
}

int charging_supply_set_mivr(int millivolts)
{
	char buf[16];
	int len;

	if (millivolts < CHARGING_SUPPLY_MIVR_MIN_MV ||
	    millivolts > CHARGING_SUPPLY_MIVR_MAX_MV)
		return -EINVAL;

	len = scnprintf(buf, sizeof(buf), "%d\n", millivolts);
	return charging_supply_call("primary_chg", "input_voltage_limit",
				    buf, len, NULL);
}
