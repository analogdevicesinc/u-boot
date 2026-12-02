// SPDX-License-Identifier: GPL-2.0-only
/*
 * Reset controller for the MISCREG integration register file found on Analog
 * Devices ADSP-SC84x processors.
 *
 * Copyright (c) 2026 Analog Devices, Inc.
 */

#include <dm.h>
#include <regmap.h>
#include <reset-uclass.h>
#include <syscon.h>
#include <dm/device_compat.h>
#include <linux/bitops.h>
#include <linux/err.h>

#include <dt-bindings/reset/adi,sc846-miscreg-reset.h>

#define SC846_MISCREG_CAN_SYSCTL		0x010
#define SC846_MISCREG_CAN_SYSCTL_CAN0_SRST	BIT(3)
#define SC846_MISCREG_CAN_SYSCTL_CAN1_SRST	BIT(7)

#define SC846_MISCREG_XSPI_RSTCTL		0x130
#define SC846_MISCREG_XSPI1_RSTCTL		0x330
/*
 * NHRST_MSK (controller system reset), NPRST_MSK (controller and PHY MMR
 * reset) and NRFRST_MSK (controller and PHY xSPI clock domain reset) mask the
 * respective active low reset inputs, so a set bit releases the domain.
 */
#define SC846_MISCREG_XSPI_RSTCTL_MSK		GENMASK(2, 0)

struct sc846_miscreg_reset_line {
	unsigned int reg;
	u32 mask;
	bool active_low;
};

struct sc846_miscreg_reset_priv {
	struct regmap *regmap;
};

static const struct sc846_miscreg_reset_line sc846_reset_lines[] = {
	[ADI_SC846_RESET_XSPI0] = {
		.reg = SC846_MISCREG_XSPI_RSTCTL,
		.mask = SC846_MISCREG_XSPI_RSTCTL_MSK,
		.active_low = true,
	},
	[ADI_SC846_RESET_XSPI1] = {
		.reg = SC846_MISCREG_XSPI1_RSTCTL,
		.mask = SC846_MISCREG_XSPI_RSTCTL_MSK,
		.active_low = true,
	},
	[ADI_SC846_RESET_CAN0] = {
		.reg = SC846_MISCREG_CAN_SYSCTL,
		.mask = SC846_MISCREG_CAN_SYSCTL_CAN0_SRST,
	},
	[ADI_SC846_RESET_CAN1] = {
		.reg = SC846_MISCREG_CAN_SYSCTL,
		.mask = SC846_MISCREG_CAN_SYSCTL_CAN1_SRST,
	},
};

static int sc846_miscreg_reset_request(struct reset_ctl *rst)
{
	if (rst->id >= ARRAY_SIZE(sc846_reset_lines))
		return -EINVAL;

	return 0;
}

static int sc846_miscreg_reset_update(struct reset_ctl *rst, bool assert)
{
	struct sc846_miscreg_reset_priv *priv = dev_get_priv(rst->dev);
	const struct sc846_miscreg_reset_line *line = &sc846_reset_lines[rst->id];

	return regmap_update_bits(priv->regmap, line->reg, line->mask,
				  assert != line->active_low ? line->mask : 0);
}

static int sc846_miscreg_reset_assert(struct reset_ctl *rst)
{
	return sc846_miscreg_reset_update(rst, true);
}

static int sc846_miscreg_reset_deassert(struct reset_ctl *rst)
{
	return sc846_miscreg_reset_update(rst, false);
}

static int sc846_miscreg_reset_status(struct reset_ctl *rst)
{
	struct sc846_miscreg_reset_priv *priv = dev_get_priv(rst->dev);
	const struct sc846_miscreg_reset_line *line = &sc846_reset_lines[rst->id];
	uint val;
	int ret;

	ret = regmap_read(priv->regmap, line->reg, &val);
	if (ret)
		return ret;

	if (line->active_low)
		val = ~val;

	/* the line is asserted while any bit of the group is */
	return !!(val & line->mask);
}

static const struct reset_ops sc846_miscreg_reset_ops = {
	.request = sc846_miscreg_reset_request,
	.rst_assert = sc846_miscreg_reset_assert,
	.rst_deassert = sc846_miscreg_reset_deassert,
	.rst_status = sc846_miscreg_reset_status,
};

static int sc846_miscreg_reset_probe(struct udevice *dev)
{
	struct sc846_miscreg_reset_priv *priv = dev_get_priv(dev);

	priv->regmap = syscon_node_to_regmap(dev_ofnode(dev));
	if (IS_ERR(priv->regmap)) {
		dev_err(dev, "failed to get the MISCREG register map\n");
		return PTR_ERR(priv->regmap);
	}

	return 0;
}

static const struct udevice_id sc846_miscreg_reset_ids[] = {
	{ .compatible = "adi,sc846-miscreg" },
	{ }
};

U_BOOT_DRIVER(sc846_miscreg_reset) = {
	.name = "adsp-sc846-miscreg-reset",
	.id = UCLASS_RESET,
	.of_match = sc846_miscreg_reset_ids,
	.probe = sc846_miscreg_reset_probe,
	.priv_auto = sizeof(struct sc846_miscreg_reset_priv),
	.ops = &sc846_miscreg_reset_ops,
};
