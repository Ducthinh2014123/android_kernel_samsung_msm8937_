// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung S2MM005 USB Type-C CC/PD extcon & OTG VBUS driver
 */

#include <linux/delay.h>
#include <linux/extcon-provider.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/power_supply.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>
#include <linux/workqueue.h>
#include <asm/unaligned.h>

#define S2MM005_REG_WAKEUP		0x0008
#define S2MM005_REG_INT_CLEAR		0x0010
#define S2MM005_REG_FUNC_STATE		0x0020
#define S2MM005_REG_INT_STATUS		0x0030
#define S2MM005_REG_LP_STATE		0x0060

#define S2MM005_PD_DETACH		0
#define S2MM005_PD_SRC_START		1
#define S2MM005_PD_SRC_END		14
#define S2MM005_PD_PRS_SNK_SRC_ON	64

#define S2MM005_FUNC_IS_SRC		BIT(25)
#define S2MM005_FUNC_IS_DFP		BIT(26)
#define S2MM005_FUNC_RESET		BIT(31)
#define S2MM005_LP_AUTO_ENABLE		BIT(0)

struct s2mm005_extcon_info {
	struct device *dev;
	struct i2c_client *i2c;
	struct extcon_dev *edev;
	struct power_supply *psy_otg;
	struct regulator_dev *rdev;
	struct delayed_work init_work;
	struct mutex i2c_lock;
	int irq_gpio;
	bool vbus_enabled;
};

static const unsigned int s2mm005_extcon_cable[] = {
	EXTCON_USB,
	EXTCON_USB_HOST,
	EXTCON_NONE,
};

static int s2mm005_read_bytes(struct s2mm005_extcon_info *info, u16 reg,
			      u8 *val, u16 size)
{
	u8 wbuf[2] = { (reg >> 8) & 0xff, reg & 0xff };
	struct i2c_msg msgs[2] = {
		{
			.addr = info->i2c->addr,
			.flags = 0,
			.len = sizeof(wbuf),
			.buf = wbuf,
		},
		{
			.addr = info->i2c->addr,
			.flags = I2C_M_RD,
			.len = size,
			.buf = val,
		},
	};
	int ret, retry;

	mutex_lock(&info->i2c_lock);
	for (retry = 0; retry < 5; retry++) {
		ret = i2c_transfer(info->i2c->adapter, msgs, ARRAY_SIZE(msgs));
		if (ret == ARRAY_SIZE(msgs)) {
			ret = 0;
			break;
		}
		usleep_range(1000, 1500);
	}
	mutex_unlock(&info->i2c_lock);

	return ret < 0 ? ret : 0;
}

static int s2mm005_write_bytes(struct s2mm005_extcon_info *info, u16 reg,
			       const u8 *val, u16 size)
{
	u8 wbuf[16];
	struct i2c_msg msg = {
		.addr = info->i2c->addr,
		.flags = 0,
		.len = 2 + size,
		.buf = wbuf,
	};
	int ret, retry;

	if (2 + size > sizeof(wbuf))
		return -EINVAL;

	wbuf[0] = (reg >> 8) & 0xff;
	wbuf[1] = reg & 0xff;
	memcpy(&wbuf[2], val, size);

	mutex_lock(&info->i2c_lock);
	for (retry = 0; retry < 5; retry++) {
		ret = i2c_transfer(info->i2c->adapter, &msg, 1);
		if (ret == 1) {
			ret = 0;
			break;
		}
		usleep_range(1000, 1500);
	}
	mutex_unlock(&info->i2c_lock);

	return ret < 0 ? ret : 0;
}

static int s2mm005_write_byte16(struct s2mm005_extcon_info *info, u16 reg,
				u8 val)
{
	return s2mm005_write_bytes(info, reg, &val, 1);
}

static void s2mm005_enable_auto_lpm_drp(struct s2mm005_extcon_info *info)
{
	static const u8 lpm_cmd[2] = { 0x0f, 0x06 };
	static const u8 drp_cmd[5] = { 0x02, 0x01, 0x00, 0x50, 0x03 };
	u8 dummy = 0;
	int i;

	for (i = 0; i < 5; i++)
		s2mm005_read_bytes(info, S2MM005_REG_WAKEUP, &dummy, 1);
	udelay(10);

	s2mm005_write_bytes(info, S2MM005_REG_INT_CLEAR, lpm_cmd, sizeof(lpm_cmd));
	msleep(10);
	s2mm005_write_bytes(info, S2MM005_REG_INT_CLEAR, drp_cmd, sizeof(drp_cmd));
}

static int s2mm005_vbus_enable(struct regulator_dev *rdev)
{
	struct s2mm005_extcon_info *info = rdev_get_drvdata(rdev);
	union power_supply_propval val = { .intval = 1 };
	int ret;

	ret = power_supply_set_property(info->psy_otg,
					POWER_SUPPLY_PROP_ONLINE, &val);
	if (ret) {
		dev_err(info->dev, "failed to enable otg boost: %d\n", ret);
		return ret;
	}

	info->vbus_enabled = true;
	dev_info(info->dev, "OTG 5V VBUS enabled\n");
	return 0;
}

static int s2mm005_vbus_disable(struct regulator_dev *rdev)
{
	struct s2mm005_extcon_info *info = rdev_get_drvdata(rdev);
	union power_supply_propval val = { .intval = 0 };
	int ret;

	ret = power_supply_set_property(info->psy_otg,
					POWER_SUPPLY_PROP_ONLINE, &val);
	if (ret) {
		dev_err(info->dev, "failed to disable otg boost: %d\n", ret);
		return ret;
	}

	info->vbus_enabled = false;
	dev_info(info->dev, "OTG 5V VBUS disabled\n");
	return 0;
}

static int s2mm005_vbus_is_enabled(struct regulator_dev *rdev)
{
	struct s2mm005_extcon_info *info = rdev_get_drvdata(rdev);

	return info->vbus_enabled ? 1 : 0;
}

static const struct regulator_ops s2mm005_vbus_ops = {
	.enable = s2mm005_vbus_enable,
	.disable = s2mm005_vbus_disable,
	.is_enabled = s2mm005_vbus_is_enabled,
};

static const struct regulator_desc s2mm005_vbus_desc = {
	.name = "s2mm005-vbus-otg",
	.of_match = of_match_ptr("vbus-otg"),
	.type = REGULATOR_VOLTAGE,
	.owner = THIS_MODULE,
	.ops = &s2mm005_vbus_ops,
};

static void s2mm005_update_state(struct s2mm005_extcon_info *info)
{
	u8 func_buf[4] = { 0 };
	u8 lp_buf[4] = { 0 };
	u8 int_buf[48];
	u32 func_state, lp_state;
	u8 pd_state;
	bool is_host = false;
	bool is_usb = false;
	int ret;

	ret = s2mm005_read_bytes(info, S2MM005_REG_LP_STATE,
				 lp_buf, sizeof(lp_buf));
	lp_state = ret ? 0 : get_unaligned_le32(lp_buf);

	ret = s2mm005_read_bytes(info, S2MM005_REG_FUNC_STATE,
				 func_buf, sizeof(func_buf));
	if (ret) {
		dev_err(info->dev, "failed to read func_state: %d\n", ret);
		return;
	}

	/* Read and clear pending interrupt status */
	s2mm005_read_bytes(info, S2MM005_REG_INT_STATUS,
			   int_buf, sizeof(int_buf));
	s2mm005_write_byte16(info, S2MM005_REG_INT_CLEAR, 0x01);

	func_state = get_unaligned_le32(func_buf);
	pd_state = func_buf[0];

	if ((func_state & S2MM005_FUNC_RESET) &&
	    !(lp_state & S2MM005_LP_AUTO_ENABLE)) {
		dev_info(info->dev, "s2mm005 reset detected, enabling AUTO LPM + DRP\n");
		s2mm005_enable_auto_lpm_drp(info);
	}

	if (pd_state != S2MM005_PD_DETACH) {
		if ((pd_state >= S2MM005_PD_SRC_START &&
		     pd_state <= S2MM005_PD_SRC_END) ||
		    pd_state == S2MM005_PD_PRS_SNK_SRC_ON ||
		    (func_state & S2MM005_FUNC_IS_SRC) ||
		    (func_state & S2MM005_FUNC_IS_DFP))
			is_host = true;
		else
			is_usb = true;
	}

	dev_info(info->dev,
		 "pd_state=%u func_state=0x%08x lp=0x%08x msg=0x%08x ssm=0x%08x rid=0x%02x usb=%d host=%d\n",
		 pd_state, func_state, lp_state,
		 get_unaligned_le32(&int_buf[16]),
		 get_unaligned_le32(&int_buf[24]),
		 int_buf[32], is_usb, is_host);

	if (!is_host)
		extcon_set_state_sync(info->edev, EXTCON_USB_HOST, false);
	if (!is_usb)
		extcon_set_state_sync(info->edev, EXTCON_USB, false);

	if (is_host)
		extcon_set_state_sync(info->edev, EXTCON_USB_HOST, true);
	else if (is_usb)
		extcon_set_state_sync(info->edev, EXTCON_USB, true);
}

static irqreturn_t s2mm005_irq_thread(int irq, void *data)
{
	struct s2mm005_extcon_info *info = data;

	s2mm005_update_state(info);
	return IRQ_HANDLED;
}

static void s2mm005_init_work(struct work_struct *work)
{
	struct s2mm005_extcon_info *info =
		container_of(work, struct s2mm005_extcon_info, init_work.work);

	s2mm005_enable_auto_lpm_drp(info);
	s2mm005_update_state(info);
}

static int s2mm005_extcon_probe(struct i2c_client *i2c,
				const struct i2c_device_id *id)
{
	struct s2mm005_extcon_info *info;
	struct regulator_config rcfg = {};
	int irq, ret;

	if (!i2c->dev.of_node)
		return -ENODEV;

	info = devm_kzalloc(&i2c->dev, sizeof(*info), GFP_KERNEL);
	if (!info)
		return -ENOMEM;

	info->dev = &i2c->dev;
	info->i2c = i2c;
	mutex_init(&info->i2c_lock);
	i2c_set_clientdata(i2c, info);

	info->psy_otg = power_supply_get_by_name("otg");
	if (!info->psy_otg) {
		dev_info(&i2c->dev, "otg power_supply not ready, deferring\n");
		return -EPROBE_DEFER;
	}

	info->edev = devm_extcon_dev_allocate(&i2c->dev, s2mm005_extcon_cable);
	if (IS_ERR(info->edev)) {
		ret = PTR_ERR(info->edev);
		goto err_put_psy;
	}

	ret = devm_extcon_dev_register(&i2c->dev, info->edev);
	if (ret) {
		dev_err(&i2c->dev, "failed to register extcon: %d\n", ret);
		goto err_put_psy;
	}

	rcfg.dev = &i2c->dev;
	rcfg.driver_data = info;
	info->rdev = devm_regulator_register(&i2c->dev, &s2mm005_vbus_desc,
					     &rcfg);
	if (IS_ERR(info->rdev)) {
		ret = PTR_ERR(info->rdev);
		dev_err(&i2c->dev, "failed to register vbus_otg regulator: %d\n",
			ret);
		goto err_put_psy;
	}

	info->irq_gpio = of_get_named_gpio(i2c->dev.of_node,
					   "usbpd,usbpd_int", 0);
	if (!gpio_is_valid(info->irq_gpio)) {
		dev_err(&i2c->dev, "invalid usbpd,usbpd_int gpio\n");
		ret = -EINVAL;
		goto err_put_psy;
	}

	ret = devm_gpio_request_one(&i2c->dev, info->irq_gpio, GPIOF_IN,
				    "s2mm005_irq");
	if (ret) {
		dev_err(&i2c->dev, "failed to request irq gpio %d: %d\n",
			info->irq_gpio, ret);
		goto err_put_psy;
	}

	irq = gpio_to_irq(info->irq_gpio);
	if (irq < 0) {
		ret = irq;
		goto err_put_psy;
	}

	INIT_DELAYED_WORK(&info->init_work, s2mm005_init_work);

	ret = devm_request_threaded_irq(&i2c->dev, irq, NULL,
					s2mm005_irq_thread,
					IRQF_TRIGGER_FALLING | IRQF_ONESHOT,
					"s2mm005-ccic", info);
	if (ret) {
		dev_err(&i2c->dev, "failed to request irq %d: %d\n", irq, ret);
		goto err_put_psy;
	}

	enable_irq_wake(irq);
	schedule_delayed_work(&info->init_work, msecs_to_jiffies(200));

	dev_info(&i2c->dev, "s2mm005 extcon & vbus_otg probed (irq=%d)\n", irq);
	return 0;

err_put_psy:
	power_supply_put(info->psy_otg);
	return ret;
}

static int s2mm005_extcon_remove(struct i2c_client *i2c)
{
	struct s2mm005_extcon_info *info = i2c_get_clientdata(i2c);

	cancel_delayed_work_sync(&info->init_work);
	if (info->psy_otg)
		power_supply_put(info->psy_otg);
	return 0;
}

static const struct i2c_device_id s2mm005_extcon_id[] = {
	{ "s2mm005", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, s2mm005_extcon_id);

static const struct of_device_id s2mm005_extcon_dt_match[] = {
	{ .compatible = "sec-s2mm005,i2c" },
	{ }
};
MODULE_DEVICE_TABLE(of, s2mm005_extcon_dt_match);

static struct i2c_driver s2mm005_extcon_driver = {
	.driver = {
		.name = "s2mm005-extcon",
		.of_match_table = s2mm005_extcon_dt_match,
	},
	.probe = s2mm005_extcon_probe,
	.remove = s2mm005_extcon_remove,
	.id_table = s2mm005_extcon_id,
};
module_i2c_driver(s2mm005_extcon_driver);

MODULE_DESCRIPTION("Samsung S2MM005 USB Type-C extcon & OTG VBUS driver");
MODULE_LICENSE("GPL v2");
