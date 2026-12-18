/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _DPU_OUTPUT_COLOR_H
#define _DPU_OUTPUT_COLOR_H

#include <drm/drm_color_mgmt.h>
#include "dpu_hw_dspp.h"
#include "dpu_hw_gamutv43.h"
#include "dpu_hw_igcv5.h"

struct device_node;
struct drm_connector;
struct msm_kms;

struct dpu_output_color {
	struct drm_connector *connector;
	struct dpu_hw_gc_lut gamma;
	struct drm_color_lut degamma[2][DPU_IGCV5_LUT_SIZE];
	struct dpu_hw_gamut_lut gamut;
};

bool dpu_output_color_init(struct msm_kms *kms, struct drm_connector *connector,
			  const struct device_node *panel);
int dpu_output_color_check(struct drm_crtc_state *state);

#endif
