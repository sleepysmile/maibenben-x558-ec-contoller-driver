// SPDX-License-Identifier: MIT OR GPL-2.0-only
/* MAIBENBEN MaiBook X558 keyboard and safe manual fan control driver. */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/acpi.h>
#include <linux/dmi.h>
#include <linux/hwmon.h>
#include <linux/led-class-multicolor.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/wmi.h>

#define UNIWILL_WMI_MGMT_GUID "ABBC0F6F-8EA1-11D1-00A0-C90629100000"
#define UNIWILL_WMI_EVENT_GUID "ABBC0F72-8EA1-11D1-00A0-C90629100000"
#define UNIWILL_WMI_METHOD_EC 4
#define UNIWILL_WMI_FUNCTION_WRITE 0
#define UNIWILL_WMI_FUNCTION_READ 1

#define EC_KBD_RGB_MODE 0x0767
#define EC_KBD_RGB_MODE_APPLY BIT(5)
#define EC_KBD_RED 0x0769
#define EC_KBD_GREEN 0x076a
#define EC_KBD_BLUE 0x076b
#define EC_KBD_STATUS 0x078c
#define EC_KBD_STATUS_APPLY BIT(4)
#define EC_KBD_BRIGHTNESS_SHIFT 5
#define EC_KBD_MAX_BRIGHTNESS 4

#define UNIWILL_MODE_CHANGE_EVENT 0x0b0
#define EC_PERFORMANCE_MODE 0x0751
#define EC_PERFORMANCE_MODE_ENABLE 0x0741
#define EC_PERFORMANCE_PROFILE_MASK 0xb0
#define EC_PERFORMANCE_OFFICE 0xa0
#define EC_PERFORMANCE_GAMING 0x00
#define EC_PERFORMANCE_TURBO 0x10

#define EC_FAN_CONTROL_CAPS 0x078e
#define EC_FAN_CONTROL_SUPPORTED BIT(6)
#define EC_FAN_FULL_SPEED BIT(6)
#define EC_MAIN_FAN_RPM_HIGH 0x0464
#define EC_SECONDARY_FAN_RPM_HIGH 0x046c
#define EC_FAN_TABLE_SELECT 0x07c5
#define EC_FAN_TABLE_SELECT_BIT BIT(7)
#define EC_FAN_TABLE_ENABLE 0x07c6
#define EC_FAN_TABLE_ENABLE_BIT BIT(2)
#define EC_CPU_TABLE_END 0x0f00
#define EC_CPU_TABLE_START 0x0f10
#define EC_CPU_TABLE_SPEED 0x0f20
#define EC_GPU_TABLE_END 0x0f30
#define EC_GPU_TABLE_START 0x0f40
#define EC_GPU_TABLE_SPEED 0x0f50
#define EC_FAN1_IMMEDIATE 0x1804
#define EC_FAN2_IMMEDIATE 0x1809
#define EC_CPU_TEMP 0x043e
#define EC_GPU_TEMP 0x044f
#define EC_FAN_MAX 200
#define MIN_PWM 64

struct x558 {
	struct led_classdev_mc led;
	struct mc_subled colors[3];
	struct device *hwmon;
	struct work_struct mode_work;
	/* Serializes every EC transaction, including complete multi-write updates. */
	struct mutex ec_lock;
	bool profile_control_enabled;
	u8 pwm[2];
	bool manual;
	bool manual_transaction_started;
};

static int x558_wmi_ec_locked(u8 function, u32 argument, u32 *result)
{
	u32 input[10] = { };
	struct acpi_buffer in = { sizeof(input), input };
	struct acpi_buffer out = { ACPI_ALLOCATE_BUFFER, NULL };
	union acpi_object *object;
	acpi_status status;
	int ret = 0;

	input[0] = argument;
	((u8 *)input)[5] = function;
	status = wmi_evaluate_method(UNIWILL_WMI_MGMT_GUID, 0,
				     UNIWILL_WMI_METHOD_EC, &in, &out);
	if (ACPI_FAILURE(status)) {
		ret = -EIO;
		goto out_free;
	}

	object = out.pointer;
	if (!object || object->type != ACPI_TYPE_BUFFER ||
	    object->buffer.length < sizeof(*result)) {
		ret = -EIO;
		goto out_free;
	}
	memcpy(result, object->buffer.pointer, sizeof(*result));
	if (*result == 0xfefefefe)
		ret = -EIO;

out_free:
	kfree(out.pointer);
	return ret;
}

/* Callers hold ec_lock so a logical EC update cannot be interleaved. */
static int x558_ec_read_locked(u16 address, u8 *value)
{
	u32 result;
	int ret;

	ret = x558_wmi_ec_locked(UNIWILL_WMI_FUNCTION_READ, address, &result);
	if (!ret)
		*value = result;
	return ret;
}

static int x558_ec_write_locked(u16 address, u8 value)
{
	u32 result;

	return x558_wmi_ec_locked(UNIWILL_WMI_FUNCTION_WRITE,
				  address | ((u32)value << 16), &result);
}

static u8 x558_colour_to_ec(u8 value)
{
	return value * 200 / (U8_MAX * 4);
}

static int x558_turn_off_keyboard_locked(struct x558 *x558)
{
	u8 status;
	int ret;

	ret = x558_ec_read_locked(EC_KBD_STATUS, &status);
	if (ret)
		return ret;
	status &= GENMASK(3, 0);
	status |= EC_KBD_STATUS_APPLY;
	return x558_ec_write_locked(EC_KBD_STATUS, status);
}

static int x558_set_brightness(struct led_classdev *cdev,
			       enum led_brightness brightness)
{
	struct led_classdev_mc *mcled = lcdev_to_mccdev(cdev);
	struct x558 *x558 = container_of(mcled, struct x558, led);
	u8 status;
	int ret;

	if (brightness > EC_KBD_MAX_BRIGHTNESS)
		return -EINVAL;

	mutex_lock(&x558->ec_lock);
	/* A zero RGB triplet makes this EC restore a firmware default colour. */
	if (!brightness || (!x558->colors[0].intensity &&
			    !x558->colors[1].intensity &&
			    !x558->colors[2].intensity)) {
		ret = x558_turn_off_keyboard_locked(x558);
		goto out_unlock;
	}

	ret = x558_ec_write_locked(EC_KBD_RED,
				   x558_colour_to_ec(x558->colors[0].intensity));
	if (ret)
		goto out_unlock;
	ret = x558_ec_write_locked(EC_KBD_GREEN,
				   x558_colour_to_ec(x558->colors[1].intensity));
	if (ret)
		goto out_unlock;
	ret = x558_ec_write_locked(EC_KBD_BLUE,
				   x558_colour_to_ec(x558->colors[2].intensity));
	if (ret)
		goto out_unlock;
	ret = x558_ec_read_locked(EC_KBD_RGB_MODE, &status);
	if (ret)
		goto out_unlock;
	ret = x558_ec_write_locked(EC_KBD_RGB_MODE, status | EC_KBD_RGB_MODE_APPLY);
	if (ret)
		goto out_unlock;
	ret = x558_ec_read_locked(EC_KBD_STATUS, &status);
	if (!ret) {
		status &= GENMASK(3, 0);
		status |= brightness << EC_KBD_BRIGHTNESS_SHIFT;
		status |= EC_KBD_STATUS_APPLY;
		ret = x558_ec_write_locked(EC_KBD_STATUS, status);
	}

out_unlock:
	mutex_unlock(&x558->ec_lock);
	return ret;
}

static void x558_cycle_performance_profile(struct work_struct *work)
{
	struct x558 *x558 = container_of(work, struct x558, mode_work);
	u8 mode, next;
	int ret;

	mutex_lock(&x558->ec_lock);
	ret = x558_ec_write_locked(EC_PERFORMANCE_MODE_ENABLE, 1);
	if (ret)
		goto out_unlock;
	x558->profile_control_enabled = true;
	ret = x558_ec_read_locked(EC_PERFORMANCE_MODE, &mode);
	if (ret)
		goto out_unlock;
	next = mode & ~EC_PERFORMANCE_PROFILE_MASK;
	switch (mode & EC_PERFORMANCE_PROFILE_MASK) {
	case EC_PERFORMANCE_OFFICE:
		next |= EC_PERFORMANCE_GAMING;
		break;
	case EC_PERFORMANCE_GAMING:
		next |= EC_PERFORMANCE_TURBO;
		break;
	default:
		next |= EC_PERFORMANCE_OFFICE;
		break;
	}
	ret = x558_ec_write_locked(EC_PERFORMANCE_MODE, next);

out_unlock:
	mutex_unlock(&x558->ec_lock);
	if (ret)
		pr_warn("cannot switch EC performance profile: %d\n", ret);
}

static int x558_set_fan_locked(struct x558 *x558, int index, u8 pwm)
{
	u8 ec_speed = DIV_ROUND_CLOSEST(pwm * EC_FAN_MAX, U8_MAX);
	u16 table_speed = index ? EC_GPU_TABLE_SPEED : EC_CPU_TABLE_SPEED;
	u16 immediate = index ? EC_FAN2_IMMEDIATE : EC_FAN1_IMMEDIATE;
	int ret;

	ret = x558_ec_write_locked(table_speed, ec_speed);
	if (ret)
		return ret;
	ret = x558_ec_write_locked(immediate, ec_speed);
	if (!ret)
		x558->pwm[index] = pwm;
	return ret;
}

static int x558_read_fan_rpm_locked(int index, long *rpm)
{
	u16 address = index ? EC_SECONDARY_FAN_RPM_HIGH : EC_MAIN_FAN_RPM_HIGH;
	u8 high;
	u8 low;
	int ret;

	ret = x558_ec_read_locked(address, &high);
	if (ret)
		return ret;
	ret = x558_ec_read_locked(address + 1, &low);
	if (!ret)
		*rpm = (high << 8) | low;
	return ret;
}

static int x558_enable_auto_locked(struct x558 *x558);

static int x558_check_fan_boost_locked(void)
{
	u8 value;
	int ret;

	ret = x558_ec_read_locked(EC_PERFORMANCE_MODE, &value);
	if (ret)
		return ret;
	/* Fan control only reads 0x0751; profile writes belong to the mode button. */
	if (value & EC_FAN_FULL_SPEED)
		return -EBUSY;
	return 0;
}

static int x558_enable_manual_locked(struct x558 *x558)
{
	u8 value;
	u16 i;
	int ret;

	ret = x558_check_fan_boost_locked();
	if (ret)
		return ret;
	ret = x558_ec_read_locked(EC_FAN_TABLE_SELECT, &value);
	if (ret)
		return ret;
	/* Every error from here must restore the firmware fan curve. */
	x558->manual_transaction_started = true;
	ret = x558_ec_write_locked(EC_FAN_TABLE_SELECT,
				   value | EC_FAN_TABLE_SELECT_BIT);
	if (ret)
		goto restore_auto;

	ret = x558_ec_write_locked(EC_CPU_TABLE_END, 115);
	ret |= x558_ec_write_locked(EC_CPU_TABLE_START, 0);
	ret |= x558_ec_write_locked(EC_CPU_TABLE_SPEED, EC_FAN_MAX / 2);
	ret |= x558_ec_write_locked(EC_GPU_TABLE_END, 120);
	ret |= x558_ec_write_locked(EC_GPU_TABLE_START, 0);
	ret |= x558_ec_write_locked(EC_GPU_TABLE_SPEED, EC_FAN_MAX / 2);
	if (ret)
		goto restore_auto;
	for (i = 1; i < 16; i++) {
		ret = x558_ec_write_locked(EC_CPU_TABLE_END + i, 115 + i + 1);
		ret |= x558_ec_write_locked(EC_CPU_TABLE_START + i, 115 + i);
		ret |= x558_ec_write_locked(EC_CPU_TABLE_SPEED + i, EC_FAN_MAX);
		ret |= x558_ec_write_locked(EC_GPU_TABLE_END + i, 115 + i + 1);
		ret |= x558_ec_write_locked(EC_GPU_TABLE_START + i, 115 + i);
		ret |= x558_ec_write_locked(EC_GPU_TABLE_SPEED + i, EC_FAN_MAX);
		if (ret)
			goto restore_auto;
	}
	ret = x558_ec_read_locked(EC_FAN_TABLE_ENABLE, &value);
	if (ret)
		goto restore_auto;
	ret = x558_ec_write_locked(EC_FAN_TABLE_ENABLE,
				   value | EC_FAN_TABLE_ENABLE_BIT);
	if (ret)
		goto restore_auto;
	ret = x558_set_fan_locked(x558, 0, 128);
	if (!ret)
		ret = x558_set_fan_locked(x558, 1, 128);
	if (!ret) {
		x558->manual = true;
		return 0;
	}

restore_auto:
	x558_enable_auto_locked(x558);
	return ret;
}

static int x558_enable_auto_locked(struct x558 *x558)
{
	u8 value;
	int ret, result = 0;

	if (!x558->manual_transaction_started)
		return 0;
	/* A failed rollback must not leave the PWM write path enabled. */
	x558->manual = false;
	ret = x558_ec_read_locked(EC_FAN_TABLE_ENABLE, &value);
	if (ret) {
		result = ret;
	} else {
		ret = x558_ec_write_locked(EC_FAN_TABLE_ENABLE,
					   value & ~EC_FAN_TABLE_ENABLE_BIT);
		if (ret)
			result = ret;
	}
	ret = x558_ec_read_locked(EC_FAN_TABLE_SELECT, &value);
	if (ret) {
		if (!result)
			result = ret;
	} else {
		ret = x558_ec_write_locked(EC_FAN_TABLE_SELECT,
					   value & ~EC_FAN_TABLE_SELECT_BIT);
		if (ret && !result)
			result = ret;
	}
	if (!result)
		x558->manual_transaction_started = false;
	else
		pr_err_ratelimited("cannot restore automatic fan control: %d\n",
				   result);
	return result;
}

static umode_t x558_hwmon_visible(const void *data, enum hwmon_sensor_types type,
				  u32 attr, int channel)
{
	switch (type) {
	case hwmon_temp:
		return attr == hwmon_temp_input && channel < 2 ? 0444 : 0;
	case hwmon_fan:
		return attr == hwmon_fan_input && channel < 2 ? 0444 : 0;
	case hwmon_pwm:
		return channel < 2 && (attr == hwmon_pwm_input ||
			attr == hwmon_pwm_enable) ? 0644 : 0;
	default:
		return 0;
	}
}

static int x558_hwmon_read(struct device *dev, enum hwmon_sensor_types type,
			   u32 attr, int channel, long *val)
{
	struct x558 *x558 = dev_get_drvdata(dev);
	u8 value;
	int ret;

	mutex_lock(&x558->ec_lock);
	if (type == hwmon_temp && attr == hwmon_temp_input && channel < 2) {
		ret = x558_ec_read_locked(channel ? EC_GPU_TEMP : EC_CPU_TEMP, &value);
		if (!ret)
			*val = value * 1000;
	} else if (type == hwmon_fan && attr == hwmon_fan_input && channel < 2) {
		ret = x558_read_fan_rpm_locked(channel, val);
	} else if (type == hwmon_pwm && channel < 2 && attr == hwmon_pwm_input) {
		*val = x558->pwm[channel];
		ret = 0;
	} else if (type == hwmon_pwm && channel < 2 && attr == hwmon_pwm_enable) {
		if (!x558->manual && x558->manual_transaction_started) {
			ret = -EIO;
		} else {
			*val = x558->manual ? 1 : 2;
			ret = 0;
		}
	} else {
		ret = -EOPNOTSUPP;
	}
	mutex_unlock(&x558->ec_lock);
	return ret;
}

static int x558_hwmon_write(struct device *dev, enum hwmon_sensor_types type,
			    u32 attr, int channel, long val)
{
	struct x558 *x558 = dev_get_drvdata(dev);
	int ret;

	if (type != hwmon_pwm || channel >= 2)
		return -EOPNOTSUPP;
	mutex_lock(&x558->ec_lock);
	if (attr == hwmon_pwm_enable) {
		if (val == 1) {
			if (x558->manual) {
				ret = x558_check_fan_boost_locked();
			} else if (x558->manual_transaction_started) {
				ret = x558_enable_auto_locked(x558);
				if (!ret)
					ret = x558_enable_manual_locked(x558);
			} else {
				ret = x558_enable_manual_locked(x558);
			}
		} else if (val == 2) {
			ret = x558_enable_auto_locked(x558);
		} else {
			ret = -EINVAL;
		}
	} else if (attr == hwmon_pwm_input) {
		if (!x558->manual)
			ret = -EBUSY;
		else if (val < MIN_PWM || val > U8_MAX)
			ret = -ERANGE;
		else {
			ret = x558_check_fan_boost_locked();
			if (!ret)
				ret = x558_set_fan_locked(x558, channel, val);
			if (ret && ret != -EBUSY)
				x558_enable_auto_locked(x558);
		}
	} else {
		ret = -EOPNOTSUPP;
	}
	mutex_unlock(&x558->ec_lock);
	return ret;
}

static const struct hwmon_ops x558_hwmon_ops = {
	.is_visible = x558_hwmon_visible,
	.read = x558_hwmon_read,
	.write = x558_hwmon_write,
};

static const struct hwmon_channel_info *const x558_hwmon_info[] = {
	HWMON_CHANNEL_INFO(temp, HWMON_T_INPUT, HWMON_T_INPUT),
	HWMON_CHANNEL_INFO(fan, HWMON_F_INPUT, HWMON_F_INPUT),
	HWMON_CHANNEL_INFO(pwm, HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE),
	NULL,
};

static const struct hwmon_chip_info x558_hwmon_chip_info = {
	.ops = &x558_hwmon_ops,
	.info = x558_hwmon_info,
};

static const struct dmi_system_id x558_dmi[] = {
	{ .matches = {
		DMI_MATCH(DMI_SYS_VENDOR, "MAIBENBEN"),
		DMI_MATCH(DMI_BOARD_NAME, "X558"),
	} },
	{ }
};

static void x558_notify(struct wmi_device *wdev, union acpi_object *obj)
{
	struct x558 *x558 = dev_get_drvdata(&wdev->dev);

	if (x558 && obj && obj->type == ACPI_TYPE_INTEGER &&
	    obj->integer.value == UNIWILL_MODE_CHANGE_EVENT)
		schedule_work(&x558->mode_work);
}

static ssize_t performance_mode_raw_show(struct device *dev,
					 struct device_attribute *attr, char *buf)
{
	struct x558 *x558 = dev_get_drvdata(dev);
	u8 mode;
	int ret;

	mutex_lock(&x558->ec_lock);
	ret = x558_ec_read_locked(EC_PERFORMANCE_MODE, &mode);
	mutex_unlock(&x558->ec_lock);
	if (ret)
		return ret;

	return sysfs_emit(buf, "0x%02x\n", mode);
}
static DEVICE_ATTR_RO(performance_mode_raw);

static struct attribute *x558_attrs[] = {
	&dev_attr_performance_mode_raw.attr,
	NULL,
};

static const struct attribute_group x558_attr_group = {
	.attrs = x558_attrs,
};

static int x558_probe(struct wmi_device *wdev, const void *context)
{
	struct x558 *x558;
	u8 caps;
	int ret;

	if (!dmi_check_system(x558_dmi) || !wmi_has_guid(UNIWILL_WMI_MGMT_GUID))
		return -ENODEV;
	x558 = devm_kzalloc(&wdev->dev, sizeof(*x558), GFP_KERNEL);
	if (!x558)
		return -ENOMEM;
	mutex_init(&x558->ec_lock);
	INIT_WORK(&x558->mode_work, x558_cycle_performance_profile);
	x558->colors[0] = (struct mc_subled) {
		.color_index = LED_COLOR_ID_RED,
		.intensity = U8_MAX,
	};
	x558->colors[1] = (struct mc_subled) {
		.color_index = LED_COLOR_ID_GREEN,
		.intensity = U8_MAX,
	};
	x558->colors[2] = (struct mc_subled) {
		.color_index = LED_COLOR_ID_BLUE,
		.intensity = U8_MAX,
	};
	x558->led.led_cdev.name = "maibenben:multicolor:kbd_backlight";
	x558->led.led_cdev.max_brightness = EC_KBD_MAX_BRIGHTNESS;
	x558->led.led_cdev.brightness = 0;
	x558->led.led_cdev.flags = LED_CORE_SUSPENDRESUME;
	x558->led.led_cdev.brightness_set_blocking = x558_set_brightness;
	x558->led.num_colors = ARRAY_SIZE(x558->colors);
	x558->led.subled_info = x558->colors;
	ret = devm_led_classdev_multicolor_register(&wdev->dev, &x558->led);
	if (ret)
		return dev_err_probe(&wdev->dev, ret, "cannot register keyboard LED\n");
	dev_set_drvdata(&wdev->dev, x558);
	mutex_lock(&x558->ec_lock);
	ret = x558_turn_off_keyboard_locked(x558);
	mutex_unlock(&x558->ec_lock);
	if (ret)
		dev_warn(&wdev->dev, "cannot turn off keyboard backlight: %d\n", ret);
	ret = devm_device_add_group(&wdev->dev, &x558_attr_group);
	if (ret)
		return dev_err_probe(&wdev->dev, ret,
			"cannot register performance mode attribute\n");

	mutex_lock(&x558->ec_lock);
	ret = x558_ec_read_locked(EC_FAN_CONTROL_CAPS, &caps);
	mutex_unlock(&x558->ec_lock);
	if (ret) {
		dev_warn(&wdev->dev, "fan control capability unavailable: %d\n", ret);
		return 0;
	}
	if (!(caps & EC_FAN_CONTROL_SUPPORTED)) {
		dev_info(&wdev->dev, "EC does not support manual fan control\n");
		return 0;
	}
	x558->hwmon = hwmon_device_register_with_info(&wdev->dev, "maibenben_x558",
						    x558, &x558_hwmon_chip_info,
						    NULL);
	if (IS_ERR(x558->hwmon))
		return dev_err_probe(&wdev->dev, PTR_ERR(x558->hwmon),
				     "cannot register hwmon\n");
	return 0;
}

static void x558_remove(struct wmi_device *wdev)
{
	struct x558 *x558 = dev_get_drvdata(&wdev->dev);
	int ret;

	cancel_work_sync(&x558->mode_work);
	/* Drain sysfs writes before restoring firmware fan control. */
	if (x558->hwmon)
		hwmon_device_unregister(x558->hwmon);
	mutex_lock(&x558->ec_lock);
	x558_enable_auto_locked(x558);
	if (x558->profile_control_enabled) {
		ret = x558_ec_write_locked(EC_PERFORMANCE_MODE_ENABLE, 0);
		if (ret)
			dev_warn(&wdev->dev, "cannot disable profile control: %d\n", ret);
	}
	mutex_unlock(&x558->ec_lock);
}

static const struct wmi_device_id x558_id_table[] = {
	{ .guid_string = UNIWILL_WMI_EVENT_GUID },
	{ }
};
MODULE_DEVICE_TABLE(wmi, x558_id_table);

static struct wmi_driver x558_driver = {
	.driver = { .name = "maibenben-x558" },
	.id_table = x558_id_table,
	.probe = x558_probe,
	.remove = x558_remove,
	.notify = x558_notify,
};
module_wmi_driver(x558_driver);

MODULE_AUTHOR("MAIBENBEN X558 community");
MODULE_DESCRIPTION("MAIBENBEN X558 RGB keyboard and safe manual fan control");
MODULE_LICENSE("Dual MIT/GPL");
