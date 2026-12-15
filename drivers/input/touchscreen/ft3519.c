// SPDX-License-Identifier: GPL-2.0
/* FocalTech FT3519 on the Infinix X676C. */
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/input/mt.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/regulator/consumer.h>

#define FT_SLOTS 5
#define FT_RECORD 6
#define FT_X_MAX 1079
#define FT_Y_MAX 2399

struct ft3519 {
	struct i2c_client *client;
	struct input_dev *input;
	struct gpio_desc *reset;
	struct gpio_desc *power;
	bool suspended;
};

static int ft_read(struct i2c_client *client, u8 reg, u8 *buf, u16 len)
{
	struct i2c_msg msgs[] = {
		{ .addr = client->addr, .len = 1, .buf = &reg },
		{ .addr = client->addr, .flags = I2C_M_RD, .len = len, .buf = buf },
	};
	int ret = i2c_transfer(client->adapter, msgs, ARRAY_SIZE(msgs));

	return ret == ARRAY_SIZE(msgs) ? 0 : ret < 0 ? ret : -EIO;
}

static void ft_stop(void *data)
{
	struct ft3519 *ts = data;

	gpiod_set_value_cansleep(ts->reset, 1);
	gpiod_set_value_cansleep(ts->power, 0);
}

static int ft_start(struct ft3519 *ts)
{
	u8 hi, lo;
	int ret;

	usleep_range(1000, 2000);
	gpiod_set_value_cansleep(ts->power, 1);
	usleep_range(1000, 2000);
	gpiod_set_value_cansleep(ts->reset, 0);
	msleep(200);

	ret = ft_read(ts->client, 0xa3, &hi, 1);
	if (!ret)
		ret = ft_read(ts->client, 0x9f, &lo, 1);
	if (!ret && (hi != 0x54 || lo != 0x52))
		ret = -ENODEV;
	if (ret)
		ft_stop(ts);
	return ret;
}

static irqreturn_t ft_irq(int irq, void *data)
{
	struct ft3519 *ts = data;
	struct input_dev *input = ts->input;
	u8 buf[2 + FT_RECORD * FT_SLOTS];
	unsigned int count, type, seen = 0, active = 0;
	int i, x[FT_SLOTS], y[FT_SLOTS];

	if (ft_read(ts->client, 0x01, buf, sizeof(buf)))
		return IRQ_HANDLED;

	type = buf[1] >> 4;
	count = buf[1] & 0xf;
	if ((type && type != 2) || count > FT_SLOTS)
		return IRQ_HANDLED;

	/* Normal frames count active fingers. Extended frames count records. */
	for (i = 0; i < (type ? count : FT_SLOTS); i++) {
		const u8 *p = buf + 2 + FT_RECORD * i;
		unsigned int id = p[2] >> 4;
		unsigned int event = p[0] >> 6;

		if (!type && id >= 10)
			break;
		if (id >= FT_SLOTS || (seen & BIT(id)) || event == 3)
			return IRQ_HANDLED;
		seen |= BIT(id);
		if (event == 1)
			continue;
		x[id] = ((p[0] & 0xf) << 8) | p[1];
		y[id] = ((p[2] & 0xf) << 8) | p[3];
		if (x[id] > FT_X_MAX || y[id] > FT_Y_MAX)
			return IRQ_HANDLED;
		active |= BIT(id);
	}
	if (!type && hweight32(active) != count)
		return IRQ_HANDLED;

	for (i = 0; i < FT_SLOTS; i++) {
		if (!(active & BIT(i)))
			continue;
		input_mt_slot(input, i);
		input_mt_report_slot_state(input, MT_TOOL_FINGER, true);
		input_report_abs(input, ABS_MT_POSITION_X, x[i]);
		input_report_abs(input, ABS_MT_POSITION_Y, y[i]);
	}
	input_mt_sync_frame(input);
	input_sync(input);
	return IRQ_HANDLED;
}

static int ft_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct input_dev *input;
	struct ft3519 *ts;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -EOPNOTSUPP;
	if (client->irq <= 0)
		return -EINVAL;
	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;
	ts->client = client;
	i2c_set_clientdata(client, ts);
	ts->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ts->reset))
		return dev_err_probe(dev, PTR_ERR(ts->reset), "reset GPIO\n");
	ts->power = devm_gpiod_get(dev, "power", GPIOD_OUT_LOW);
	if (IS_ERR(ts->power))
		return dev_err_probe(dev, PTR_ERR(ts->power), "power GPIO\n");
	ret = devm_regulator_get_enable(dev, "vtouch");
	if (ret)
		return dev_err_probe(dev, ret, "vtouch supply\n");
	ret = ft_start(ts);
	if (ret)
		return dev_err_probe(dev, ret, "FT3519 identification failed\n");
	ret = devm_add_action_or_reset(dev, ft_stop, ts);
	if (ret)
		return ret;

	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;
	ts->input = input;
	input->name = "FocalTech FT3519";
	input->id.bustype = BUS_I2C;
	input_set_abs_params(input, ABS_MT_POSITION_X, 0, FT_X_MAX, 0, 0);
	input_set_abs_params(input, ABS_MT_POSITION_Y, 0, FT_Y_MAX, 0, 0);
	ret = input_mt_init_slots(input, FT_SLOTS, INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED);
	if (ret)
		return ret;
	ret = input_register_device(input);
	if (ret)
		return ret;
	return devm_request_threaded_irq(dev, client->irq, NULL, ft_irq,
					 IRQF_ONESHOT, dev_name(dev), ts);
}

static int ft_suspend(struct device *dev)
{
	struct ft3519 *ts = dev_get_drvdata(dev);

	if (ts->suspended)
		return 0;
	disable_irq(ts->client->irq);
	ts->suspended = true;
	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
	ft_stop(ts);
	return 0;
}

static int ft_resume(struct device *dev)
{
	struct ft3519 *ts = dev_get_drvdata(dev);
	int ret = ft_start(ts);

	if (!ret) {
		ts->suspended = false;
		enable_irq(ts->client->irq);
	}
	return ret;
}

static DEFINE_SIMPLE_DEV_PM_OPS(ft_pm, ft_suspend, ft_resume);

static const struct of_device_id ft_match[] = {
	{ .compatible = "focaltech,ft3519" },
	{}
};
MODULE_DEVICE_TABLE(of, ft_match);

static struct i2c_driver ft_driver = {
	.driver = {
		.name = "ft3519",
		.of_match_table = ft_match,
		.pm = pm_sleep_ptr(&ft_pm),
	},
	.probe = ft_probe,
};
module_i2c_driver(ft_driver);

MODULE_DESCRIPTION("Infinix X676C FT3519 touchscreen");
MODULE_LICENSE("GPL");
