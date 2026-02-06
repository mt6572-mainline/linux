// SPDX-License-Identifier: GPL-2.0+
/*
 * Copyright (c) 2025-2026 Roman Vivchar <rva333@protonmail.com>
 */

#include "clk-mtk.h"
#include "clk-gate.h"

#include <linux/mod_devicetable.h>
#include <linux/platform_device.h>

#include <dt-bindings/clock/mediatek,mt6572-clk.h>

static const struct mtk_gate_regs mfg_cg_regs = {
	.set_ofs = 0x4,
	.clr_ofs = 0x8,
	.sta_ofs = 0x0,
};

#define GATE_MFG(_id, _name, _parent, _shift)               \
	GATE_MTK(_id, _name, _parent, &mfg_cg_regs, _shift, \
		 &mtk_clk_gate_ops_setclr)

static const struct mtk_gate mfg_clks[] = {
	GATE_MFG(CLK_MFG_BG3D, "mfg_bg3d", "mfg_mm", 0),
};

static const struct mtk_clk_desc mfg_desc = {
	.clks = mfg_clks,
	.num_clks = ARRAY_SIZE(mfg_clks),
	.need_runtime_pm = true,
};

static const struct of_device_id of_match_clk_mt6572_mfg[] = {
	{ .compatible = "mediatek,mt6572-mfgcfg", .data = &mfg_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt6572_mfg);

static struct platform_driver clk_mt6572_mfg_drv = {
	.probe = mtk_clk_simple_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt6572-mfg",
		.of_match_table = of_match_clk_mt6572_mfg,
	},
};
module_platform_driver(clk_mt6572_mfg_drv);

MODULE_DESCRIPTION("MediaTek MT6572 mfg clocks driver");
MODULE_LICENSE("GPL");
