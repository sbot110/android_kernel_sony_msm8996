// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal read-only /sys/class/dual_role_usb/otg_default provider for
 * Sony Xperia X Performance (dora) Micro-USB peripheral bring-up.
 *
 * LineageOS ships android.hardware.usb@1.0-service which requires
 * /sys/class/dual_role_usb/<port>/{supported_modes,mode,power_role,data_role}
 * to report DATA_ROLE_DEVICE so Settings enables the USB mode selector.
 */

#define pr_fmt(fmt) "dora_dual_role: " fmt

#include <linux/atomic.h>
#include <linux/device.h>
#include <linux/init.h>
#include <linux/kdev_t.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/string.h>
#include <linux/workqueue.h>

static struct class *dora_dr_class;
static struct device *dora_dr_dev;
static struct work_struct dora_dr_uevent_work;
static struct notifier_block dora_dr_psy_nb;
static atomic_t dora_dr_last_connected = ATOMIC_INIT(-1);

static bool dora_usb_is_connected(void)
{
	struct power_supply *psy;
	union power_supply_propval val = { 0 };
	bool connected = false;
	int rc;

	psy = power_supply_get_by_name("usb");
	if (!psy)
		return false;

	rc = power_supply_get_property(psy, POWER_SUPPLY_PROP_PRESENT, &val);
	if (!rc && val.intval > 0)
		connected = true;

	if (!connected) {
		val.intval = 0;
		rc = power_supply_get_property(psy, POWER_SUPPLY_PROP_ONLINE,
					       &val);
		if (!rc && val.intval > 0)
			connected = true;
	}

	power_supply_put(psy);
	return connected;
}

static ssize_t supported_modes_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "ufp\n");
}
static DEVICE_ATTR_RO(supported_modes);

static ssize_t mode_show(struct device *dev,
			 struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%s\n",
			 dora_usb_is_connected() ? "ufp" : "none");
}
static DEVICE_ATTR_RO(mode);

static ssize_t power_role_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%s\n",
			 dora_usb_is_connected() ? "sink" : "none");
}
static DEVICE_ATTR_RO(power_role);

static ssize_t data_role_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%s\n",
			 dora_usb_is_connected() ? "device" : "none");
}
static DEVICE_ATTR_RO(data_role);

static struct attribute *dora_dr_attrs[] = {
	&dev_attr_supported_modes.attr,
	&dev_attr_mode.attr,
	&dev_attr_power_role.attr,
	&dev_attr_data_role.attr,
	NULL,
};
ATTRIBUTE_GROUPS(dora_dr);

static void dora_dr_uevent_workfn(struct work_struct *work)
{
	int connected = dora_usb_is_connected() ? 1 : 0;
	int prev = atomic_xchg(&dora_dr_last_connected, connected);

	if (dora_dr_dev && prev != connected) {
		pr_err("usb state changed %d -> %d, sending KOBJ_CHANGE\n",
		       prev, connected);
		kobject_uevent(&dora_dr_dev->kobj, KOBJ_CHANGE);
	}
}

static int dora_dr_psy_cb(struct notifier_block *nb, unsigned long event,
			  void *data)
{
	struct power_supply *psy = data;

	if (event != PSY_EVENT_PROP_CHANGED || !psy || !psy->desc)
		return NOTIFY_OK;

	if (!strcmp(psy->desc->name, "usb"))
		schedule_work(&dora_dr_uevent_work);

	return NOTIFY_OK;
}

static int __init dora_dual_role_init(void)
{
	int connected;
	int rc;

	if (!of_machine_is_compatible("somc,dora-row") &&
	    !of_machine_is_compatible("sony,dora-row"))
		return 0;

	dora_dr_class = class_create(THIS_MODULE, "dual_role_usb");
	if (IS_ERR(dora_dr_class)) {
		rc = PTR_ERR(dora_dr_class);
		dora_dr_class = NULL;
		pr_err("class_create failed: %d\n", rc);
		return rc;
	}

	dora_dr_dev = device_create_with_groups(dora_dr_class, NULL,
						MKDEV(0, 0), NULL,
						dora_dr_groups, "otg_default");
	if (IS_ERR(dora_dr_dev)) {
		rc = PTR_ERR(dora_dr_dev);
		dora_dr_dev = NULL;
		class_destroy(dora_dr_class);
		dora_dr_class = NULL;
		pr_err("device_create_with_groups failed: %d\n", rc);
		return rc;
	}

	INIT_WORK(&dora_dr_uevent_work, dora_dr_uevent_workfn);
	connected = dora_usb_is_connected() ? 1 : 0;
	atomic_set(&dora_dr_last_connected, connected);

	dora_dr_psy_nb.notifier_call = dora_dr_psy_cb;
	rc = power_supply_reg_notifier(&dora_dr_psy_nb);
	if (rc)
		pr_err("power_supply_reg_notifier failed: %d (continuing without uevent updates)\n",
		       rc);

	pr_err("registered /sys/class/dual_role_usb/otg_default (connected=%d)\n",
	       connected);
	return 0;
}
late_initcall(dora_dual_role_init);
