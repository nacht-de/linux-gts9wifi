// SPDX-License-Identifier: GPL-2.0-only
/*
 * Silicon Mitus SM5714 USB Type-C controller driver
 */

#include <linux/array_size.h>
#include <linux/bits.h>
#include <linux/err.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/usb/typec.h>

#define SM5714_REG_INT1			0x01
#define SM5714_REG_INT_MASK1		0x06
#define SM5714_REG_STATUS5		0x0f
#define SM5714_REG_CC_STATUS		0x28

#define SM5714_NUM_INT			5
#define SM5714_INT1_VBUSPOK		BIT(0)
#define SM5714_INT1_ATTACH		BIT(3)
#define SM5714_INT1_DETACH		BIT(4)
#define SM5714_INT2_CURRENT		BIT(4)
#define SM5714_INT5_CC_ABNORMAL		BIT(7)

#define SM5714_STATUS5_CC_ABNORMAL	BIT(7)

#define SM5714_CC_STATUS_PARTNER	GENMASK(2, 0)
#define SM5714_CC_STATUS_PARTNER_SRC	(0x1 << 0)
#define SM5714_CC_STATUS_CURRENT	GENMASK(4, 3)
#define SM5714_CC_STATUS_CURRENT_1_5A	(0x1 << 3)
#define SM5714_CC_STATUS_CURRENT_3_0A	(0x2 << 3)
#define SM5714_CC_STATUS_FLIP		BIT(5)

struct sm5714_typec {
	struct device *dev;
	struct regmap *regmap;
	struct typec_port *port;
	struct typec_partner *partner;
	struct power_supply *psy;
};

static const struct regmap_config sm5714_typec_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
};

/* A set bit disables the interrupt */
static const u8 sm5714_typec_int_masks[SM5714_NUM_INT] = {
	0xff & ~(SM5714_INT1_VBUSPOK | SM5714_INT1_ATTACH |
		 SM5714_INT1_DETACH),
	0xff & ~SM5714_INT2_CURRENT,
	0xff,
	0xff,
	0xff & ~SM5714_INT5_CC_ABNORMAL,
};

static int sm5714_typec_read_status(struct sm5714_typec *sm,
				    unsigned int *cc_status,
				    unsigned int *status5)
{
	int ret;

	ret = regmap_read(sm->regmap, SM5714_REG_CC_STATUS, cc_status);
	if (ret)
		return ret;

	return regmap_read(sm->regmap, SM5714_REG_STATUS5, status5);
}

static bool sm5714_typec_attached(unsigned int cc_status)
{
	return (cc_status & SM5714_CC_STATUS_PARTNER) == SM5714_CC_STATUS_PARTNER_SRC;
}

static enum typec_orientation sm5714_typec_orientation(unsigned int cc_status)
{
	if (!sm5714_typec_attached(cc_status))
		return TYPEC_ORIENTATION_NONE;

	if (cc_status & SM5714_CC_STATUS_FLIP)
		return TYPEC_ORIENTATION_REVERSE;

	return TYPEC_ORIENTATION_NORMAL;
}

static enum typec_pwr_opmode sm5714_typec_pwr_opmode(unsigned int cc_status,
						     unsigned int status5)
{
	if (!sm5714_typec_attached(cc_status))
		return TYPEC_PWR_MODE_USB;

	if (status5 & SM5714_STATUS5_CC_ABNORMAL)
		return TYPEC_PWR_MODE_USB;

	switch (cc_status & SM5714_CC_STATUS_CURRENT) {
	case SM5714_CC_STATUS_CURRENT_1_5A:
		return TYPEC_PWR_MODE_1_5A;
	case SM5714_CC_STATUS_CURRENT_3_0A:
		return TYPEC_PWR_MODE_3_0A;
	default:
		return TYPEC_PWR_MODE_USB;
	}
}

static void sm5714_typec_update(struct sm5714_typec *sm)
{
	struct typec_partner_desc desc = {};
	unsigned int cc_status, status5;
	int ret;

	ret = sm5714_typec_read_status(sm, &cc_status, &status5);
	if (ret) {
		dev_err(sm->dev, "failed to read status: %d\n", ret);
		return;
	}

	if (!sm5714_typec_attached(cc_status)) {
		typec_unregister_partner(sm->partner);
		sm->partner = NULL;
	} else if (!sm->partner) {
		sm->partner = typec_register_partner(sm->port, &desc);
		if (IS_ERR(sm->partner))
			dev_err(sm->dev, "failed to register partner: %pe\n",
				sm->partner);
	}

	typec_set_orientation(sm->port, sm5714_typec_orientation(cc_status));
	typec_set_pwr_opmode(sm->port,
			     sm5714_typec_pwr_opmode(cc_status, status5));
	power_supply_changed(sm->psy);
}

static irqreturn_t sm5714_typec_irq(int irq, void *data)
{
	struct sm5714_typec *sm = data;
	u8 pending[SM5714_NUM_INT];
	int ret;

	/* Reading clears the interrupts, the status registers have the rest */
	ret = regmap_bulk_read(sm->regmap, SM5714_REG_INT1, pending,
			       sizeof(pending));
	if (ret)
		return IRQ_NONE;

	sm5714_typec_update(sm);

	return IRQ_HANDLED;
}

static int sm5714_typec_get_property(struct power_supply *psy,
				     enum power_supply_property psp,
				     union power_supply_propval *val)
{
	struct sm5714_typec *sm = power_supply_get_drvdata(psy);
	unsigned int cc_status, status5;
	int ret;

	ret = sm5714_typec_read_status(sm, &cc_status, &status5);
	if (ret)
		return ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = sm5714_typec_attached(cc_status);
		return 0;
	case POWER_SUPPLY_PROP_USB_TYPE:
		val->intval = POWER_SUPPLY_USB_TYPE_C;
		return 0;
	case POWER_SUPPLY_PROP_CURRENT_MAX:
		if (!sm5714_typec_attached(cc_status)) {
			val->intval = 0;
			return 0;
		}

		switch (sm5714_typec_pwr_opmode(cc_status, status5)) {
		case TYPEC_PWR_MODE_1_5A:
			val->intval = 1500000;
			return 0;
		case TYPEC_PWR_MODE_3_0A:
			val->intval = 3000000;
			return 0;
		default:
			val->intval = 500000;
			return 0;
		}
	default:
		return -EINVAL;
	}
}

static const enum power_supply_property sm5714_typec_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_USB_TYPE,
	POWER_SUPPLY_PROP_CURRENT_MAX,
};

static const struct power_supply_desc sm5714_typec_psy_desc = {
	.name = "sm5714-typec",
	.type = POWER_SUPPLY_TYPE_USB,
	.usb_types = BIT(POWER_SUPPLY_USB_TYPE_C),
	.properties = sm5714_typec_props,
	.num_properties = ARRAY_SIZE(sm5714_typec_props),
	.get_property = sm5714_typec_get_property,
};

static void sm5714_typec_unregister_port(void *data)
{
	struct sm5714_typec *sm = data;

	typec_unregister_partner(sm->partner);
	typec_unregister_port(sm->port);
}

static int sm5714_typec_probe(struct i2c_client *client)
{
	struct power_supply_config psy_cfg = {};
	struct typec_capability cap = {};
	struct device *dev = &client->dev;
	struct sm5714_typec *sm;
	int ret;

	struct fwnode_handle *connector __free(fwnode_handle) =
		device_get_named_child_node(dev, "connector");
	if (!connector)
		return dev_err_probe(dev, -ENODEV, "no connector\n");

	sm = devm_kzalloc_obj(dev, *sm);
	if (!sm)
		return -ENOMEM;

	sm->dev = dev;

	sm->regmap = devm_regmap_init_i2c(client, &sm5714_typec_regmap_config);
	if (IS_ERR(sm->regmap))
		return dev_err_probe(dev, PTR_ERR(sm->regmap),
				     "failed to init regmap\n");

	cap.type = TYPEC_PORT_SNK;
	cap.data = TYPEC_PORT_UFP;
	cap.revision = USB_TYPEC_REV_1_2;
	cap.orientation_aware = true;
	cap.fwnode = connector;

	sm->port = typec_register_port(dev, &cap);
	if (IS_ERR(sm->port))
		return dev_err_probe(dev, PTR_ERR(sm->port),
				     "failed to register port\n");

	ret = devm_add_action_or_reset(dev, sm5714_typec_unregister_port, sm);
	if (ret)
		return ret;

	psy_cfg.drv_data = sm;
	psy_cfg.fwnode = dev_fwnode(dev);

	sm->psy = devm_power_supply_register(dev, &sm5714_typec_psy_desc, &psy_cfg);
	if (IS_ERR(sm->psy))
		return dev_err_probe(dev, PTR_ERR(sm->psy),
				     "failed to register power supply\n");

	ret = regmap_bulk_write(sm->regmap, SM5714_REG_INT_MASK1,
				sm5714_typec_int_masks,
				sizeof(sm5714_typec_int_masks));
	if (ret)
		return dev_err_probe(dev, ret, "failed to set up interrupts\n");

	sm5714_typec_update(sm);

	return devm_request_threaded_irq(dev, client->irq, NULL, sm5714_typec_irq,
					 IRQF_ONESHOT, dev_name(dev), sm);
}

static const struct of_device_id sm5714_typec_of_match[] = {
	{ .compatible = "siliconmitus,sm5714-typec" },
	{ }
};
MODULE_DEVICE_TABLE(of, sm5714_typec_of_match);

static struct i2c_driver sm5714_typec_driver = {
	.driver = {
		.name = "sm5714-typec",
		.of_match_table = sm5714_typec_of_match,
	},
	.probe = sm5714_typec_probe,
};
module_i2c_driver(sm5714_typec_driver);

MODULE_AUTHOR("Nizat Mikayilli <nacht@dxdmail.cc>");
MODULE_DESCRIPTION("Silicon Mitus SM5714 USB Type-C controller driver");
MODULE_LICENSE("GPL");
