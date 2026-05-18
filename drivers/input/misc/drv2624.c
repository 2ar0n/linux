// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Texas Instruments DRV2624 haptics driver
 *
 * Author: Aaron Lelouvier <aaron.lelouvier@pm.me>
 * Based on downstream driver from Texas Instruments
 *
 */

#include <linux/module.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/gpio/consumer.h>
#include <linux/regmap.h>
#include <linux/workqueue.h>
#include <linux/pm.h>
#include <linux/of.h>

#define DRV2624_REG_MODE          0x07
#define DRV2624_REG_RTP_INPUT     0x0E
#define DRV2624_REG_GO            0x0C
#define DRV2624_REG_CONTROL1      0x08
#define DRV2624_REG_CONTROL2      0x0D

#define MODE_RTP                  0x00
#define PINFUNC_INT               0x02
#define PINFUNC_SHIFT             0x02

#define DEFAULT_CONTROL1          0x88
#define DEFAULT_CONTROL2          0x00

static const struct regmap_config drv2624_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0x1F,
};

struct drv2624_data {
	struct i2c_client *client;
	struct regmap *regmap;
	struct gpio_desc *reset_gpio;
	struct input_dev *input_dev;
	struct work_struct work;
	struct workqueue_struct *workqueue;
	u8 queue_intensity;
};

static int drv2624_reg_write(struct drv2624_data *drv, u8 reg, u8 val)
{
	return regmap_write(drv->regmap, reg, val);
}

static void drv2624_reset(struct drv2624_data *drv)
{
	if (!IS_ERR_OR_NULL(drv->reset_gpio)) {
		gpiod_set_value_cansleep(drv->reset_gpio, 0);
		usleep_range(1000, 2000);
		gpiod_set_value_cansleep(drv->reset_gpio, 1);
		usleep_range(1000, 2000);
	}
}

static void drv2624_init_device(struct drv2624_data *drv)
{
	drv2624_reg_write(drv, DRV2624_REG_CONTROL1, DEFAULT_CONTROL1);
	drv2624_reg_write(drv, DRV2624_REG_CONTROL2, DEFAULT_CONTROL2);
	drv2624_reg_write(drv, DRV2624_REG_MODE, (PINFUNC_INT << PINFUNC_SHIFT));
}

static void drv2624_vibrate_work(struct work_struct *work)
{
	struct drv2624_data *drv = container_of(work, struct drv2624_data, work);
	u8 intensity = drv->queue_intensity;

	if (intensity > 0) {
		pm_stay_awake(&drv->client->dev);
		drv2624_reg_write(drv, DRV2624_REG_MODE, MODE_RTP | (PINFUNC_INT << PINFUNC_SHIFT));
		drv2624_reg_write(drv, DRV2624_REG_RTP_INPUT, intensity);
		drv2624_reg_write(drv, DRV2624_REG_GO, 0x01);
	} else {
		drv2624_reg_write(drv, DRV2624_REG_GO, 0x00);
		pm_relax(&drv->client->dev);
	}
}

static int drv2624_input_play(struct input_dev *dev, void *data, struct ff_effect *effect)
{
	struct drv2624_data *drv = input_get_drvdata(dev);

	const u16 max_magnitude = max(effect->u.rumble.strong_magnitude,
								effect->u.rumble.weak_magnitude);
	drv->queue_intensity = max_magnitude >> 8;

	queue_work(drv->workqueue, &drv->work);
	return 0;
}

static void drv2624_input_close(struct input_dev *dev)
{
	struct drv2624_data *drv = input_get_drvdata(dev);

	drv->queue_intensity = 0;
	queue_work(drv->workqueue, &drv->work);
	flush_work(&drv->work);
}


static int drv2624_probe(struct i2c_client *client)
{
	struct drv2624_data *drv;
	int error;

	drv = devm_kzalloc(&client->dev, sizeof(*drv), GFP_KERNEL);
	if (!drv)
		return -ENOMEM;

	drv->client = client;
	i2c_set_clientdata(client, drv);

	drv->reset_gpio = devm_gpiod_get_optional(&client->dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(drv->reset_gpio)) {
		error = PTR_ERR(drv->reset_gpio);
		if (error != -ENOENT)
			return error;
		drv->reset_gpio = NULL;
	}

	drv->regmap = devm_regmap_init_i2c(client, &drv2624_regmap_config);
	if (IS_ERR(drv->regmap)) {
		dev_err(&client->dev, "Failed to initialize regmap\n");
		return PTR_ERR(drv->regmap);
	}

	drv2624_reset(drv);
	drv2624_init_device(drv);

	drv->input_dev = devm_input_allocate_device(&client->dev);
	if (!drv->input_dev)
		return -ENOMEM;

	drv->input_dev->name = "drv2624:haptics";
	drv->input_dev->id.bustype = BUS_I2C;
	drv->input_dev->close = drv2624_input_close;
	input_set_drvdata(drv->input_dev, drv);
	input_set_capability(drv->input_dev, EV_FF, FF_RUMBLE);

	error = input_ff_create_memless(drv->input_dev, drv, drv2624_input_play);
	if (error) {
		dev_err(&client->dev, "Failed to create force-feedback device\n");
		return error;
	}

	error = input_register_device(drv->input_dev);
	if (error) {
		dev_err(&client->dev, "Failed to register input device\n");
		return error;
	}

	drv->workqueue = create_singlethread_workqueue("drv2624_vib");
	if (!drv->workqueue)
		return -ENOMEM;

	INIT_WORK(&drv->work, drv2624_vibrate_work);

	device_init_wakeup(&client->dev, true);

	dev_info(&client->dev, "DRV2624 haptics driver probed successfully\n");

	return 0;
}

static void drv2624_remove(struct i2c_client *client)
{
	struct drv2624_data *drv = i2c_get_clientdata(client);

	drv->queue_intensity = 0;
	queue_work(drv->workqueue, &drv->work);
	flush_work(&drv->work);

	destroy_workqueue(drv->workqueue);
}

static int drv2624_suspend(struct device *dev)
{
	struct drv2624_data *drv = dev_get_drvdata(dev);

	drv->queue_intensity = 0;
	queue_work(drv->workqueue, &drv->work);
	flush_work(&drv->work);

	return 0;
}

static int drv2624_resume(struct device *dev)
{
	struct drv2624_data *drv = dev_get_drvdata(dev);

	drv2624_init_device(drv);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(drv2624_pm_ops, drv2624_suspend, drv2624_resume);

static const struct of_device_id drv2624_of_match[] = {
	{ .compatible = "ti,drv2624" },
	{ }
};
MODULE_DEVICE_TABLE(of, drv2624_of_match);

static const struct i2c_device_id drv2624_id[] = {
	{ "drv2624" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, drv2624_id);

static struct i2c_driver drv2624_driver = {
	.driver = {
		.name = "drv2624-haptics",
		.of_match_table = drv2624_of_match,
		.pm = pm_sleep_ptr(&drv2624_pm_ops),
	},
	.probe = drv2624_probe,
	.remove = drv2624_remove,
	.id_table = drv2624_id,
};
module_i2c_driver(drv2624_driver);

MODULE_DESCRIPTION("TI DRV2624 haptics driver");
MODULE_LICENSE("GPL");
MODULE_AUTHOR("Aaron Lelouvier <aaron.lelouvier@pm.me>");
