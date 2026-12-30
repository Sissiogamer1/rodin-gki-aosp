// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2026 Sissiogamer1 <sissiogamer1@proton.me>
 *
 * Charging bypass for MediaTek MT6899 (rodin/klee).
 *
 * The driver pauses battery charging through the vendor charger's
 * navigation pause and lowers the primary charger input voltage limit
 * while the pause is active. This is a software charge pause, not a
 * physical disconnect of the battery.
 */
#include <linux/bitops.h>
#include <linux/charging_bypass.h>
#include <linux/device.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>

#define SMART_CHG_CHARGING	BIT(0)
#define SMART_CHG_NAV		BIT(1)

#define MIVR_BOOST_MV		4200
#define MIVR_MONITOR_MS		200
#define VBUS_MIN_MV		4200
#define VBUS_MAX_MV		6000
#define NEUTRAL_CURRENT_UA	100000
#define NEUTRAL_TIME		(3 * HZ)
#define SAMPLE_GAP		(2 * HZ)
#define ATTACH_RETRIES		60
#define ATTACH_INTERVAL		(2 * HZ)

struct charging_bypass {
	struct mutex lock;
	struct power_supply *battery;
	struct delayed_work monitor_work;
	struct delayed_work attach_work;

	bool requested;
	bool owned;
	bool active;
	bool mivr_saved;
	bool mivr_boosted;
	int saved_mivr;
	int last_error;
	int mivr_error;
	int attach_attempts;

	unsigned long neutral_since;
	unsigned long last_sample;
};

static struct charging_bypass bypass;

static int bypass_read_mivr(int *mv)
{
	int ret;

	ret = charging_supply_read(CHARGING_SUPPLY_MIVR, mv);
	if (ret)
		return ret;

	return *mv > 0 ? 0 : -EINVAL;
}

static int bypass_write_mivr(int mv)
{
	int ret, check;

	ret = charging_supply_set_mivr(mv);
	if (ret)
		return ret;

	ret = bypass_read_mivr(&check);
	if (ret)
		return ret;

	return check == mv ? 0 : -EIO;
}

static int bypass_boost_mivr(void)
{
	int cur, ret;

	if (!bypass.mivr_saved) {
		ret = bypass_read_mivr(&cur);
		if (ret)
			return ret;
		if (cur < CHARGING_SUPPLY_MIVR_MIN_MV ||
		    cur > CHARGING_SUPPLY_MIVR_MAX_MV)
			return -ERANGE;
		bypass.saved_mivr = cur;
		bypass.mivr_saved = true;
	}

	/*
	 * The vendor resets MIVR periodically without necessarily updating
	 * the cached sysfs value, so reassert the limit on every pass. Restore
	 * must know we touched it.
	 */
	ret = charging_supply_set_mivr(MIVR_BOOST_MV);
	if (ret)
		return ret;

	bypass.mivr_boosted = true;

	ret = bypass_read_mivr(&cur);
	if (ret)
		return ret;

	return cur == MIVR_BOOST_MV ? 0 : -EIO;
}

static void bypass_restore_mivr(void)
{
	int ret;

	if (!bypass.mivr_saved) {
		bypass.mivr_error = 0;
		return;
	}

	if (bypass.mivr_boosted) {
		ret = bypass_write_mivr(bypass.saved_mivr);
		if (ret) {
			bypass.mivr_error = ret;
			return;
		}
	}

	bypass.mivr_saved = false;
	bypass.mivr_boosted = false;
	bypass.saved_mivr = 0;
	bypass.mivr_error = 0;
}

static int bypass_write_pause(bool enable)
{
	int state, ret;

	ret = charging_supply_set_nav_pause(enable);
	if (ret)
		return ret;

	ret = charging_supply_read(CHARGING_SUPPLY_SMART_CHG, &state);
	if (ret)
		return ret;

	if ((state & SMART_CHG_CHARGING) ||
	    !!(state & SMART_CHG_NAV) != enable)
		return -EIO;

	return 0;
}

static void bypass_rollback_enable(void)
{
	int state;

	if (!bypass_write_pause(false)) {
		bypass.owned = false;
		bypass_restore_mivr();
		return;
	}

	if (!charging_supply_read(CHARGING_SUPPLY_SMART_CHG, &state)) {
		bypass.owned = state & SMART_CHG_NAV;
		if (!bypass.owned)
			bypass_restore_mivr();
	} else {
		/* Keep ownership so a later disable can release the pause. */
		bypass.owned = true;
	}
}

static int bypass_apply_locked(bool enable)
{
	int state, ret;

	ret = charging_supply_read(CHARGING_SUPPLY_SMART_CHG, &state);
	if (ret)
		return ret;

	if (enable) {
		if (!bypass.owned && (state & SMART_CHG_NAV))
			return -EBUSY;

		if (!bypass.owned || !(state & SMART_CHG_NAV)) {
			ret = bypass_write_pause(true);
			if (ret) {
				bypass_rollback_enable();
				return ret;
			}
			bypass.owned = true;
		}

		bypass.mivr_error = bypass_boost_mivr();
		return 0;
	}

	if (!bypass.owned) {
		bypass_restore_mivr();
		return 0;
	}

	ret = bypass_write_pause(false);
	if (ret)
		return ret;

	bypass.owned = false;
	bypass_restore_mivr();
	return 0;
}

static int bypass_read_battery_current(int *battery_current)
{
	struct power_supply *bms;
	union power_supply_propval prop;
	int ret;

	bms = power_supply_get_by_name("bms");
	if (!bms)
		return -ENODEV;

	ret = power_supply_get_property(bms, POWER_SUPPLY_PROP_CURRENT_NOW,
					&prop);
	power_supply_put(bms);
	if (!ret)
		*battery_current = prop.intval;
	return ret;
}

static void bypass_update_active_locked(void)
{
	int cp, online, suspended, vbus, battery_current, ret;

	ret = charging_supply_read(CHARGING_SUPPLY_CP_RUN_STATE, &cp);
	if (ret)
		goto inactive;
	ret = charging_supply_read(CHARGING_SUPPLY_USB_ONLINE, &online);
	if (ret)
		goto inactive;
	ret = charging_supply_read(CHARGING_SUPPLY_USB_SUSPEND, &suspended);
	if (ret)
		goto inactive;
	ret = charging_supply_read(CHARGING_SUPPLY_VBUS, &vbus);
	if (ret || cp || !online || suspended ||
	    vbus < VBUS_MIN_MV || vbus > VBUS_MAX_MV)
		goto inactive;
	ret = bypass_read_battery_current(&battery_current);
	if (ret)
		goto inactive;

	if (bypass.last_sample &&
	    time_after(jiffies, bypass.last_sample + SAMPLE_GAP)) {
		bypass.neutral_since = 0;
		bypass.active = false;
	}
	bypass.last_sample = jiffies;

	if (battery_current >= -NEUTRAL_CURRENT_UA &&
	    battery_current <= NEUTRAL_CURRENT_UA) {
		if (!bypass.neutral_since)
			bypass.neutral_since = jiffies;
		if (time_after_eq(jiffies,
				  bypass.neutral_since + NEUTRAL_TIME))
			bypass.active = true;
	} else {
		bypass.neutral_since = 0;
		bypass.active = false;
	}
	return;

inactive:
	bypass.neutral_since = 0;
	bypass.last_sample = jiffies;
	bypass.active = false;
}

static void bypass_monitor(struct work_struct *work)
{
	bool reschedule = false;
	int state, ret;

	mutex_lock(&bypass.lock);
	if (!bypass.owned)
		goto out;

	ret = charging_supply_read(CHARGING_SUPPLY_SMART_CHG, &state);
	if (ret) {
		bypass.mivr_error = ret;
		bypass.neutral_since = 0;
		bypass.active = false;
		reschedule = true;
		goto out;
	}

	if (!(state & SMART_CHG_NAV)) {
		/* The pause was cleared externally; stop boosting MIVR. */
		bypass.owned = false;
		bypass.neutral_since = 0;
		bypass.last_sample = 0;
		bypass.active = false;
		bypass_restore_mivr();
		goto out;
	}

	bypass.mivr_error = bypass_boost_mivr();
	bypass_update_active_locked();
	reschedule = true;

out:
	mutex_unlock(&bypass.lock);
	if (reschedule)
		schedule_delayed_work(&bypass.monitor_work,
				      msecs_to_jiffies(MIVR_MONITOR_MS));
}

static ssize_t bypass_charging_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	bool enabled = false;
	int state, ret;

	mutex_lock(&bypass.lock);
	ret = charging_supply_read(CHARGING_SUPPLY_SMART_CHG, &state);
	if (!ret)
		enabled = bypass.owned && (state & SMART_CHG_NAV);
	mutex_unlock(&bypass.lock);

	return ret ? ret : sysfs_emit(buf, "%d\n", enabled);
}

static ssize_t bypass_charging_store(struct device *dev,
				     struct device_attribute *attr,
				     const char *buf, size_t count)
{
	bool enable, start_monitor = false;
	int ret;

	ret = kstrtobool(buf, &enable);
	if (ret)
		return ret;

	mutex_lock(&bypass.lock);
	bypass.requested = enable;
	ret = bypass_apply_locked(enable);
	bypass.last_error = ret;
	bypass.neutral_since = 0;
	bypass.last_sample = 0;
	bypass.active = false;
	if (bypass.owned)
		start_monitor = true;
	mutex_unlock(&bypass.lock);

	if (start_monitor)
		mod_delayed_work(system_wq, &bypass.monitor_work,
				 msecs_to_jiffies(MIVR_MONITOR_MS));
	if (!ret && bypass.battery)
		power_supply_changed(bypass.battery);

	return ret ? ret : count;
}
static DEVICE_ATTR_RW(bypass_charging);
static struct device_attribute dev_attr_bypass_charge =
	__ATTR(bypass_charge, 0644, bypass_charging_show, bypass_charging_store);

static ssize_t bypass_charging_supported_show(struct device *dev,
					      struct device_attribute *attr,
					      char *buf)
{
	int value, ret;

	mutex_lock(&bypass.lock);
	ret = charging_supply_read(CHARGING_SUPPLY_SMART_CHG, &value);
	if (!ret)
		ret = charging_supply_read(CHARGING_SUPPLY_CP_RUN_STATE,
					   &value);
	mutex_unlock(&bypass.lock);
	return sysfs_emit(buf, "%d\n", !ret);
}
static DEVICE_ATTR_RO(bypass_charging_supported);

static ssize_t bypass_charging_active_show(struct device *dev,
					   struct device_attribute *attr,
					   char *buf)
{
	ssize_t ret;

	mutex_lock(&bypass.lock);
	ret = sysfs_emit(buf, "%d\n", bypass.active ? 1 : 0);
	mutex_unlock(&bypass.lock);
	return ret;
}
static DEVICE_ATTR_RO(bypass_charging_active);

static ssize_t bypass_charging_diagnostics_show(struct device *dev,
						struct device_attribute *attr,
						char *buf)
{
	ssize_t ret;

	mutex_lock(&bypass.lock);
	ret = sysfs_emit(buf,
		"api=3 backend=smart-chg-pause owned=%d last_error=%d requested=%d mivr_boosted=%d saved_mivr=%d mivr_error=%d evidence=battery-neutral-observation\n",
		bypass.owned, bypass.last_error, bypass.requested,
		bypass.mivr_boosted, bypass.saved_mivr, bypass.mivr_error);
	mutex_unlock(&bypass.lock);
	return ret;
}
static DEVICE_ATTR_RO(bypass_charging_diagnostics);

static struct attribute *bypass_charging_attrs[] = {
	&dev_attr_bypass_charging.attr,
	&dev_attr_bypass_charge.attr,
	&dev_attr_bypass_charging_supported.attr,
	&dev_attr_bypass_charging_active.attr,
	&dev_attr_bypass_charging_diagnostics.attr,
	NULL,
};

static const struct attribute_group bypass_charging_group = {
	.attrs = bypass_charging_attrs,
};

static void bypass_attach(struct work_struct *work)
{
	struct power_supply *psy;
	int ret;

	psy = power_supply_get_by_name("battery");
	if (!psy) {
		if (bypass.attach_attempts++ >= ATTACH_RETRIES) {
			pr_warn("charging_bypass: battery supply not found\n");
			return;
		}
		schedule_delayed_work(&bypass.attach_work, ATTACH_INTERVAL);
		return;
	}

	bypass.battery = psy;
	ret = sysfs_create_group(&psy->dev.kobj, &bypass_charging_group);
	if (ret) {
		bypass.battery = NULL;
		power_supply_put(psy);
		pr_err("charging_bypass: failed to create sysfs group: %d\n",
		       ret);
	}
}

static int __init charging_bypass_init(void)
{
	if (!of_machine_is_compatible("mediatek,MT6899"))
		return -ENODEV;

	mutex_init(&bypass.lock);
	INIT_DELAYED_WORK(&bypass.monitor_work, bypass_monitor);
	INIT_DELAYED_WORK(&bypass.attach_work, bypass_attach);
	schedule_delayed_work(&bypass.attach_work, 0);
	return 0;
}
module_init(charging_bypass_init);

MODULE_DESCRIPTION("MT6899 charging bypass using the vendor charge pause");
MODULE_LICENSE("GPL");
