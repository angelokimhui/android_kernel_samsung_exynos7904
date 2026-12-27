/* Copyright (c) 2012-2016, The Linux Foundation. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 and
 * only version 2 as published by the Free Software Foundation.
 *
 * EAS/WALT adaptation: redirect legacy Samsung HMP boost API + sysfs
 * interface (/sys/kernel/hmp) to the schedtune/EAS boost machinery.
 */

#include <linux/kobject.h>
#include <linux/sysfs.h>
#include <linux/timer.h>
#include <linux/jiffies.h>
#include <linux/spinlock.h>

#include "sched.h"
#include "tune.h"

unsigned int sysctl_sched_boost;

/* HMP compatibility boost state */
static DEFINE_SPINLOCK(hmp_compat_lock);
static int hmp_boost_val;
static int hmp_family_boost_val;
static int hmp_semiboost_val;
static int hmp_selective_boost_cnt;
static bool hmp_boostpulse_active;
static unsigned int hmp_boostpulse_duration_us = 1000000;
static int hmp_sysctl_boost_pct;
static struct timer_list hmp_boost_timer;
static bool hmp_timer_ready;

static int hmp_up_threshold_val = 700;
static int hmp_down_threshold_val = 256;
static int hmp_sb_up_threshold_val = 400;
static int hmp_sb_down_threshold_val = 150;
static int hmp_load_avg_period_ms_val = 16;
static int hmp_sb_load_avg_period_ms_val = 8;
static int hmp_active_down_migration_val = 1;
static int hmp_aggressive_up_val;
static int hmp_aggressive_yield_val;
static int hmp_packing_enable_val = 1;
static int hmp_packing_threshold_val = 460;

#define HMP_BOOST_SEMI_PCT	8
#define HMP_BOOST_FAMILY_PCT	15
#define HMP_BOOST_NORMAL_PCT	20
#define HMP_BOOST_SELECTIVE_PCT	20
#define HMP_BOOST_PULSE_PCT	25

static int hmp_boost_target_locked(void)
{
	int b = hmp_sysctl_boost_pct;

	if (hmp_boost_val && b < HMP_BOOST_NORMAL_PCT)
		b = HMP_BOOST_NORMAL_PCT;
	if (hmp_family_boost_val && b < HMP_BOOST_FAMILY_PCT)
		b = HMP_BOOST_FAMILY_PCT;
	if (hmp_semiboost_val && b < HMP_BOOST_SEMI_PCT)
		b = HMP_BOOST_SEMI_PCT;
	if (hmp_selective_boost_cnt > 0 && b < HMP_BOOST_SELECTIVE_PCT)
		b = HMP_BOOST_SELECTIVE_PCT;
	if (hmp_boostpulse_active && b < HMP_BOOST_PULSE_PCT)
		b = HMP_BOOST_PULSE_PCT;
	return b;
}

static void hmp_apply_boost(void)
{
	unsigned long flags;
	int b;

	spin_lock_irqsave(&hmp_compat_lock, flags);
	b = hmp_boost_target_locked();
	spin_unlock_irqrestore(&hmp_compat_lock, flags);
	schedtune_set_eas_boost(b);
}

static void hmp_boost_timer_fn(unsigned long data)
{
	unsigned long flags;

	spin_lock_irqsave(&hmp_compat_lock, flags);
	hmp_boostpulse_active = false;
	spin_unlock_irqrestore(&hmp_compat_lock, flags);
	hmp_apply_boost();
}

static bool verify_boost_params(int old_val, int new_val)
{
	return !(!!old_val == !!new_val);
}

int sched_boost_handler(struct ctl_table *table, int write,
		void __user *buffer, size_t *lenp,
		loff_t *ppos)
{
	int ret;
	unsigned int *data = (unsigned int *)table->data;
	unsigned int old_val;
	unsigned long flags;

	old_val = *data;
	ret = proc_dointvec_minmax(table, write, buffer, lenp, ppos);
	if (ret || !write)
		goto done;

	if (verify_boost_params(old_val, *data)) {
		int pct = 0;
		if (*data == 1)
			pct = 20;
		else if (*data == 2)
			pct = 30;
		else if (*data >= 3)
			pct = 40;
		spin_lock_irqsave(&hmp_compat_lock, flags);
		hmp_sysctl_boost_pct = pct;
		spin_unlock_irqrestore(&hmp_compat_lock, flags);
		hmp_apply_boost();
	} else {
		*data = old_val;
		ret = -EINVAL;
	}

done:
	return ret;
}

int set_hmp_boost(int enable)
{
	unsigned long flags;

	spin_lock_irqsave(&hmp_compat_lock, flags);
	hmp_boost_val = !!enable;
	spin_unlock_irqrestore(&hmp_compat_lock, flags);
	hmp_apply_boost();
	return 0;
}
EXPORT_SYMBOL_GPL(set_hmp_boost);

int set_hmp_family_boost(int enable)
{
	unsigned long flags;

	if (enable != 0 && enable != 1)
		return -EINVAL;
	spin_lock_irqsave(&hmp_compat_lock, flags);
	hmp_family_boost_val = enable;
	spin_unlock_irqrestore(&hmp_compat_lock, flags);
	hmp_apply_boost();
	return 0;
}
EXPORT_SYMBOL_GPL(set_hmp_family_boost);

int set_hmp_semiboost(int enable)
{
	unsigned long flags;

	spin_lock_irqsave(&hmp_compat_lock, flags);
	hmp_semiboost_val = !!enable;
	spin_unlock_irqrestore(&hmp_compat_lock, flags);
	hmp_apply_boost();
	return 0;
}
EXPORT_SYMBOL_GPL(set_hmp_semiboost);

int set_hmp_boostpulse(int duration)
{
	unsigned long flags;
	unsigned long delay;

	if (duration < 0)
		return -EINVAL;
	if (duration == 0)
		duration = READ_ONCE(hmp_boostpulse_duration_us);
	delay = usecs_to_jiffies(duration);
	if (!delay)
		delay = 1;

	spin_lock_irqsave(&hmp_compat_lock, flags);
	hmp_boostpulse_active = true;
	if (hmp_timer_ready)
		mod_timer(&hmp_boost_timer, jiffies + delay);
	spin_unlock_irqrestore(&hmp_compat_lock, flags);
	hmp_apply_boost();
	return 0;
}
EXPORT_SYMBOL_GPL(set_hmp_boostpulse);

int set_hmp_selective_boost(int enable)
{
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&hmp_compat_lock, flags);
	if (enable == 1)
		hmp_selective_boost_cnt++;
	else if (enable == 0) {
		if (hmp_selective_boost_cnt > 0)
			hmp_selective_boost_cnt--;
		else
			ret = -EINVAL;
	} else
		ret = -EINVAL;
	spin_unlock_irqrestore(&hmp_compat_lock, flags);
	hmp_apply_boost();
	return ret;
}
EXPORT_SYMBOL_GPL(set_hmp_selective_boost);

int get_hmp_selective_boost(void)
{
	return hmp_selective_boost_cnt > 0;
}
EXPORT_SYMBOL_GPL(get_hmp_selective_boost);

int set_active_down_migration(int enable)
{
	hmp_active_down_migration_val = !!enable;
	return 0;
}
EXPORT_SYMBOL_GPL(set_active_down_migration);

int set_hmp_aggressive_up_migration(int enable)
{
	hmp_aggressive_up_val = !!enable;
	return 0;
}
EXPORT_SYMBOL_GPL(set_hmp_aggressive_up_migration);

int set_hmp_aggressive_yield(int enable)
{
	hmp_aggressive_yield_val = !!enable;
	return 0;
}
EXPORT_SYMBOL_GPL(set_hmp_aggressive_yield);

int get_hmp_boost(void)
{
	return hmp_boost_val || hmp_boostpulse_active;
}
EXPORT_SYMBOL_GPL(get_hmp_boost);

int get_hmp_semiboost(void)
{
	return hmp_semiboost_val;
}
EXPORT_SYMBOL_GPL(get_hmp_semiboost);

int set_hmp_up_threshold(int value)
{
	hmp_up_threshold_val = value;
	return 0;
}
EXPORT_SYMBOL_GPL(set_hmp_up_threshold);

int set_hmp_down_threshold(int value)
{
	hmp_down_threshold_val = value;
	return 0;
}
EXPORT_SYMBOL_GPL(set_hmp_down_threshold);

/* ---------------- /sys/kernel/hmp compatibility ---------------- */

enum hmp_attr_id {
	HMP_ATTR_BOOST,
	HMP_ATTR_BOOSTPULSE,
	HMP_ATTR_BOOSTPULSE_DURATION,
	HMP_ATTR_FAMILY_BOOST,
	HMP_ATTR_SEMIBOOST,
	HMP_ATTR_SELECTIVE_BOOST,
	HMP_ATTR_UP_THRESHOLD,
	HMP_ATTR_DOWN_THRESHOLD,
	HMP_ATTR_SB_UP_THRESHOLD,
	HMP_ATTR_SB_DOWN_THRESHOLD,
	HMP_ATTR_LOAD_AVG_PERIOD_MS,
	HMP_ATTR_SB_LOAD_AVG_PERIOD_MS,
	HMP_ATTR_ACTIVE_DOWN_MIGRATION,
	HMP_ATTR_AGGRESSIVE_UP_MIGRATION,
	HMP_ATTR_AGGRESSIVE_YIELD,
	HMP_ATTR_PACKING_ENABLE,
	HMP_ATTR_PACKING_THRESHOLD,
};

struct hmp_kobj_attr {
	struct kobj_attribute attr;
	int id;
};

static ssize_t hmp_attr_show(struct kobject *kobj, struct attribute *attr,
			     char *buf)
{
	struct hmp_kobj_attr *ha = container_of(attr, struct hmp_kobj_attr,
					       attr.attr);
	int val = 0;

	switch (ha->id) {
	case HMP_ATTR_BOOST: val = get_hmp_boost(); break;
	case HMP_ATTR_BOOSTPULSE: val = hmp_boostpulse_active; break;
	case HMP_ATTR_BOOSTPULSE_DURATION: val = hmp_boostpulse_duration_us; break;
	case HMP_ATTR_FAMILY_BOOST: val = hmp_family_boost_val; break;
	case HMP_ATTR_SEMIBOOST: val = hmp_semiboost_val; break;
	case HMP_ATTR_SELECTIVE_BOOST: val = get_hmp_selective_boost(); break;
	case HMP_ATTR_UP_THRESHOLD: val = hmp_up_threshold_val; break;
	case HMP_ATTR_DOWN_THRESHOLD: val = hmp_down_threshold_val; break;
	case HMP_ATTR_SB_UP_THRESHOLD: val = hmp_sb_up_threshold_val; break;
	case HMP_ATTR_SB_DOWN_THRESHOLD: val = hmp_sb_down_threshold_val; break;
	case HMP_ATTR_LOAD_AVG_PERIOD_MS: val = hmp_load_avg_period_ms_val; break;
	case HMP_ATTR_SB_LOAD_AVG_PERIOD_MS: val = hmp_sb_load_avg_period_ms_val; break;
	case HMP_ATTR_ACTIVE_DOWN_MIGRATION: val = hmp_active_down_migration_val; break;
	case HMP_ATTR_AGGRESSIVE_UP_MIGRATION: val = hmp_aggressive_up_val; break;
	case HMP_ATTR_AGGRESSIVE_YIELD: val = hmp_aggressive_yield_val; break;
	case HMP_ATTR_PACKING_ENABLE: val = hmp_packing_enable_val; break;
	case HMP_ATTR_PACKING_THRESHOLD: val = hmp_packing_threshold_val; break;
	}
	return scnprintf(buf, PAGE_SIZE, "%d\n", val);
}

static ssize_t hmp_attr_store(struct kobject *kobj, struct attribute *attr,
			      const char *buf, size_t count)
{
	struct hmp_kobj_attr *ha = container_of(attr, struct hmp_kobj_attr,
					       attr.attr);
	unsigned long flags;
	int val, ret = 0;

	if (kstrtoint(buf, 0, &val))
		return -EINVAL;

	switch (ha->id) {
	case HMP_ATTR_BOOST:
		ret = set_hmp_boost(val); break;
	case HMP_ATTR_BOOSTPULSE:
		ret = set_hmp_boostpulse(READ_ONCE(hmp_boostpulse_duration_us)); break;
	case HMP_ATTR_BOOSTPULSE_DURATION:
		if (val < 0) ret = -EINVAL;
		else WRITE_ONCE(hmp_boostpulse_duration_us, (unsigned int)val);
		break;
	case HMP_ATTR_FAMILY_BOOST:
		ret = set_hmp_family_boost(val); break;
	case HMP_ATTR_SEMIBOOST:
		ret = set_hmp_semiboost(val); break;
	case HMP_ATTR_SELECTIVE_BOOST:
		ret = set_hmp_selective_boost(val); break;
	case HMP_ATTR_UP_THRESHOLD:
		spin_lock_irqsave(&hmp_compat_lock, flags);
		hmp_up_threshold_val = val;
		spin_unlock_irqrestore(&hmp_compat_lock, flags);
		break;
	case HMP_ATTR_DOWN_THRESHOLD:
		spin_lock_irqsave(&hmp_compat_lock, flags);
		hmp_down_threshold_val = val;
		spin_unlock_irqrestore(&hmp_compat_lock, flags);
		break;
	case HMP_ATTR_SB_UP_THRESHOLD: hmp_sb_up_threshold_val = val; break;
	case HMP_ATTR_SB_DOWN_THRESHOLD: hmp_sb_down_threshold_val = val; break;
	case HMP_ATTR_LOAD_AVG_PERIOD_MS: hmp_load_avg_period_ms_val = val; break;
	case HMP_ATTR_SB_LOAD_AVG_PERIOD_MS: hmp_sb_load_avg_period_ms_val = val; break;
	case HMP_ATTR_ACTIVE_DOWN_MIGRATION: hmp_active_down_migration_val = !!val; break;
	case HMP_ATTR_AGGRESSIVE_UP_MIGRATION: hmp_aggressive_up_val = !!val; break;
	case HMP_ATTR_AGGRESSIVE_YIELD: hmp_aggressive_yield_val = !!val; break;
	case HMP_ATTR_PACKING_ENABLE: hmp_packing_enable_val = !!val; break;
	case HMP_ATTR_PACKING_THRESHOLD: hmp_packing_threshold_val = val; break;
	}
	if (ret)
		return ret;
	return count;
}

static struct hmp_kobj_attr hmp_attrs[] = {
	{ .attr = __ATTR(boost, 0644, hmp_attr_show, hmp_attr_store), .id = HMP_ATTR_BOOST },
	{ .attr = __ATTR(boostpulse, 0644, hmp_attr_show, hmp_attr_store), .id = HMP_ATTR_BOOSTPULSE },
	{ .attr = __ATTR(boostpulse_duration, 0644, hmp_attr_show, hmp_attr_store), .id = HMP_ATTR_BOOSTPULSE_DURATION },
	{ .attr = __ATTR(family_boost, 0644, hmp_attr_show, hmp_attr_store), .id = HMP_ATTR_FAMILY_BOOST },
	{ .attr = __ATTR(semiboost, 0644, hmp_attr_show, hmp_attr_store), .id = HMP_ATTR_SEMIBOOST },
	{ .attr = __ATTR(selective_boost, 0644, hmp_attr_show, hmp_attr_store), .id = HMP_ATTR_SELECTIVE_BOOST },
	{ .attr = __ATTR(up_threshold, 0644, hmp_attr_show, hmp_attr_store), .id = HMP_ATTR_UP_THRESHOLD },
	{ .attr = __ATTR(down_threshold, 0644, hmp_attr_show, hmp_attr_store), .id = HMP_ATTR_DOWN_THRESHOLD },
	{ .attr = __ATTR(sb_up_threshold, 0644, hmp_attr_show, hmp_attr_store), .id = HMP_ATTR_SB_UP_THRESHOLD },
	{ .attr = __ATTR(sb_down_threshold, 0644, hmp_attr_show, hmp_attr_store), .id = HMP_ATTR_SB_DOWN_THRESHOLD },
	{ .attr = __ATTR(load_avg_period_ms, 0644, hmp_attr_show, hmp_attr_store), .id = HMP_ATTR_LOAD_AVG_PERIOD_MS },
	{ .attr = __ATTR(sb_load_avg_period_ms, 0644, hmp_attr_show, hmp_attr_store), .id = HMP_ATTR_SB_LOAD_AVG_PERIOD_MS },
	{ .attr = __ATTR(active_down_migration, 0644, hmp_attr_show, hmp_attr_store), .id = HMP_ATTR_ACTIVE_DOWN_MIGRATION },
	{ .attr = __ATTR(aggressive_up_migration, 0644, hmp_attr_show, hmp_attr_store), .id = HMP_ATTR_AGGRESSIVE_UP_MIGRATION },
	{ .attr = __ATTR(aggressive_yield, 0644, hmp_attr_show, hmp_attr_store), .id = HMP_ATTR_AGGRESSIVE_YIELD },
	{ .attr = __ATTR(packing_enable, 0644, hmp_attr_show, hmp_attr_store), .id = HMP_ATTR_PACKING_ENABLE },
	{ .attr = __ATTR(packing_threshold, 0644, hmp_attr_show, hmp_attr_store), .id = HMP_ATTR_PACKING_THRESHOLD },
};

static struct attribute *hmp_attr_list[ARRAY_SIZE(hmp_attrs) + 1];
static struct attribute_group hmp_attr_group = {
	.name = "hmp",
	.attrs = hmp_attr_list,
};

static int __init hmp_compat_init(void)
{
	int i;

	setup_timer(&hmp_boost_timer, hmp_boost_timer_fn, 0);
	hmp_timer_ready = true;

	for (i = 0; i < ARRAY_SIZE(hmp_attrs); i++)
		hmp_attr_list[i] = &hmp_attrs[i].attr.attr;
	hmp_attr_list[i] = NULL;

	return sysfs_create_group(kernel_kobj, &hmp_attr_group);
}
late_initcall(hmp_compat_init);
