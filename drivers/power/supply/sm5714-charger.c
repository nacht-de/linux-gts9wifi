// SPDX-License-Identifier: GPL-2.0-only
/*
 * Silicon Mitus SM5714 battery charger driver
 */

#include <linux/array_size.h>
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/i2c.h>
#include <linux/iio/consumer.h>
#include <linux/jiffies.h>
#include <linux/limits.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/pm.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/workqueue.h>

#define SM5714_CHG_REG_STATUS1		0x0d
#define SM5714_CHG_REG_STATUS2		0x0e
#define SM5714_CHG_REG_CNTL1		0x13
#define SM5714_CHG_REG_CNTL2		0x14
#define SM5714_CHG_REG_VBUSCNTL		0x15
#define SM5714_CHG_REG_CHGCNTL2		0x18
#define SM5714_CHG_REG_CHGCNTL4		0x1a
#define SM5714_CHG_REG_CHGCNTL5		0x1b
#define SM5714_CHG_REG_WDTCNTL		0x22

#define SM5714_CHG_STATUS1_VBUS_POK	BIT(0)
#define SM5714_CHG_STATUS2_WDT_EXPIRED	BIT(7)
#define SM5714_CHG_CNTL1_CHARGE		BIT(3)
#define SM5714_CHG_CNTL2_MODE		GENMASK(3, 0)
#define SM5714_CHG_CNTL2_MODE_CHARGE	0x5
#define SM5714_CHG_VBUSCNTL_LIMIT	GENMASK(6, 0)
#define SM5714_CHG_CHGCNTL2_CURRENT	GENMASK(7, 0)
#define SM5714_CHG_CHGCNTL4_VOLTAGE	GENMASK(5, 0)
#define SM5714_CHG_CHGCNTL4_AUTOSTOP	BIT(6)
#define SM5714_CHG_CHGCNTL5_TOPOFF	GENMASK(4, 0)
#define SM5714_CHG_WDTCNTL_ENABLE	BIT(0)
#define SM5714_CHG_WDTCNTL_TIME		GENMASK(2, 1)
#define SM5714_CHG_WDTCNTL_TIME_90S	(0x2 << 1)
#define SM5714_CHG_WDTCNTL_FEED		BIT(3)
#define SM5714_CHG_WDTCNTL_CLEAR	BIT(6)

#define SM5714_MUIC_I2C_ADDR		0x25
#define SM5714_MUIC_REG_DEVICETYPE1	0x07

#define SM5714_MUIC_DEVICETYPE1_SDP	BIT(1)
#define SM5714_MUIC_DEVICETYPE1_DCP	BIT(2)
#define SM5714_MUIC_DEVICETYPE1_CDP	BIT(3)
#define SM5714_MUIC_DEVICETYPE1_U200	BIT(4)
#define SM5714_MUIC_DEVICETYPE1_LO_TA	BIT(7)

/* Input current limit */
#define SM5714_CHG_INPUT_BASE_UA	100000
#define SM5714_CHG_INPUT_STEP_UA	25000
#define SM5714_CHG_INPUT_DEFAULT_UA	500000
#define SM5714_CHG_INPUT_BC12_UA	1500000
#define SM5714_CHG_INPUT_HOT_UA		1800000
#define SM5714_CHG_INPUT_MAX_UA		3000000

/* Battery charge current */
#define SM5714_CHG_CURRENT_STEP_UA	15625
#define SM5714_CHG_CURRENT_MIN_UA	500000
#define SM5714_CHG_CURRENT_MAX_UA	3500000

/* Battery charge voltage */
#define SM5714_CHG_VOLTAGE_BASE_UV	3990000
#define SM5714_CHG_VOLTAGE_STEP_UV	10000
#define SM5714_CHG_VOLTAGE_MIN_UV	4050000
#define SM5714_CHG_VOLTAGE_MAX_UV	4620000

/* Current at the end of charging */
#define SM5714_CHG_TOPOFF_STEP_UA	25000
#define SM5714_CHG_TOPOFF_MIN_UA	100000
#define SM5714_CHG_TOPOFF_MAX_UA	800000

#define SM5714_CHG_INTERVAL_S		10
#define SM5714_CHG_TEMP_HYST		19	/* 0.1 degrees Celsius */
#define SM5714_CHG_CHIP_HOT		80000	/* 0.001 degrees Celsius */
#define SM5714_CHG_CHIP_HYST		3000	/* 0.001 degrees Celsius */
#define SM5714_CHG_FULL_MARGIN_UV	50000
#define SM5714_CHG_MAX_CHARGE		185	/* percent of the design capacity */

struct sm5714_chg {
	struct device *dev;
	struct regmap *regmap;
	struct regmap *regmap_muic;
	struct power_supply *psy;
	struct power_supply_battery_info *info;
	struct iio_channel *chip_temp;
	struct delayed_work work;
	int input_ua;
	int battery_ua;
	int charge_uah;	/* since last plugged in, full or discharging */
	int fault;	/* stays until the cable is unplugged */
	bool charging;
	bool chip_hot;
	int status;
	int health;
};

struct sm5714_chg_battery {
	int temp;
	int voltage_uv;
	int current_ua;
	int current_avg_ua;
};

static const struct regmap_config sm5714_chg_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
};

static int sm5714_chg_get_online(struct sm5714_chg *chg, int *online)
{
	unsigned int val;
	int ret;

	ret = regmap_read(chg->regmap, SM5714_CHG_REG_STATUS1, &val);
	if (ret)
		return ret;

	*online = !!(val & SM5714_CHG_STATUS1_VBUS_POK);

	return 0;
}

static int sm5714_chg_get_usb_type(struct sm5714_chg *chg, int *type)
{
	unsigned int val;
	int ret;

	ret = regmap_read(chg->regmap_muic, SM5714_MUIC_REG_DEVICETYPE1, &val);
	if (ret)
		return ret;

	/* These two aren't BC1.2 types */
	if (val & (SM5714_MUIC_DEVICETYPE1_LO_TA | SM5714_MUIC_DEVICETYPE1_U200))
		*type = POWER_SUPPLY_USB_TYPE_UNKNOWN;
	else if (val & SM5714_MUIC_DEVICETYPE1_CDP)
		*type = POWER_SUPPLY_USB_TYPE_CDP;
	else if (val & SM5714_MUIC_DEVICETYPE1_DCP)
		*type = POWER_SUPPLY_USB_TYPE_DCP;
	else if (val & SM5714_MUIC_DEVICETYPE1_SDP)
		*type = POWER_SUPPLY_USB_TYPE_SDP;
	else
		*type = POWER_SUPPLY_USB_TYPE_UNKNOWN;

	return 0;
}

static int sm5714_chg_get_usb_current(struct sm5714_chg *chg, int *current_ua)
{
	union power_supply_propval val;
	int type, ret;

	ret = sm5714_chg_get_usb_type(chg, &type);
	if (ret)
		return ret;

	switch (type) {
	case POWER_SUPPLY_USB_TYPE_CDP:
	case POWER_SUPPLY_USB_TYPE_DCP:
		*current_ua = SM5714_CHG_INPUT_BC12_UA;
		break;
	default:
		*current_ua = SM5714_CHG_INPUT_DEFAULT_UA;
		break;
	}

	/* Without a USB Type-C controller, only the type of the port counts */
	ret = power_supply_get_property_from_supplier(chg->psy,
						      POWER_SUPPLY_PROP_CURRENT_MAX,
						      &val);
	if (!ret)
		*current_ua = clamp(val.intval, *current_ua, SM5714_CHG_INPUT_MAX_UA);

	return 0;
}

static int sm5714_chg_limit_hot(struct sm5714_chg *chg, int *input_ua)
{
	int limit = SM5714_CHG_CHIP_HOT;
	int temp, ret;

	if (chg->chip_temp) {
		ret = iio_read_channel_processed(chg->chip_temp, &temp);
		if (ret < 0)
			return ret;

		if (chg->chip_hot)
			limit -= SM5714_CHG_CHIP_HYST;
		chg->chip_hot = temp >= limit;
	}

	if (chg->chip_hot)
		*input_ua = min(*input_ua, SM5714_CHG_INPUT_HOT_UA);

	return 0;
}

static int sm5714_chg_get_battery(struct sm5714_chg_battery *bat)
{
	union power_supply_propval val;
	struct power_supply *gauge;
	int ret;

	gauge = power_supply_get_by_name("sm5714-fuel-gauge");
	if (!gauge)
		return -ENODEV;

	ret = power_supply_get_property(gauge, POWER_SUPPLY_PROP_TEMP, &val);
	if (ret)
		goto out;
	bat->temp = val.intval;

	ret = power_supply_get_property(gauge, POWER_SUPPLY_PROP_VOLTAGE_NOW, &val);
	if (ret)
		goto out;
	bat->voltage_uv = val.intval;

	ret = power_supply_get_property(gauge, POWER_SUPPLY_PROP_CURRENT_NOW, &val);
	if (ret)
		goto out;
	bat->current_ua = val.intval;

	ret = power_supply_get_property(gauge, POWER_SUPPLY_PROP_CURRENT_AVG, &val);
	if (ret)
		goto out;
	bat->current_avg_ua = val.intval;

out:
	power_supply_put(gauge);

	return ret;
}

static int sm5714_chg_get_health(struct sm5714_chg *chg,
				 const struct sm5714_chg_battery *bat)
{
	const struct power_supply_battery_info *info = chg->info;
	int max_uah = info->charge_full_design_uah / 100 * SM5714_CHG_MAX_CHARGE;
	int hyst = 0;

	if (bat->voltage_uv > info->overvoltage_limit_uv)
		chg->fault = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
	else if (chg->charge_uah > max_uah)
		chg->fault = POWER_SUPPLY_HEALTH_SAFETY_TIMER_EXPIRE;

	if (chg->fault)
		return chg->fault;

	if (chg->health != POWER_SUPPLY_HEALTH_GOOD)
		hyst = SM5714_CHG_TEMP_HYST;

	if (bat->temp <= info->temp_min * 10 + hyst)
		return POWER_SUPPLY_HEALTH_COLD;
	if (bat->temp >= info->temp_alert_max * 10 - hyst)
		return POWER_SUPPLY_HEALTH_HOT;

	return POWER_SUPPLY_HEALTH_GOOD;
}

static bool sm5714_chg_is_full(struct sm5714_chg *chg,
			       const struct sm5714_chg_battery *bat)
{
	const struct power_supply_battery_info *info = chg->info;
	int full_uv = info->constant_charge_voltage_max_uv - SM5714_CHG_FULL_MARGIN_UV;
	int term_ua = info->charge_term_current_ua;

	if (chg->status == POWER_SUPPLY_STATUS_FULL)
		return bat->voltage_uv > info->charge_restart_voltage_uv;

	if (!chg->charging)
		return false;

	/* The current is also low when the system uses most of the input */
	if (bat->voltage_uv < full_uv)
		return false;

	if (bat->current_ua <= 0 || bat->current_ua >= term_ua)
		return false;

	return bat->current_avg_ua > 0 && bat->current_avg_ua < term_ua;
}

static int sm5714_chg_set_current(struct sm5714_chg *chg, int input_ua)
{
	int ret;

	chg->input_ua = input_ua;
	chg->battery_ua = min(input_ua, chg->info->constant_charge_current_max_ua);

	ret = regmap_update_bits(chg->regmap, SM5714_CHG_REG_VBUSCNTL,
				 SM5714_CHG_VBUSCNTL_LIMIT,
				 (input_ua - SM5714_CHG_INPUT_BASE_UA) /
				 SM5714_CHG_INPUT_STEP_UA);
	if (ret)
		return ret;

	return regmap_update_bits(chg->regmap, SM5714_CHG_REG_CHGCNTL2,
				  SM5714_CHG_CHGCNTL2_CURRENT,
				  chg->battery_ua / SM5714_CHG_CURRENT_STEP_UA);
}

static int sm5714_chg_update_current(struct sm5714_chg *chg, int temp)
{
	int input_ua = SM5714_CHG_INPUT_DEFAULT_UA;
	int ret;

	if (temp > chg->info->temp_alert_min * 10) {
		ret = sm5714_chg_get_usb_current(chg, &input_ua);
		if (ret)
			return ret;

		ret = sm5714_chg_limit_hot(chg, &input_ua);
		if (ret)
			return ret;
	}

	return sm5714_chg_set_current(chg, input_ua);
}

static int sm5714_chg_feed_watchdog(struct sm5714_chg *chg)
{
	unsigned int val;
	int ret;

	ret = regmap_read(chg->regmap, SM5714_CHG_REG_STATUS2, &val);
	if (ret)
		return ret;

	if (val & SM5714_CHG_STATUS2_WDT_EXPIRED) {
		if (chg->charging)
			return -ETIMEDOUT;

		ret = regmap_write_bits(chg->regmap, SM5714_CHG_REG_WDTCNTL,
					SM5714_CHG_WDTCNTL_CLEAR,
					SM5714_CHG_WDTCNTL_CLEAR);
		if (ret)
			return ret;
	}

	ret = regmap_update_bits(chg->regmap, SM5714_CHG_REG_WDTCNTL,
				 SM5714_CHG_WDTCNTL_TIME |
				 SM5714_CHG_WDTCNTL_ENABLE,
				 SM5714_CHG_WDTCNTL_TIME_90S |
				 SM5714_CHG_WDTCNTL_ENABLE);
	if (ret)
		return ret;

	return regmap_write_bits(chg->regmap, SM5714_CHG_REG_WDTCNTL,
				 SM5714_CHG_WDTCNTL_FEED,
				 SM5714_CHG_WDTCNTL_FEED);
}

static int sm5714_chg_start(struct sm5714_chg *chg)
{
	int input_ua = chg->input_ua;
	int ret;

	ret = sm5714_chg_feed_watchdog(chg);
	if (ret || chg->charging)
		return ret;

	/* Start with a low input current, like Samsung's driver */
	ret = sm5714_chg_set_current(chg, SM5714_CHG_INPUT_DEFAULT_UA);
	if (ret)
		return ret;

	msleep(20);

	ret = regmap_set_bits(chg->regmap, SM5714_CHG_REG_CNTL1,
			      SM5714_CHG_CNTL1_CHARGE);
	if (ret)
		return ret;

	chg->charging = true;

	return sm5714_chg_set_current(chg, input_ua);
}

static int sm5714_chg_stop(struct sm5714_chg *chg)
{
	int ret;

	chg->charging = false;

	/* If this fails, the watchdog has to stay on */
	ret = regmap_clear_bits(chg->regmap, SM5714_CHG_REG_CNTL1,
				SM5714_CHG_CNTL1_CHARGE);
	if (ret)
		return ret;

	return regmap_clear_bits(chg->regmap, SM5714_CHG_REG_WDTCNTL,
				 SM5714_CHG_WDTCNTL_ENABLE);
}

static int sm5714_chg_check(struct sm5714_chg *chg, int *status, int *health)
{
	struct sm5714_chg_battery bat;
	int online, ret;

	ret = sm5714_chg_get_online(chg, &online);
	if (ret)
		return ret;

	if (!online) {
		chg->fault = 0;
		chg->charge_uah = 0;
		*status = POWER_SUPPLY_STATUS_DISCHARGING;
		*health = POWER_SUPPLY_HEALTH_GOOD;
		return sm5714_chg_set_current(chg, SM5714_CHG_INPUT_DEFAULT_UA);
	}

	ret = sm5714_chg_get_battery(&bat);
	if (ret == -ENODEV) {
		*status = POWER_SUPPLY_STATUS_NOT_CHARGING;
		*health = POWER_SUPPLY_HEALTH_UNKNOWN;
		return 0;
	}
	if (ret)
		return ret;

	ret = sm5714_chg_update_current(chg, bat.temp);
	if (ret)
		return ret;

	*health = sm5714_chg_get_health(chg, &bat);
	if (*health != POWER_SUPPLY_HEALTH_GOOD) {
		*status = POWER_SUPPLY_STATUS_NOT_CHARGING;
	} else if (sm5714_chg_is_full(chg, &bat)) {
		chg->charge_uah = 0;
		*status = POWER_SUPPLY_STATUS_FULL;
	} else {
		if (bat.current_avg_ua < 0)
			chg->charge_uah = 0;
		else
			chg->charge_uah += chg->battery_ua / 3600 *
					   SM5714_CHG_INTERVAL_S;
		*status = POWER_SUPPLY_STATUS_CHARGING;
	}

	return 0;
}

static void sm5714_chg_work(struct work_struct *work)
{
	struct sm5714_chg *chg = container_of(to_delayed_work(work),
					      struct sm5714_chg, work);
	int input_ua = chg->input_ua;
	int status, health, ret;

	ret = sm5714_chg_check(chg, &status, &health);
	if (!ret) {
		if (status == POWER_SUPPLY_STATUS_CHARGING)
			ret = sm5714_chg_start(chg);
		else
			ret = sm5714_chg_stop(chg);
	}

	if (ret) {
		if (chg->health != POWER_SUPPLY_HEALTH_UNSPEC_FAILURE)
			dev_err(chg->dev, "charging stopped: %d\n", ret);

		sm5714_chg_stop(chg);
		status = POWER_SUPPLY_STATUS_NOT_CHARGING;
		health = POWER_SUPPLY_HEALTH_UNSPEC_FAILURE;
	}

	if (chg->status != status || chg->health != health ||
	    chg->input_ua != input_ua) {
		chg->status = status;
		chg->health = health;
		power_supply_changed(chg->psy);
	}

	queue_delayed_work(system_freezable_wq, &chg->work,
			   secs_to_jiffies(SM5714_CHG_INTERVAL_S));
}

static void sm5714_chg_external_power_changed(struct power_supply *psy)
{
	struct sm5714_chg *chg = power_supply_get_drvdata(psy);

	mod_delayed_work(system_freezable_wq, &chg->work, 0);
}

static int sm5714_chg_get_property(struct power_supply *psy,
				   enum power_supply_property psp,
				   union power_supply_propval *val)
{
	struct sm5714_chg *chg = power_supply_get_drvdata(psy);

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = chg->status;
		return 0;
	case POWER_SUPPLY_PROP_HEALTH:
		val->intval = chg->health;
		return 0;
	case POWER_SUPPLY_PROP_ONLINE:
		return sm5714_chg_get_online(chg, &val->intval);
	case POWER_SUPPLY_PROP_USB_TYPE:
		return sm5714_chg_get_usb_type(chg, &val->intval);
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		val->intval = chg->input_ua;
		return 0;
	default:
		return -EINVAL;
	}
}

static int sm5714_chg_check_info(struct device *dev,
				 const struct power_supply_battery_info *info)
{
	if (info->constant_charge_voltage_max_uv < SM5714_CHG_VOLTAGE_MIN_UV ||
	    info->constant_charge_voltage_max_uv > SM5714_CHG_VOLTAGE_MAX_UV)
		return dev_err_probe(dev, -EINVAL, "invalid charge voltage\n");

	if (info->constant_charge_current_max_ua < SM5714_CHG_CURRENT_MIN_UA ||
	    info->constant_charge_current_max_ua > SM5714_CHG_CURRENT_MAX_UA)
		return dev_err_probe(dev, -EINVAL, "invalid charge current\n");

	if (info->charge_term_current_ua < SM5714_CHG_TOPOFF_MIN_UA ||
	    info->charge_term_current_ua > SM5714_CHG_TOPOFF_MAX_UA)
		return dev_err_probe(dev, -EINVAL, "invalid termination current\n");

	if (info->charge_restart_voltage_uv <= 0 || info->overvoltage_limit_uv <= 0)
		return dev_err_probe(dev, -EINVAL, "missing voltage limits\n");

	if (info->charge_full_design_uah <= 0)
		return dev_err_probe(dev, -EINVAL, "missing design capacity\n");

	if (info->temp_min == INT_MIN || info->temp_alert_min == INT_MIN)
		return dev_err_probe(dev, -EINVAL, "missing temperature limits\n");

	return 0;
}

static int sm5714_chg_init(struct power_supply *psy)
{
	struct sm5714_chg *chg = power_supply_get_drvdata(psy);
	struct power_supply_battery_info *info;
	unsigned int val;
	int ret;

	ret = power_supply_get_battery_info(psy, &info);
	if (ret)
		return dev_err_probe(chg->dev, ret, "failed to get battery info\n");

	ret = sm5714_chg_check_info(chg->dev, info);
	if (ret)
		return ret;

	chg->psy = psy;
	chg->info = info;

	ret = sm5714_chg_set_current(chg, SM5714_CHG_INPUT_DEFAULT_UA);
	if (ret)
		return ret;

	val = (info->constant_charge_voltage_max_uv - SM5714_CHG_VOLTAGE_BASE_UV) /
	      SM5714_CHG_VOLTAGE_STEP_UV;
	ret = regmap_update_bits(chg->regmap, SM5714_CHG_REG_CHGCNTL4,
				 SM5714_CHG_CHGCNTL4_VOLTAGE |
				 SM5714_CHG_CHGCNTL4_AUTOSTOP,
				 val | SM5714_CHG_CHGCNTL4_AUTOSTOP);
	if (ret)
		return ret;

	val = (info->charge_term_current_ua - SM5714_CHG_TOPOFF_MIN_UA) /
	      SM5714_CHG_TOPOFF_STEP_UA;
	ret = regmap_update_bits(chg->regmap, SM5714_CHG_REG_CHGCNTL5,
				 SM5714_CHG_CHGCNTL5_TOPOFF, val);
	if (ret)
		return ret;

	return regmap_update_bits(chg->regmap, SM5714_CHG_REG_CNTL2,
				  SM5714_CHG_CNTL2_MODE,
				  SM5714_CHG_CNTL2_MODE_CHARGE);
}

static const enum power_supply_property sm5714_chg_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_USB_TYPE,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
};

static const struct power_supply_desc sm5714_chg_desc = {
	.name = "sm5714-charger",
	.type = POWER_SUPPLY_TYPE_USB,
	.usb_types = BIT(POWER_SUPPLY_USB_TYPE_UNKNOWN) |
		     BIT(POWER_SUPPLY_USB_TYPE_SDP) |
		     BIT(POWER_SUPPLY_USB_TYPE_CDP) |
		     BIT(POWER_SUPPLY_USB_TYPE_DCP),
	.properties = sm5714_chg_props,
	.num_properties = ARRAY_SIZE(sm5714_chg_props),
	.get_property = sm5714_chg_get_property,
	.external_power_changed = sm5714_chg_external_power_changed,
	.init = sm5714_chg_init,
};

static void sm5714_chg_unregister_muic(void *data)
{
	i2c_unregister_device(data);
}

static void sm5714_chg_off(void *data)
{
	struct sm5714_chg *chg = data;

	disable_delayed_work_sync(&chg->work);
	sm5714_chg_stop(chg);
	sm5714_chg_set_current(chg, SM5714_CHG_INPUT_DEFAULT_UA);
}

static int sm5714_chg_probe(struct i2c_client *client)
{
	struct power_supply_config psy_cfg = {};
	struct device *dev = &client->dev;
	struct power_supply *psy;
	struct i2c_client *muic;
	struct sm5714_chg *chg;
	int ret;

	chg = devm_kzalloc_obj(dev, *chg);
	if (!chg)
		return -ENOMEM;

	i2c_set_clientdata(client, chg);
	chg->dev = dev;
	INIT_DELAYED_WORK(&chg->work, sm5714_chg_work);

	chg->regmap = devm_regmap_init_i2c(client, &sm5714_chg_regmap_config);
	if (IS_ERR(chg->regmap))
		return dev_err_probe(dev, PTR_ERR(chg->regmap),
				     "failed to init charger regmap\n");

	/* The firmware can leave the charger on, with the watchdog off */
	ret = sm5714_chg_stop(chg);
	if (ret)
		return dev_err_probe(dev, ret, "failed to stop charging\n");

	chg->chip_temp = devm_iio_channel_get(dev, NULL);
	if (PTR_ERR(chg->chip_temp) == -ENODEV) {
		/* Use the current for a hot charger if its temperature is unknown */
		chg->chip_temp = NULL;
		chg->chip_hot = true;
	} else if (IS_ERR(chg->chip_temp)) {
		return dev_err_probe(dev, PTR_ERR(chg->chip_temp),
				     "failed to get temperature channel\n");
	}

	muic = i2c_new_ancillary_device(client, "muic", SM5714_MUIC_I2C_ADDR);
	if (IS_ERR(muic))
		return dev_err_probe(dev, PTR_ERR(muic),
				     "failed to register muic device\n");

	ret = devm_add_action_or_reset(dev, sm5714_chg_unregister_muic, muic);
	if (ret)
		return ret;

	chg->regmap_muic = devm_regmap_init_i2c(muic, &sm5714_chg_regmap_config);
	if (IS_ERR(chg->regmap_muic))
		return dev_err_probe(dev, PTR_ERR(chg->regmap_muic),
				     "failed to init muic regmap\n");

	psy_cfg.drv_data = chg;
	psy_cfg.fwnode = dev_fwnode(dev);

	psy = devm_power_supply_register(dev, &sm5714_chg_desc, &psy_cfg);
	if (IS_ERR(psy))
		return dev_err_probe(dev, PTR_ERR(psy),
				     "failed to register power supply\n");

	ret = devm_add_action_or_reset(dev, sm5714_chg_off, chg);
	if (ret)
		return ret;

	queue_delayed_work(system_freezable_wq, &chg->work, 0);

	return 0;
}

static void sm5714_chg_shutdown(struct i2c_client *client)
{
	sm5714_chg_off(i2c_get_clientdata(client));
}

/* Nothing checks the battery during suspend, so don't charge it */
static int sm5714_chg_suspend(struct device *dev)
{
	struct sm5714_chg *chg = dev_get_drvdata(dev);
	int ret;

	cancel_delayed_work_sync(&chg->work);

	ret = sm5714_chg_stop(chg);
	if (ret)
		queue_delayed_work(system_freezable_wq, &chg->work, 0);

	return ret;
}

static int sm5714_chg_resume(struct device *dev)
{
	struct sm5714_chg *chg = dev_get_drvdata(dev);

	queue_delayed_work(system_freezable_wq, &chg->work, 0);

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(sm5714_chg_pm_ops, sm5714_chg_suspend,
				sm5714_chg_resume);

static const struct of_device_id sm5714_chg_of_match[] = {
	{ .compatible = "siliconmitus,sm5714-charger" },
	{ }
};
MODULE_DEVICE_TABLE(of, sm5714_chg_of_match);

static struct i2c_driver sm5714_chg_driver = {
	.driver = {
		.name = "sm5714-charger",
		.of_match_table = sm5714_chg_of_match,
		.pm = pm_sleep_ptr(&sm5714_chg_pm_ops),
	},
	.probe = sm5714_chg_probe,
	.shutdown = sm5714_chg_shutdown,
};
module_i2c_driver(sm5714_chg_driver);

MODULE_AUTHOR("Nizat Mikayilli <nacht@dxdmail.cc>");
MODULE_DESCRIPTION("Silicon Mitus SM5714 charger driver");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("IIO_CONSUMER");
