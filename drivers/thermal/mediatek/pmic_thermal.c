// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026 Roman Vivchar <rva333@protonmail.com>
 *
 * Based on drivers/thermal/mediatek/auxadc_thermal.c
 */

#include <linux/array_size.h>
#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/iio/consumer.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/nvmem-consumer.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/thermal.h>
#include <linux/types.h>
#include <linux/units.h>

#include <linux/mfd/mt6323/registers.h>
#include <linux/mfd/mt6397/core.h>

#include "../thermal_hwmon.h"

#define MTK_TEMP_MIN			(-20 * MILLIDEGREE_PER_DEGREE)
#define MTK_TEMP_MAX			(150 * MILLIDEGREE_PER_DEGREE)

/* Layout of the fuses providing the calibration data */
#define MT6323_BUF0_VTS			GENMASK(15, 8)
#define MT6323_BUF0_DEGC_CALI		GENMASK(7, 2)
#define MT6323_BUF0_CALI_EN		BIT(1)

#define MT6323_BUF1_ID_E2		BIT(14)
#define MT6323_BUF1_ID_E1		BIT(12)
#define MT6323_BUF1_O_SLOPE_E2_HI	GENMASK(13, 11)
#define MT6323_BUF1_O_SLOPE_E2_LO	GENMASK(8, 6)
#define MT6323_BUF1_O_SLOPE_E1		GENMASK(11, 6)
#define MT6323_BUF1_O_SLOPE_SIGN	BIT(5)
#define MT6323_BUF1_VTS			GENMASK(4, 0)

#define MT6323_CID_REV_MASK		GENMASK(15, 8)
#define MT6323_REV_E1			0x10
#define MT6323_REV_E2			0x20

struct mtk_pmic_thermal;

struct mtk_pmic_calib {
	s32 vts;
	s32 degc_cali;
	s32 o_slope;
	s32 o_slope_sign;
};

struct mtk_thermal_data {
	const char *const *sensors;
	unsigned int num_sensors;

	s32 calibration;
	s32 adc_voltage_range;
	s32 adc_resolution;
	s32 adc_vbe_offset;

	struct mtk_pmic_calib default_calib;
	int (*extract_efuse)(struct mtk_pmic_thermal *mt, const u16 *buf,
			     struct mtk_pmic_calib *calib);
};

struct mtk_pmic_sensor {
	struct mtk_pmic_thermal *mt;
	struct iio_channel *adc_channel;
	struct thermal_zone_device *tzdev;
};

struct mtk_pmic_thermal {
	struct device *dev;
	struct regmap *regmap;
	const struct mtk_thermal_data *data;

	s32 t_slope1;
	s32 t_slope2;
	s32 t_intercept;

	struct mtk_pmic_sensor sensors[];
};

static bool mtk_pmic_thermal_temp_is_valid(int temp)
{
	return (temp >= MTK_TEMP_MIN) && (temp <= MTK_TEMP_MAX);
}

static int mtk_pmic_read_temp(struct thermal_zone_device *tz, int *temperature)
{
	struct mtk_pmic_sensor *sensor = thermal_zone_device_priv(tz);
	int ret, raw, temp;

	ret = iio_read_channel_processed(sensor->adc_channel, &raw);
	if (ret) {
		dev_err_ratelimited(sensor->mt->dev, "failed to read iio channel: %d\n",
				    ret);
		return ret;
	}

	/*
	 *                 slope1 * V
	 * t = Intercept + ----------
	 *                   slope2
	 */
	temp = sensor->mt->t_intercept +
	       (sensor->mt->t_slope1 * raw) / sensor->mt->t_slope2;

	if (!mtk_pmic_thermal_temp_is_valid(temp))
		return -EINVAL;

	*temperature = temp;
	return 0;
}

static const struct thermal_zone_device_ops mtk_pmic_thermal_ops = {
	.get_temp = mtk_pmic_read_temp,
};

static void mtk_pmic_thermal_precalc(struct mtk_pmic_thermal *mt,
				     const struct mtk_pmic_calib *calib)
{
	const struct mtk_thermal_data *data = mt->data;
	s32 vbe_t;

	mt->t_slope1 = 100 * MILLIDEGREE_PER_DEGREE;

	/*
	 * Temperature coefficient. The o_slope is a trim value that is applied
	 * to the base calibration.
	 */
	if (calib->o_slope_sign == 0)
		mt->t_slope2 = -(data->calibration + calib->o_slope);
	else
		mt->t_slope2 = -(data->calibration - calib->o_slope);

	/*
	 *                 (Vraw + offset) * Vref
	 * Vbe (mV) = -1 * ---------------------- * 1000
	 *                      adc_resolution
	 */
	vbe_t = (calib->vts + data->adc_vbe_offset) * data->adc_voltage_range;
	vbe_t = -1 * (vbe_t / data->adc_resolution) * MILLIDEGREE_PER_DEGREE;

	/*
	 * The intercept adjusts the minimum temperature margin using the
	 * degc_cali offset.
	 */
	mt->t_intercept = vbe_t * 100 / mt->t_slope2;
	mt->t_intercept += calib->degc_cali * MILLIDEGREE_PER_DEGREE / 2;
}

static int mtk_pmic_thermal_extract_efuse_mt6323(struct mtk_pmic_thermal *mt,
						 const u16 *buf,
						 struct mtk_pmic_calib *calib)
{
	bool slope_valid;
	u32 reg, rev;
	int ret;

	if (!FIELD_GET(MT6323_BUF0_CALI_EN, buf[0]))
		return -ENODATA;

	ret = regmap_read(mt->regmap, MT6323_CID, &reg);
	if (ret)
		return dev_err_probe(mt->dev, ret, "failed to read chip id\n");

	rev = FIELD_GET(MT6323_CID_REV_MASK, reg);
	if (rev == MT6323_REV_E1) {
		calib->o_slope = FIELD_GET(MT6323_BUF1_O_SLOPE_E1, buf[1]);
		slope_valid = FIELD_GET(MT6323_BUF1_ID_E1, buf[1]);
	} else if (rev >= MT6323_REV_E2) {
		calib->o_slope = (FIELD_GET(MT6323_BUF1_O_SLOPE_E2_HI, buf[1]) << 3) |
				  FIELD_GET(MT6323_BUF1_O_SLOPE_E2_LO, buf[1]);
		slope_valid = FIELD_GET(MT6323_BUF1_ID_E2, buf[1]);
	} else {
		dev_err(mt->dev, "unsupported chip id: 0x%x\n", reg);
		return -EINVAL;
	}

	if (!slope_valid)
		calib->o_slope = 0;

	calib->vts = (FIELD_GET(MT6323_BUF1_VTS, buf[1]) << 8) |
		      FIELD_GET(MT6323_BUF0_VTS, buf[0]);
	calib->degc_cali = FIELD_GET(MT6323_BUF0_DEGC_CALI, buf[0]);
	calib->o_slope_sign = FIELD_GET(MT6323_BUF1_O_SLOPE_SIGN, buf[1]);

	return 0;
}

static int mtk_pmic_thermal_get_calib_data(struct device *dev,
					   struct mtk_pmic_thermal *mt)
{
	struct mtk_pmic_calib efuse_calib = {};
	struct nvmem_cell *cell;
	size_t len;
	int ret;

	cell = nvmem_cell_get(dev, NULL);
	if (IS_ERR(cell)) {
		if (PTR_ERR(cell) != -ENOENT && PTR_ERR(cell) != -EOPNOTSUPP)
			return dev_err_probe(dev, PTR_ERR(cell),
					     "failed to get nvmem cell\n");

		dev_info(dev, "device not calibrated, using default values\n");
		mtk_pmic_thermal_precalc(mt, &mt->data->default_calib);
		return 0;
	}

	void *buf __free(kfree) = nvmem_cell_read(cell, &len);
	nvmem_cell_put(cell);
	if (IS_ERR(buf))
		return PTR_ERR(buf);

	if (len < 2 * sizeof(u16))
		return dev_err_probe(dev, -EINVAL,
				     "invalid calibration data length\n");

	ret = mt->data->extract_efuse(mt, buf, &efuse_calib);
	if (ret) {
		if (ret != -ENODATA)
			return ret;

		dev_info(dev, "device not calibrated, using default values\n");
		mtk_pmic_thermal_precalc(mt, &mt->data->default_calib);
	} else {
		mtk_pmic_thermal_precalc(mt, &efuse_calib);
	}

	return 0;
}

static int mtk_pmic_thermal_init_sensor(struct mtk_pmic_thermal *mt, int id)
{
	struct mtk_pmic_sensor *sensor = &mt->sensors[id];
	struct device *dev = mt->dev;

	sensor->mt = mt;

	if (mt->data->num_sensors > 1)
		sensor->adc_channel = devm_iio_channel_get(dev, mt->data->sensors[id]);
	else
		sensor->adc_channel = devm_iio_channel_get(dev, NULL);
	if (IS_ERR(sensor->adc_channel))
		return dev_err_probe(dev, PTR_ERR(sensor->adc_channel),
				     "failed to get channel %s\n",
				     mt->data->sensors[id]);

	sensor->tzdev = devm_thermal_of_zone_register(dev, id, sensor,
						      &mtk_pmic_thermal_ops);
	if (IS_ERR(sensor->tzdev)) {
		if (PTR_ERR(sensor->tzdev) != -ENODEV)
			return dev_err_probe(dev, PTR_ERR(sensor->tzdev),
					     "failed to register thermal zone %d\n",
					     id);
		return 0;
	}

	return devm_thermal_add_hwmon_sysfs(dev, sensor->tzdev);
}

static int mtk_pmic_thermal_probe(struct platform_device *pdev)
{
	const struct mtk_thermal_data *data = device_get_match_data(&pdev->dev);
	struct mt6397_chip *chip = dev_get_drvdata(pdev->dev.parent);
	struct device *dev = &pdev->dev;
	struct mtk_pmic_thermal *mt;
	int ret;

	if (!data)
		return -ENODEV;

	mt = devm_kzalloc_flex(dev, *mt, sensors, data->num_sensors);
	if (!mt)
		return -ENOMEM;

	if (!chip || !chip->regmap)
		return dev_err_probe(dev, -ENODEV, "failed to get parent\n");

	mt->regmap = chip->regmap;
	mt->dev = dev;
	mt->data = data;

	ret = mtk_pmic_thermal_get_calib_data(dev, mt);
	if (ret)
		return ret;

	for (int i = 0; i < mt->data->num_sensors; i++) {
		ret = mtk_pmic_thermal_init_sensor(mt, i);
		if (ret)
			return ret;
	}

	return 0;
}

static const char *const mt6323_adc_channels[] = { "vts" };

static const struct mtk_thermal_data mt6323_thermal_data = {
	.sensors = mt6323_adc_channels,
	.num_sensors = ARRAY_SIZE(mt6323_adc_channels),
	.calibration = 171,
	.adc_voltage_range = 1800,
	.adc_resolution = 32768,
	.adc_vbe_offset = 9102,
	.default_calib = { .vts = 3698, .degc_cali = 50 },
	.extract_efuse = mtk_pmic_thermal_extract_efuse_mt6323,
};

static const struct of_device_id mtk_pmic_thermal_of_match[] = {
	{ .compatible = "mediatek,mt6323-thermal", .data = &mt6323_thermal_data },
	{ }
};
MODULE_DEVICE_TABLE(of, mtk_pmic_thermal_of_match);

static struct platform_driver mtk_pmic_thermal_driver = {
	.probe = mtk_pmic_thermal_probe,
	.driver = {
		.name = "mtk-pmic-thermal",
		.of_match_table = mtk_pmic_thermal_of_match,
	},
};
module_platform_driver(mtk_pmic_thermal_driver);

MODULE_DESCRIPTION("MediaTek PMIC thermal driver");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("IIO_CONSUMER");
