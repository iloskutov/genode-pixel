/*
 * \brief  Fuel-gauge models of the batteries of the Pixel 7
 * \author Ivan Loskutov
 * \date   2026-12-22
 *
 * The values of the vendor's device tree, gs201-panther-battery-data.dtsi
 * (maxim,fg-model and maxim,fg-params), selected by the battery ID in the
 * EEPROM of the battery pack. The generic model of ID 0 is left out: a
 * battery of unknown ID gets no model.
 */

/*
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Copyright 2021 Google LLC
 */

#ifndef _MODEL_DATA_H_
#define _MODEL_DATA_H_

#include <model.h>

namespace Max77759_gauge {

	static constexpr Model models[] = {
		{
			.name = "ATL", .battery_id = 1, .version = 2,
			.table = {
				0x8c80, 0xb770, 0xb8f0, 0xba50, 0xbb40, 0xbc30, 0xbe00, 0xbfd0,
				0xc1b0, 0xc3a0, 0xc6b0, 0xc9c0, 0xd020, 0xd300, 0xd5e0, 0xdc30,
				0x0080, 0x1070, 0x1020, 0x0ed0, 0x0f00, 0x1700, 0x1530, 0x0c20,
				0x0c40, 0x07f0, 0x07f0, 0x06f0, 0x0710, 0x06d0, 0x06f0, 0x06f0,
				0x0200, 0x0200, 0x0200, 0x0200, 0x0200, 0x0200, 0x0200, 0x0200,
				0x0200, 0x0200, 0x0200, 0x0200, 0x0200, 0x0200, 0x0200, 0x0200,
			},
			.params = {
				.relax_cfg    = 0x0839,
				.learn_cfg    = 0x260e,
				.config       = 0x4217,
				.config2      = 0x0090,
				.full_soc_thr = 0x5f00,
				.full_cap_rep = 0x0873,
				.design_cap   = 0x0873,
				.dpacc        = 0x3200,
				.dqacc        = 0x021c,
				.full_cap_nom = 0x0873,
				.v_empty      = 0xa561,
				.qr_table00   = 0x1f00,
				.qr_table10   = 0x0d80,
				.qr_table20   = 0x0480,
				.qr_table30   = 0x0400,
				.rcomp0       = 0x0740,
				.temp_co      = 0x1a02,
				.ichg_term    = 0x0557,
				.tgain        = 0xed51,
				.toff         = 0x1eba,
				.tcurve       = 0x0014,
				.misc_cfg     = 0x3870,
				.at_rate      = 0x1900,
				.convg_cfg    = 0x2241,
				.filter_cfg   = 0xc613,
				.task_period  = 0x2d00,
			},
		},
		{
			.name = "LSN", .battery_id = 3, .version = 2,
			.table = {
				0xa4f0, 0xb750, 0xb8b0, 0xba50, 0xbbe0, 0xbd60, 0xbe70, 0xbf80,
				0xc170, 0xc320, 0xc960, 0xced0, 0xd210, 0xd580, 0xd8a0, 0xdc60,
				0x0160, 0x0f30, 0x0e00, 0x1210, 0x1500, 0x1800, 0x1520, 0x0da0,
				0x0be0, 0x07f0, 0x06c0, 0x06f0, 0x06e0, 0x06f0, 0x05f0, 0x05f0,
				0x0200, 0x0200, 0x0200, 0x0200, 0x0200, 0x0200, 0x0200, 0x0200,
				0x0200, 0x0200, 0x0200, 0x0200, 0x0200, 0x0200, 0x0200, 0x0200,
			},
			.params = {
				.relax_cfg    = 0x0839,
				.learn_cfg    = 0x260e,
				.config       = 0x4217,
				.config2      = 0x0090,
				.full_soc_thr = 0x5f00,
				.full_cap_rep = 0x0891,
				.design_cap   = 0x0891,
				.dpacc        = 0x3200,
				.dqacc        = 0x0224,
				.full_cap_nom = 0x0891,
				.v_empty      = 0xa561,
				.qr_table00   = 0x2500,
				.qr_table10   = 0x1180,
				.qr_table20   = 0x0780,
				.qr_table30   = 0x0580,
				.rcomp0       = 0x0740,
				.temp_co      = 0x1802,
				.ichg_term    = 0x0557,
				.tgain        = 0xed51,
				.toff         = 0x1eba,
				.tcurve       = 0x0014,
				.misc_cfg     = 0x3870,
				.at_rate      = 0x1900,
				.convg_cfg    = 0x2241,
				.filter_cfg   = 0xc613,
				.task_period  = 0x2d00,
			},
		},
	};
}

#endif /* _MODEL_DATA_H_ */
