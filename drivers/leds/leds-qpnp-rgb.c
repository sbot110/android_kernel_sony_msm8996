// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2012-2017, The Linux Foundation. All rights reserved.
 * Adapted for Linux 4.19 QPNP RGB LED + LUT/PWM sysfs ABI from Sony MSM8996.
 */

#include <linux/kernel.h>
#include <linux/regmap.h>
#include <linux/module.h>
#include <linux/init.h>
#include <linux/slab.h>
#include <linux/leds.h>
#include <linux/err.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/platform_device.h>
#include <linux/qpnp/pwm.h>
#include <linux/workqueue.h>
#include <linux/string.h>

#define LED_TRIGGER_DEFAULT		"none"

#define RGB_LED_SRC_SEL(base)		((base) + 0x45)
#define RGB_LED_EN_CTL(base)		((base) + 0x46)
#define RGB_LED_ATC_CTL(base)		((base) + 0x47)

#define RGB_MAX_LEVEL			LED_FULL
#define RGB_LED_ENABLE_RED		0x80
#define RGB_LED_ENABLE_GREEN		0x40
#define RGB_LED_ENABLE_BLUE		0x20
#define RGB_LED_SOURCE_VPH_PWR		0x01
#define RGB_LED_ENABLE_MASK		0xE0
#define RGB_LED_SRC_MASK		0x03
#define QPNP_LED_PWM_FLAGS		(PM_PWM_LUT_LOOP | PM_PWM_LUT_RAMP_UP)
#define QPNP_LUT_RAMP_STEP_DEFAULT	255
#define PWM_LUT_MAX_SIZE		63
#define RGB_LED_DISABLE			0x00

enum qpnp_rgb_id {
	QPNP_ID_RGB_RED = 3,
	QPNP_ID_RGB_GREEN = 4,
	QPNP_ID_RGB_BLUE = 5,
};

#define QPNP_ID_TO_RGB_IDX(id)		((id) - QPNP_ID_RGB_RED)

enum led_mode {
	PWM_MODE = 0,
	LPG_MODE,
	MANUAL_MODE,
};

enum lut_param_kind {
	LUT_PARAM_PAUSE_LO = 0,
	LUT_PARAM_PAUSE_HI,
	LUT_PARAM_START_IDX,
	LUT_PARAM_RAMP_STEP_MS,
	LUT_PARAM_FLAGS,
};

struct pwm_config_data {
	struct lut_params	lut_params;
	struct pwm_device	*pwm_dev;
	u32			pwm_period_us;
	struct pwm_duty_cycles	*duty_cycles;
	int			*old_duty_pcts;
	u8			mode;
	u8			default_mode;
	bool			pwm_enabled;
	bool			use_blink;
	bool			blinking;
};

struct rgb_config_data {
	struct pwm_config_data	*pwm_cfg;
	u8			enable;
};

struct qpnp_led_data {
	struct led_classdev		cdev;
	struct platform_device		*pdev;
	struct regmap			*regmap;
	struct workqueue_struct		*workqueue;
	struct work_struct		work;
	int				id;
	u16				base;
	struct mutex			lock;
	struct rgb_config_data		*rgb_cfg;
	int				max_current;
	bool				default_on;
	bool				in_order_command_processing;
};

struct rgb_sync {
	struct led_classdev	cdev;
	struct platform_device	*pdev;
	struct qpnp_led_data	*led_data[3];
};

struct qpnp_rgb_drvdata {
	struct qpnp_led_data	*leds;
	struct rgb_sync		*rgb_sync;
	u8			num_leds;
};

static int qpnp_led_masked_write(struct qpnp_led_data *led, u16 addr,
				 u8 mask, u8 val)
{
	int rc;

	rc = regmap_update_bits(led->regmap, addr, mask, val);
	if (rc)
		dev_err(&led->pdev->dev,
			"Unable to regmap_update_bits addr=0x%x, rc=%d\n",
			addr, rc);
	return rc;
}

static int qpnp_pwm_init(struct pwm_config_data *pwm_cfg,
			 struct platform_device *pdev)
{
	int rc, start_idx, idx_len;

	if (!pwm_cfg->pwm_dev) {
		dev_err(&pdev->dev, "Invalid PWM device\n");
		return -EINVAL;
	}

	if (pwm_cfg->mode != LPG_MODE)
		return 0;

	start_idx = pwm_cfg->duty_cycles->start_idx;
	idx_len = pwm_cfg->duty_cycles->num_duty_pcts;

	if ((idx_len >= PWM_LUT_MAX_SIZE && start_idx) ||
	    (start_idx + idx_len) > PWM_LUT_MAX_SIZE) {
		dev_err(&pdev->dev, "Invalid LUT range start=%d len=%d\n",
			start_idx, idx_len);
		return -EINVAL;
	}

	rc = pwm_lut_config(pwm_cfg->pwm_dev, pwm_cfg->pwm_period_us,
			    pwm_cfg->duty_cycles->duty_pcts,
			    pwm_cfg->lut_params);
	if (rc < 0) {
		dev_err(&pdev->dev, "Failed to configure pwm LUT: %d\n", rc);
		return rc;
	}

	rc = pwm_change_mode(pwm_cfg->pwm_dev, PM_PWM_MODE_LPG);
	if (rc < 0) {
		dev_err(&pdev->dev, "Failed to set LPG mode: %d\n", rc);
		return rc;
	}

	return 0;
}

static int qpnp_rgb_set(struct qpnp_led_data *led)
{
	struct pwm_config_data *pwm_cfg = led->rgb_cfg->pwm_cfg;
	int rc;

	if (led->cdev.brightness) {
		if (!pwm_cfg->blinking)
			pwm_cfg->mode = pwm_cfg->default_mode;

		if (pwm_cfg->mode == PWM_MODE) {
			u32 period_us = pwm_cfg->pwm_period_us;

			rc = pwm_change_mode(pwm_cfg->pwm_dev, PM_PWM_MODE_PWM);
			if (rc < 0) {
				dev_err(&led->pdev->dev,
					"Failed to set PWM mode, rc=%d\n", rc);
				return rc;
			}
			if (period_us > INT_MAX / NSEC_PER_USEC) {
				int duty_us = (period_us * led->cdev.brightness) /
					      LED_FULL;

				rc = pwm_config_us(pwm_cfg->pwm_dev, duty_us,
						   period_us);
			} else {
				int duty_ns = ((period_us * NSEC_PER_USEC) /
					       LED_FULL) * led->cdev.brightness;

				rc = pwm_config(pwm_cfg->pwm_dev, duty_ns,
						period_us * NSEC_PER_USEC);
			}
			if (rc < 0) {
				dev_err(&led->pdev->dev,
					"pwm config failed: %d\n", rc);
				return rc;
			}
		}

		rc = qpnp_led_masked_write(led, RGB_LED_EN_CTL(led->base),
					   led->rgb_cfg->enable,
					   led->rgb_cfg->enable);
		if (rc)
			return rc;

		if (!pwm_cfg->pwm_enabled) {
			pwm_enable(pwm_cfg->pwm_dev);
			pwm_cfg->pwm_enabled = true;
		}
	} else {
		pwm_cfg->mode = pwm_cfg->default_mode;
		if (pwm_cfg->pwm_enabled) {
			pwm_disable(pwm_cfg->pwm_dev);
			pwm_cfg->pwm_enabled = false;
		}
		rc = qpnp_led_masked_write(led, RGB_LED_EN_CTL(led->base),
					   led->rgb_cfg->enable,
					   RGB_LED_DISABLE);
		if (rc)
			return rc;
	}

	pwm_cfg->blinking = false;
	return 0;
}

static void qpnp_led_set(struct led_classdev *led_cdev,
			 enum led_brightness value)
{
	struct qpnp_led_data *led =
		container_of(led_cdev, struct qpnp_led_data, cdev);

	if (value < LED_OFF)
		return;
	if (value > led->cdev.max_brightness)
		value = led->cdev.max_brightness;

	led->cdev.brightness = value;
	if (led->in_order_command_processing)
		queue_work(led->workqueue, &led->work);
	else
		schedule_work(&led->work);
}

static enum led_brightness qpnp_led_get(struct led_classdev *led_cdev)
{
	struct qpnp_led_data *led =
		container_of(led_cdev, struct qpnp_led_data, cdev);

	return led->cdev.brightness;
}

static void qpnp_led_work(struct work_struct *work)
{
	struct qpnp_led_data *led =
		container_of(work, struct qpnp_led_data, work);
	int rc;

	mutex_lock(&led->lock);
	rc = qpnp_rgb_set(led);
	if (rc < 0)
		dev_err(&led->pdev->dev,
			"RGB set brightness failed (%d)\n", rc);
	mutex_unlock(&led->lock);
}

static void qpnp_rgb_reapply_locked(struct qpnp_led_data *led,
				    struct pwm_config_data *pwm_cfg)
{
	if (pwm_cfg->pwm_enabled) {
		pwm_disable(pwm_cfg->pwm_dev);
		pwm_cfg->pwm_enabled = false;
	}
}

static ssize_t qpnp_rgb_store_u32_param(struct device *dev, const char *buf,
					size_t count, enum lut_param_kind kind)
{
	struct led_classdev *led_cdev = dev_get_drvdata(dev);
	struct qpnp_led_data *led =
		container_of(led_cdev, struct qpnp_led_data, cdev);
	struct pwm_config_data *pwm_cfg = led->rgb_cfg->pwm_cfg;
	u32 val, prev = 0;
	ssize_t ret;

	ret = kstrtou32(buf, 10, &val);
	if (ret)
		return ret;

	flush_work(&led->work);
	mutex_lock(&led->lock);

	if (pwm_cfg->mode == LPG_MODE)
		pwm_cfg->blinking = true;

	qpnp_rgb_reapply_locked(led, pwm_cfg);

	switch (kind) {
	case LUT_PARAM_PAUSE_LO:
		prev = pwm_cfg->lut_params.lut_pause_lo;
		pwm_cfg->lut_params.lut_pause_lo = val;
		break;
	case LUT_PARAM_PAUSE_HI:
		prev = pwm_cfg->lut_params.lut_pause_hi;
		pwm_cfg->lut_params.lut_pause_hi = val;
		break;
	case LUT_PARAM_START_IDX:
		prev = pwm_cfg->duty_cycles->start_idx;
		pwm_cfg->duty_cycles->start_idx = val;
		pwm_cfg->lut_params.start_idx = val;
		break;
	case LUT_PARAM_RAMP_STEP_MS:
		prev = pwm_cfg->lut_params.ramp_step_ms;
		pwm_cfg->lut_params.ramp_step_ms = val;
		break;
	case LUT_PARAM_FLAGS:
		prev = pwm_cfg->lut_params.flags;
		pwm_cfg->lut_params.flags = val;
		break;
	}

	ret = qpnp_pwm_init(pwm_cfg, led->pdev);
	if (ret) {
		switch (kind) {
		case LUT_PARAM_PAUSE_LO:
			pwm_cfg->lut_params.lut_pause_lo = prev;
			break;
		case LUT_PARAM_PAUSE_HI:
			pwm_cfg->lut_params.lut_pause_hi = prev;
			break;
		case LUT_PARAM_START_IDX:
			pwm_cfg->duty_cycles->start_idx = prev;
			pwm_cfg->lut_params.start_idx = prev;
			break;
		case LUT_PARAM_RAMP_STEP_MS:
			pwm_cfg->lut_params.ramp_step_ms = prev;
			break;
		case LUT_PARAM_FLAGS:
			pwm_cfg->lut_params.flags = prev;
			break;
		}
		qpnp_pwm_init(pwm_cfg, led->pdev);
		qpnp_rgb_set(led);
		mutex_unlock(&led->lock);
		return ret;
	}

	qpnp_rgb_set(led);
	mutex_unlock(&led->lock);
	return count;
}

static ssize_t pwm_us_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct led_classdev *led_cdev = dev_get_drvdata(dev);
	struct qpnp_led_data *led =
		container_of(led_cdev, struct qpnp_led_data, cdev);
	struct pwm_config_data *pwm_cfg = led->rgb_cfg->pwm_cfg;
	u32 pwm_us, prev;
	ssize_t ret;

	ret = kstrtou32(buf, 10, &pwm_us);
	if (ret)
		return ret;

	flush_work(&led->work);
	mutex_lock(&led->lock);
	if (pwm_cfg->mode == LPG_MODE)
		pwm_cfg->blinking = true;
	prev = pwm_cfg->pwm_period_us;
	pwm_cfg->pwm_period_us = pwm_us;
	qpnp_rgb_reapply_locked(led, pwm_cfg);

	ret = qpnp_pwm_init(pwm_cfg, led->pdev);
	if (ret) {
		pwm_cfg->pwm_period_us = prev;
		qpnp_pwm_init(pwm_cfg, led->pdev);
		qpnp_rgb_set(led);
		mutex_unlock(&led->lock);
		return ret;
	}

	qpnp_rgb_set(led);
	mutex_unlock(&led->lock);
	return count;
}

static ssize_t pause_lo_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	return qpnp_rgb_store_u32_param(dev, buf, count, LUT_PARAM_PAUSE_LO);
}

static ssize_t pause_hi_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	return qpnp_rgb_store_u32_param(dev, buf, count, LUT_PARAM_PAUSE_HI);
}

static ssize_t start_idx_store(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t count)
{
	return qpnp_rgb_store_u32_param(dev, buf, count, LUT_PARAM_START_IDX);
}

static ssize_t ramp_step_ms_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	return qpnp_rgb_store_u32_param(dev, buf, count, LUT_PARAM_RAMP_STEP_MS);
}

static ssize_t lut_flags_store(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t count)
{
	return qpnp_rgb_store_u32_param(dev, buf, count, LUT_PARAM_FLAGS);
}

static ssize_t duty_pcts_store(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct led_classdev *led_cdev = dev_get_drvdata(dev);
	struct qpnp_led_data *led =
		container_of(led_cdev, struct qpnp_led_data, cdev);
	struct pwm_config_data *pwm_cfg = led->rgb_cfg->pwm_cfg;
	char *copy, *cur, *tok;
	int num_duty_pcts = 0;
	u32 prev_num;
	int *prev_pcts;
	ssize_t ret;

	copy = kstrndup(buf, min_t(size_t, count, PAGE_SIZE - 1), GFP_KERNEL);
	if (!copy)
		return -ENOMEM;

	cur = copy;
	while ((tok = strsep(&cur, ", \n\t\r")) != NULL) {
		int value;

		if (!*tok)
			continue;
		if (num_duty_pcts >= PWM_LUT_MAX_SIZE) {
			kfree(copy);
			return -EINVAL;
		}
		ret = kstrtoint(tok, 10, &value);
		if (ret) {
			kfree(copy);
			return ret;
		}
		pwm_cfg->old_duty_pcts[num_duty_pcts++] = value;
	}
	kfree(copy);

	if (!num_duty_pcts)
		return -EINVAL;

	flush_work(&led->work);
	mutex_lock(&led->lock);

	if (pwm_cfg->mode == LPG_MODE)
		pwm_cfg->blinking = true;

	prev_num = pwm_cfg->duty_cycles->num_duty_pcts;
	prev_pcts = pwm_cfg->duty_cycles->duty_pcts;

	pwm_cfg->duty_cycles->num_duty_pcts = num_duty_pcts;
	pwm_cfg->duty_cycles->duty_pcts = pwm_cfg->old_duty_pcts;
	pwm_cfg->old_duty_pcts = prev_pcts;
	pwm_cfg->lut_params.idx_len = num_duty_pcts;

	qpnp_rgb_reapply_locked(led, pwm_cfg);

	ret = qpnp_pwm_init(pwm_cfg, led->pdev);
	if (ret) {
		pwm_cfg->duty_cycles->num_duty_pcts = prev_num;
		pwm_cfg->old_duty_pcts = pwm_cfg->duty_cycles->duty_pcts;
		pwm_cfg->duty_cycles->duty_pcts = prev_pcts;
		pwm_cfg->lut_params.idx_len = prev_num;
		qpnp_pwm_init(pwm_cfg, led->pdev);
		qpnp_rgb_set(led);
		mutex_unlock(&led->lock);
		return ret;
	}

	qpnp_rgb_set(led);
	mutex_unlock(&led->lock);
	return count;
}

static ssize_t blink_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct led_classdev *led_cdev = dev_get_drvdata(dev);
	struct qpnp_led_data *led =
		container_of(led_cdev, struct qpnp_led_data, cdev);
	struct pwm_config_data *pwm_cfg = led->rgb_cfg->pwm_cfg;
	unsigned long blinking;
	int rc;

	rc = kstrtoul(buf, 10, &blinking);
	if (rc)
		return rc;

	flush_work(&led->work);
	mutex_lock(&led->lock);
	led->cdev.brightness = blinking ? led->cdev.max_brightness : 0;

	if (pwm_cfg->use_blink) {
		if (led->cdev.brightness) {
			pwm_cfg->blinking = true;
			pwm_cfg->mode = LPG_MODE;
		} else {
			pwm_cfg->blinking = false;
			pwm_cfg->mode = pwm_cfg->default_mode;
		}
		qpnp_rgb_reapply_locked(led, pwm_cfg);
		qpnp_pwm_init(pwm_cfg, led->pdev);
		rc = qpnp_rgb_set(led);
		if (rc < 0)
			dev_err(&led->pdev->dev,
				"RGB set brightness failed (%d)\n", rc);
	}
	mutex_unlock(&led->lock);
	return count;
}

static inline void rgb_lock_leds(struct rgb_sync *rgb)
{
	int i;

	for (i = 0; i < 3; i++) {
		if (rgb->led_data[i]) {
			flush_work(&rgb->led_data[i]->work);
			mutex_lock(&rgb->led_data[i]->lock);
		}
	}
}

static inline void rgb_unlock_leds(struct rgb_sync *rgb)
{
	int i;

	for (i = 0; i < 3; i++) {
		if (rgb->led_data[i])
			mutex_unlock(&rgb->led_data[i]->lock);
	}
}

static void rgb_disable_leds(struct rgb_sync *rgb)
{
	int i;

	for (i = 0; i < 3; i++) {
		struct qpnp_led_data *led = rgb->led_data[i];

		if (led && led->rgb_cfg->pwm_cfg->pwm_enabled) {
			led->rgb_cfg->pwm_cfg->mode =
				led->rgb_cfg->pwm_cfg->default_mode;
			led->rgb_cfg->pwm_cfg->blinking = false;
			pwm_disable(led->rgb_cfg->pwm_cfg->pwm_dev);
			led->rgb_cfg->pwm_cfg->pwm_enabled = false;
		}
	}
}

static int rgb_enable_leds(struct rgb_sync *rgb)
{
	struct pwm_device *pwm_dev[3];
	int i, count = 0, rc;

	for (i = 0; i < 3; i++) {
		struct qpnp_led_data *led = rgb->led_data[i];

		if (!led)
			continue;

		led->rgb_cfg->pwm_cfg->mode = LPG_MODE;
		pwm_free(led->rgb_cfg->pwm_cfg->pwm_dev);
		qpnp_pwm_init(led->rgb_cfg->pwm_cfg, led->pdev);
		pwm_dev[count++] = led->rgb_cfg->pwm_cfg->pwm_dev;
	}

	if (!count)
		return 0;

	rc = pwm_enable_synchronized(pwm_dev, count);
	if (rc) {
		dev_err(&rgb->pdev->dev, "Unable to enable pwms (%d)\n", rc);
		return rc;
	}

	for (i = 0; i < 3; i++) {
		struct qpnp_led_data *led = rgb->led_data[i];

		if (!led)
			continue;
		led->rgb_cfg->pwm_cfg->blinking = true;
		led->rgb_cfg->pwm_cfg->pwm_enabled = true;
	}

	return 0;
}

static ssize_t rgb_blink_store(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct led_classdev *led_cdev = dev_get_drvdata(dev);
	struct rgb_sync *rgb_sync = container_of(led_cdev, struct rgb_sync, cdev);
	struct qpnp_led_data *led = NULL;
	unsigned long blinking;
	u8 enable = 0;
	int i, rc;

	rc = kstrtoul(buf, 10, &blinking);
	if (rc)
		return rc;

	rgb_lock_leds(rgb_sync);
	for (i = 0; i < 3; i++) {
		if (rgb_sync->led_data[i]) {
			led = rgb_sync->led_data[i];
			enable |= led->rgb_cfg->enable;
		}
	}

	if (!led) {
		rgb_unlock_leds(rgb_sync);
		return count;
	}

	rc = qpnp_led_masked_write(led, RGB_LED_EN_CTL(led->base), enable,
				   blinking ? enable : RGB_LED_DISABLE);
	if (rc) {
		rgb_unlock_leds(rgb_sync);
		return rc;
	}

	rgb_disable_leds(rgb_sync);
	if (blinking)
		rgb_enable_leds(rgb_sync);
	rgb_unlock_leds(rgb_sync);

	return count;
}

static DEVICE_ATTR(pwm_us, 0664, NULL, pwm_us_store);
static DEVICE_ATTR(pause_lo, 0664, NULL, pause_lo_store);
static DEVICE_ATTR(pause_hi, 0664, NULL, pause_hi_store);
static DEVICE_ATTR(start_idx, 0664, NULL, start_idx_store);
static DEVICE_ATTR(ramp_step_ms, 0664, NULL, ramp_step_ms_store);
static DEVICE_ATTR(lut_flags, 0664, NULL, lut_flags_store);
static DEVICE_ATTR(duty_pcts, 0664, NULL, duty_pcts_store);
static DEVICE_ATTR(blink, 0664, NULL, blink_store);
static DEVICE_ATTR(rgb_blink, 0664, NULL, rgb_blink_store);

static struct attribute *pwm_attrs[] = {
	&dev_attr_pwm_us.attr,
	NULL
};

static struct attribute *lpg_attrs[] = {
	&dev_attr_pause_lo.attr,
	&dev_attr_pause_hi.attr,
	&dev_attr_start_idx.attr,
	&dev_attr_ramp_step_ms.attr,
	&dev_attr_lut_flags.attr,
	&dev_attr_duty_pcts.attr,
	NULL
};

static struct attribute *blink_attrs[] = {
	&dev_attr_blink.attr,
	NULL
};

static struct attribute *rgb_blink_attrs[] = {
	&dev_attr_rgb_blink.attr,
	NULL
};

static const struct attribute_group pwm_attr_group = { .attrs = pwm_attrs };
static const struct attribute_group lpg_attr_group = { .attrs = lpg_attrs };
static const struct attribute_group blink_attr_group = { .attrs = blink_attrs };
static const struct attribute_group rgb_blink_attr_group = {
	.attrs = rgb_blink_attrs,
};

static int qpnp_rgb_init(struct qpnp_led_data *led)
{
	int rc;

	rc = qpnp_led_masked_write(led, RGB_LED_SRC_SEL(led->base),
				   RGB_LED_SRC_MASK, RGB_LED_SOURCE_VPH_PWR);
	if (rc)
		return rc;

	rc = qpnp_pwm_init(led->rgb_cfg->pwm_cfg, led->pdev);
	if (rc)
		return rc;

	return qpnp_led_masked_write(led, RGB_LED_ATC_CTL(led->base),
				     led->rgb_cfg->enable,
				     led->rgb_cfg->enable);
}

static int qpnp_led_get_mode(const char *mode)
{
	if (!strcmp(mode, "manual"))
		return MANUAL_MODE;
	if (!strcmp(mode, "pwm"))
		return PWM_MODE;
	if (!strcmp(mode, "lpg"))
		return LPG_MODE;
	return -EINVAL;
}

static int qpnp_get_config_pwm(struct pwm_config_data *pwm_cfg,
			       struct platform_device *pdev,
			       struct device_node *node)
{
	struct property *prop;
	u8 *temp_cfg;
	u32 val;
	int rc, i;

	pwm_cfg->pwm_dev = of_pwm_get(node, NULL);
	if (IS_ERR(pwm_cfg->pwm_dev)) {
		rc = PTR_ERR(pwm_cfg->pwm_dev);
		if (rc != -EPROBE_DEFER)
			dev_err(&pdev->dev, "Cannot get PWM device rc=%d\n", rc);
		pwm_cfg->pwm_dev = NULL;
		return rc;
	}

	rc = of_property_read_u32(node, "qcom,pwm-us", &val);
	if (rc)
		goto err_put_pwm;
	pwm_cfg->pwm_period_us = val;

	pwm_cfg->use_blink = of_property_read_bool(node, "qcom,use-blink");
	if (pwm_cfg->mode != LPG_MODE && !pwm_cfg->use_blink)
		return 0;

	pwm_cfg->duty_cycles = devm_kzalloc(&pdev->dev,
					    sizeof(*pwm_cfg->duty_cycles),
					    GFP_KERNEL);
	if (!pwm_cfg->duty_cycles) {
		rc = -ENOMEM;
		goto err_put_pwm;
	}

	prop = of_find_property(node, "qcom,duty-pcts",
				&pwm_cfg->duty_cycles->num_duty_pcts);
	if (!prop || !pwm_cfg->duty_cycles->num_duty_pcts ||
	    pwm_cfg->duty_cycles->num_duty_pcts > PWM_LUT_MAX_SIZE) {
		rc = -EINVAL;
		goto bad_lpg_params;
	}

	pwm_cfg->duty_cycles->duty_pcts =
		devm_kcalloc(&pdev->dev, PWM_LUT_MAX_SIZE, sizeof(int),
			     GFP_KERNEL);
	pwm_cfg->old_duty_pcts =
		devm_kcalloc(&pdev->dev, PWM_LUT_MAX_SIZE, sizeof(int),
			     GFP_KERNEL);
	temp_cfg = devm_kcalloc(&pdev->dev,
				pwm_cfg->duty_cycles->num_duty_pcts,
				sizeof(u8), GFP_KERNEL);
	if (!pwm_cfg->duty_cycles->duty_pcts || !pwm_cfg->old_duty_pcts ||
	    !temp_cfg) {
		rc = -ENOMEM;
		goto bad_lpg_params;
	}

	memcpy(temp_cfg, prop->value, pwm_cfg->duty_cycles->num_duty_pcts);
	for (i = 0; i < pwm_cfg->duty_cycles->num_duty_pcts; i++)
		pwm_cfg->duty_cycles->duty_pcts[i] = temp_cfg[i];

	rc = of_property_read_u32(node, "qcom,start-idx", &val);
	if (rc)
		goto bad_lpg_params;
	pwm_cfg->lut_params.start_idx = val;
	pwm_cfg->duty_cycles->start_idx = val;

	pwm_cfg->lut_params.lut_pause_hi = 0;
	rc = of_property_read_u32(node, "qcom,pause-hi", &val);
	if (!rc)
		pwm_cfg->lut_params.lut_pause_hi = val;
	else if (rc != -EINVAL)
		goto bad_lpg_params;

	pwm_cfg->lut_params.lut_pause_lo = 0;
	rc = of_property_read_u32(node, "qcom,pause-lo", &val);
	if (!rc)
		pwm_cfg->lut_params.lut_pause_lo = val;
	else if (rc != -EINVAL)
		goto bad_lpg_params;

	pwm_cfg->lut_params.ramp_step_ms = QPNP_LUT_RAMP_STEP_DEFAULT;
	rc = of_property_read_u32(node, "qcom,ramp-step-ms", &val);
	if (!rc)
		pwm_cfg->lut_params.ramp_step_ms = val;
	else if (rc != -EINVAL)
		goto bad_lpg_params;

	pwm_cfg->lut_params.flags = QPNP_LED_PWM_FLAGS;
	rc = of_property_read_u32(node, "qcom,lut-flags", &val);
	if (!rc)
		pwm_cfg->lut_params.flags = (u8)val;
	else if (rc != -EINVAL)
		goto bad_lpg_params;

	pwm_cfg->lut_params.idx_len = pwm_cfg->duty_cycles->num_duty_pcts;
	return 0;

bad_lpg_params:
	pwm_cfg->use_blink = false;
	if (pwm_cfg->mode == PWM_MODE) {
		dev_warn(&pdev->dev,
			 "LPG params missing for blink, falling back to PWM\n");
		return 0;
	}
err_put_pwm:
	if (pwm_cfg->pwm_dev) {
		pwm_put(pwm_cfg->pwm_dev);
		pwm_cfg->pwm_dev = NULL;
	}
	return rc;
}

static int qpnp_get_config_rgb(struct qpnp_led_data *led,
			       struct device_node *node)
{
	const char *mode;
	int led_mode;

	led->rgb_cfg = devm_kzalloc(&led->pdev->dev,
				    sizeof(*led->rgb_cfg), GFP_KERNEL);
	if (!led->rgb_cfg)
		return -ENOMEM;

	if (led->id == QPNP_ID_RGB_RED)
		led->rgb_cfg->enable = RGB_LED_ENABLE_RED;
	else if (led->id == QPNP_ID_RGB_GREEN)
		led->rgb_cfg->enable = RGB_LED_ENABLE_GREEN;
	else if (led->id == QPNP_ID_RGB_BLUE)
		led->rgb_cfg->enable = RGB_LED_ENABLE_BLUE;
	else
		return -EINVAL;

	if (of_property_read_string(node, "qcom,mode", &mode))
		return -EINVAL;

	led_mode = qpnp_led_get_mode(mode);
	if (led_mode == MANUAL_MODE || led_mode < 0)
		return -EINVAL;

	led->rgb_cfg->pwm_cfg = devm_kzalloc(&led->pdev->dev,
					     sizeof(*led->rgb_cfg->pwm_cfg),
					     GFP_KERNEL);
	if (!led->rgb_cfg->pwm_cfg)
		return -ENOMEM;

	led->rgb_cfg->pwm_cfg->mode = led_mode;
	led->rgb_cfg->pwm_cfg->default_mode = led_mode;

	return qpnp_get_config_pwm(led->rgb_cfg->pwm_cfg, led->pdev, node);
}

static void qpnp_rgb_unregister_leds(struct qpnp_rgb_drvdata *drv, int count)
{
	int i;

	if (drv->rgb_sync) {
		sysfs_remove_group(&drv->rgb_sync->cdev.dev->kobj,
				   &rgb_blink_attr_group);
		led_classdev_unregister(&drv->rgb_sync->cdev);
	}

	for (i = 0; i < count; i++) {
		struct qpnp_led_data *led = &drv->leds[i];

		cancel_work_sync(&led->work);
		if (led->rgb_cfg && led->rgb_cfg->pwm_cfg) {
			struct pwm_config_data *pwm_cfg = led->rgb_cfg->pwm_cfg;

			if (pwm_cfg->mode == PWM_MODE)
				sysfs_remove_group(&led->cdev.dev->kobj,
						   &pwm_attr_group);
			if (pwm_cfg->use_blink) {
				sysfs_remove_group(&led->cdev.dev->kobj,
						   &blink_attr_group);
				sysfs_remove_group(&led->cdev.dev->kobj,
						   &lpg_attr_group);
			} else if (pwm_cfg->mode == LPG_MODE) {
				sysfs_remove_group(&led->cdev.dev->kobj,
						   &lpg_attr_group);
			}
			if (pwm_cfg->pwm_dev)
				pwm_put(pwm_cfg->pwm_dev);
		}
		led_classdev_unregister(&led->cdev);
		if (led->in_order_command_processing && led->workqueue)
			destroy_workqueue(led->workqueue);
		mutex_destroy(&led->lock);
	}
}

static int qpnp_rgb_leds_probe(struct platform_device *pdev)
{
	struct device_node *node = pdev->dev.of_node, *temp;
	struct qpnp_rgb_drvdata *drv;
	struct regmap *regmap;
	u32 base;
	int rc, num_leds = 0, parsed = 0;

	if (!node)
		return -ENODEV;

	regmap = dev_get_regmap(pdev->dev.parent, NULL);
	if (!regmap) {
		dev_err(&pdev->dev, "Couldn't get parent's regmap\n");
		return -EINVAL;
	}

	rc = of_property_read_u32(node, "reg", &base);
	if (rc < 0)
		return rc;

	num_leds = of_get_available_child_count(node);
	if (!num_leds)
		return -ECHILD;

	drv = devm_kzalloc(&pdev->dev, sizeof(*drv), GFP_KERNEL);
	if (!drv)
		return -ENOMEM;

	drv->leds = devm_kcalloc(&pdev->dev, num_leds, sizeof(*drv->leds),
				 GFP_KERNEL);
	if (!drv->leds)
		return -ENOMEM;

	if (of_property_read_bool(node, "qcom,rgb_sync")) {
		drv->rgb_sync = devm_kzalloc(&pdev->dev, sizeof(*drv->rgb_sync),
					     GFP_KERNEL);
		if (!drv->rgb_sync)
			return -ENOMEM;
		drv->rgb_sync->cdev.name = "rgb";
		drv->rgb_sync->pdev = pdev;
		rc = led_classdev_register(&pdev->dev, &drv->rgb_sync->cdev);
		if (rc)
			return rc;
		rc = sysfs_create_group(&drv->rgb_sync->cdev.dev->kobj,
					&rgb_blink_attr_group);
		if (rc) {
			led_classdev_unregister(&drv->rgb_sync->cdev);
			return rc;
		}
	}

	for_each_available_child_of_node(node, temp) {
		struct qpnp_led_data *led = &drv->leds[parsed];
		const char *led_label, *def_trig, *def_state;

		led->pdev = pdev;
		led->regmap = regmap;
		led->base = base;

		rc = of_property_read_string(temp, "label", &led_label);
		if (rc < 0 || strcmp(led_label, "rgb")) {
			rc = -EINVAL;
			goto fail;
		}

		rc = of_property_read_string(temp, "linux,name", &led->cdev.name);
		if (rc < 0)
			goto fail;

		rc = of_property_read_u32(temp, "qcom,max-current",
					  &led->max_current);
		if (rc < 0)
			goto fail;

		rc = of_property_read_u32(temp, "qcom,id", &led->id);
		if (rc < 0)
			goto fail;

		led->cdev.default_trigger = LED_TRIGGER_DEFAULT;
		if (!of_property_read_string(temp, "linux,default-trigger",
					     &def_trig))
			led->cdev.default_trigger = def_trig;

		if (!of_property_read_string(temp, "qcom,default-state",
					     &def_state) &&
		    !strcmp(def_state, "on"))
			led->default_on = true;

		led->cdev.brightness_set = qpnp_led_set;
		led->cdev.brightness_get = qpnp_led_get;
		led->cdev.max_brightness = RGB_MAX_LEVEL;

		rc = qpnp_get_config_rgb(led, temp);
		if (rc < 0) {
			of_node_put(temp);
			goto fail;
		}

		mutex_init(&led->lock);
		INIT_WORK(&led->work, qpnp_led_work);

		led->in_order_command_processing =
			of_property_read_bool(temp, "qcom,in-order-command-processing");
		if (led->in_order_command_processing) {
			led->workqueue = alloc_ordered_workqueue("led_workqueue", 0);
			if (!led->workqueue) {
				mutex_destroy(&led->lock);
				of_node_put(temp);
				rc = -ENOMEM;
				goto fail;
			}
		}

		rc = qpnp_rgb_init(led);
		if (rc < 0) {
			if (led->rgb_cfg->pwm_cfg->pwm_dev)
				pwm_put(led->rgb_cfg->pwm_cfg->pwm_dev);
			if (led->workqueue)
				destroy_workqueue(led->workqueue);
			mutex_destroy(&led->lock);
			of_node_put(temp);
			goto fail;
		}

		rc = led_classdev_register(&pdev->dev, &led->cdev);
		if (rc) {
			if (led->rgb_cfg->pwm_cfg->pwm_dev)
				pwm_put(led->rgb_cfg->pwm_cfg->pwm_dev);
			if (led->workqueue)
				destroy_workqueue(led->workqueue);
			mutex_destroy(&led->lock);
			of_node_put(temp);
			goto fail;
		}

		if (led->rgb_cfg->pwm_cfg->mode == PWM_MODE) {
			rc = sysfs_create_group(&led->cdev.dev->kobj,
						&pwm_attr_group);
			if (rc) {
				parsed++;
				of_node_put(temp);
				goto fail;
			}
		}
		if (led->rgb_cfg->pwm_cfg->use_blink) {
			rc = sysfs_create_group(&led->cdev.dev->kobj,
						&blink_attr_group);
			if (!rc)
				rc = sysfs_create_group(&led->cdev.dev->kobj,
							&lpg_attr_group);
			if (rc) {
				parsed++;
				of_node_put(temp);
				goto fail;
			}
			if (drv->rgb_sync) {
				int idx = QPNP_ID_TO_RGB_IDX(led->id);

				if (idx >= 0 && idx < 3)
					drv->rgb_sync->led_data[idx] = led;
			}
		} else if (led->rgb_cfg->pwm_cfg->mode == LPG_MODE) {
			rc = sysfs_create_group(&led->cdev.dev->kobj,
						&lpg_attr_group);
			if (rc) {
				parsed++;
				of_node_put(temp);
				goto fail;
			}
		}

		if (led->default_on) {
			led->cdev.brightness = led->cdev.max_brightness;
			qpnp_rgb_set(led);
		} else {
			led->cdev.brightness = LED_OFF;
		}

		parsed++;
	}

	drv->num_leds = parsed;
	dev_set_drvdata(&pdev->dev, drv);
	dev_info(&pdev->dev, "registered %d QPNP RGB LEDs\n", parsed);
	return 0;

fail:
	qpnp_rgb_unregister_leds(drv, parsed);
	return rc;
}

static int qpnp_rgb_leds_remove(struct platform_device *pdev)
{
	struct qpnp_rgb_drvdata *drv = dev_get_drvdata(&pdev->dev);

	if (drv)
		qpnp_rgb_unregister_leds(drv, drv->num_leds);
	return 0;
}

static const struct of_device_id qpnp_rgb_of_match[] = {
	{ .compatible = "qcom,leds-qpnp", },
	{ },
};
MODULE_DEVICE_TABLE(of, qpnp_rgb_of_match);

static struct platform_driver qpnp_rgb_leds_driver = {
	.driver = {
		.name		= "qcom,leds-qpnp",
		.of_match_table	= qpnp_rgb_of_match,
	},
	.probe	= qpnp_rgb_leds_probe,
	.remove	= qpnp_rgb_leds_remove,
};
module_platform_driver(qpnp_rgb_leds_driver);

MODULE_DESCRIPTION("Sony QPNP RGB LED driver");
MODULE_LICENSE("GPL v2");
