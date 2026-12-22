// SPDX-License-Identifier: GPL-2.0-only
#include <linux/firmware.h>
#include <linux/hdmi.h>
#include <linux/math64.h>
#include <linux/of.h>
#include <linux/unaligned.h>
#include <drm/drm_atomic.h>
#include <drm/drm_connector.h>
#include <drm/drm_edid.h>
#include <drm/drm_managed.h>
#include <drm/drm_property.h>

#include "dpu_crtc.h"
#include "dpu_kms.h"
#include "dpu_lutdma.h"
#include "dpu_output_color.h"

#define COLOR_HEADER_SIZE 32
#define COLOR_IGC_BYTES (2 * DPU_IGCV5_LUT_SIZE * sizeof(struct drm_color_lut))
#define COLOR_GC_BYTES (3 * (PGC_TBL_LEN + PGC_TBL_LEN_EXTENDED) * sizeof(u32))
#define COLOR_GAMUT_BYTES (DPU_GAMUTV43_ENTRIES * 3 * sizeof(u16))
#define COLOR_FIRMWARE_SIZE (COLOR_HEADER_SIZE + COLOR_IGC_BYTES + COLOR_GC_BYTES + COLOR_GAMUT_BYTES)

/* The internal DSI panel has no EDID. This describes the calibrated RGB
 * input, not link timings: 1.435 GHz and the stretched VFP do not fit a
 * base DTD. Use the native raster at a logical 30 Hz here; the panel driver
 * alone supplies modes. CTA PQ peak/average/min: 1207/604/0.09 cd/m².
 */
static const u8 mojito_edid[256] = {
	0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x30, 0xae, 0x01, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x01, 0x24, 0x01, 0x04, 0xb0, 0x1c, 0x12, 0x78,
	0x06, 0xee, 0x91, 0xa3, 0x54, 0x4c, 0x99, 0x26, 0x0f, 0x50, 0x54, 0x20,
	0x00, 0x00, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
	0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x18, 0x8c, 0x00, 0x54, 0xf1, 0x00,
	0x2c, 0xa1, 0xa0, 0x34, 0xa2, 0x04, 0x13, 0xb7, 0x10, 0x00, 0x00, 0x1e,
	0x00, 0x00, 0x00, 0xfc, 0x00, 0x59, 0x39, 0x30, 0x30, 0x20, 0x31, 0x33,
	0x0a, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, 0x00, 0x00, 0x10,
	[111] = 0x10,
	[126] = 0x01, 0xd8,
	0x02, 0x03, 0x12, 0x80, 0xe2, 0x00, 0x4a, 0xe3, 0x05, 0x80, 0x00,
	0xe6, 0x06, 0x05, 0x01, 0x93, 0x73, 0x16,
	[255] = 0xc7,
};

static int parse_color(struct dpu_output_color *color, const struct firmware *fw,
		       unsigned int panel_id)
{
	const u8 *p;
	u32 *channels[] = { color->gamma.c0, color->gamma.c1, color->gamma.c2 };
	unsigned int table, channel, i;

	if (fw->size != COLOR_FIRMWARE_SIZE || memcmp(fw->data, "DPUCOLR1", 8) ||
	    get_unaligned_le32(fw->data + 8) != 1 ||
	    get_unaligned_le32(fw->data + 12) != panel_id ||
	    get_unaligned_le32(fw->data + 24) != COLOR_FIRMWARE_SIZE ||
	    get_unaligned_le32(fw->data + 28))
		return -EINVAL;
	p = fw->data + COLOR_HEADER_SIZE;
	for (table = 0; table < 2; table++) {
		for (i = 0; i < DPU_IGCV5_LUT_SIZE; i++, p += 8) {
			struct drm_color_lut *entry = &color->degamma[table][i];

			entry->red = get_unaligned_le16(p);
			entry->green = get_unaligned_le16(p + 2);
			entry->blue = get_unaligned_le16(p + 4);
			if (get_unaligned_le16(p + 6) ||
			    (i && (entry->red < entry[-1].red ||
				   entry->green < entry[-1].green ||
				   entry->blue < entry[-1].blue)))
				return -EINVAL;
		}
	}
	for (channel = 0; channel < 3; channel++)
		for (i = 0; i < PGC_TBL_LEN + PGC_TBL_LEN_EXTENDED; i++, p += 4) {
			u32 word = get_unaligned_le32(p);

			if (word & ~0x03ff03ff)
				return -EINVAL;
			if (i < PGC_TBL_LEN)
				channels[channel][i] = word;
			else
				color->gamma.extended[channel][i - PGC_TBL_LEN] = word;
		}
	for (i = 0; i < DPU_GAMUTV43_ENTRIES; i++)
		for (channel = 0; channel < 3; channel++, p += 2) {
			color->gamut.rgb[i][channel] = get_unaligned_le16(p);
			if (color->gamut.rgb[i][channel] > 4095)
				return -EINVAL;
		}
	color->gamma.flags = PGC_HIGH_PRECISION;
	return 0;
}

bool dpu_output_color_init(struct msm_kms *kms, struct drm_connector *connector,
			  const struct device_node *panel)
{
	struct dpu_kms *dpu_kms = to_dpu_kms(kms);
	struct dpu_output_color *color;
	const struct firmware *fw;
	const struct drm_edid *edid;
	const struct dpu_dspp_sub_blks *sblk;
	const char *name;
	unsigned int panel_id;
	int ret;

	if (!of_device_is_compatible(panel, "lenovo,y900-boe-nt36536e") ||
	    dpu_kms->output_color || !dpu_lutdma_ready(dpu_kms->lutdma) ||
	    dpu_kms->catalog->mdss_ver->core_major_ver != 12 ||
	    dpu_kms->catalog->dspp_count < 4)
		return false;
	sblk = dpu_kms->catalog->dspp[0].sblk;
	if (!sblk || sblk->gamut.base != 0x1000 || sblk->gamut.version != 0x40003 ||
	    sblk->igc.base != 0x1260 || sblk->igc.version != 0x50000 ||
	    sblk->gc.base != 0x17c0 || sblk->gc.version != 0x20000) {
		return false;
	}
	name = "qcom/sm8750/mojito-boe-display.bin";
	panel_id = 3;
	ret = firmware_request_nowarn(&fw, name, kms->dev->dev);
	if (ret) {
		drm_dbg_kms(kms->dev, "Output color calibration unavailable: %d\n", ret);
		return false;
	}
	color = drmm_kzalloc(kms->dev, sizeof(*color), GFP_KERNEL);
	ret = color ? parse_color(color, fw, panel_id) : -ENOMEM;
	release_firmware(fw);
	if (ret) {
		drm_warn(kms->dev, "Invalid output color calibration: %d\n", ret);
		return false;
	}
	/* Do not publish PQ on a missing/invalid LUT or an incomplete DPU.
	 * Only BT.2020 RGB is converted by the fixed-panel signal path.
	 */
	ret = drm_mode_create_dp_colorspace_property(connector,
		BIT(DRM_MODE_COLORIMETRY_BT2020_RGB));
	if (ret)
		return false;
	ret = drm_connector_attach_max_bpc_property(connector, 8, 10);
	if (ret)
		return false;
	edid = drm_edid_alloc(mojito_edid, sizeof(mojito_edid));
	if (!edid)
		return false;
	ret = drm_edid_connector_update(connector, edid);
	drm_edid_free(edid);
	if (ret)
		return false;
	drm_connector_attach_colorspace_property(connector);
	drm_connector_attach_hdr_output_metadata_property(connector);
	color->connector = connector;
	dpu_kms->output_color = color;
	return true;
}

static bool gamma_lut_is_identity(const struct drm_property_blob *blob)
{
	const struct drm_color_lut *lut;
	unsigned int i, size;

	if (!blob)
		return true;
	size = drm_color_lut_size(blob);
	if (size < 2)
		return false;
	lut = blob->data;
	for (i = 0; i < size; i++) {
		u64 value = (u64)i * 65535;
		u16 floor = div_u64(value, size - 1);
		u16 nearest = DIV_ROUND_CLOSEST_ULL(value, size - 1);

		/* Linear ramps may truncate or round their 16-bit samples. */
		if ((lut[i].red != floor && lut[i].red != nearest) ||
		    (lut[i].green != floor && lut[i].green != nearest) ||
		    (lut[i].blue != floor && lut[i].blue != nearest))
			return false;
	}
	return true;
}

int dpu_output_color_check(struct drm_crtc_state *state)
{
	struct msm_drm_private *priv = state->crtc->dev->dev_private;
	struct dpu_kms *kms = to_dpu_kms(priv->kms);
	struct dpu_crtc_state *cstate = to_dpu_crtc_state(state);
	struct drm_connector_state *conn_state;
	struct dpu_output_color *color = kms->output_color;
	struct drm_connector *connector;
	unsigned int mode = 0;
	int ret;

	if (!color || !state->crtc)
		return 0;
	connector = color->connector;
	/*
	 * The internal panel converter must only participate in commits for
	 * the CRTC it is attached to. Calling drm_atomic_get_connector_state()
	 * from another CRTC's atomic_check drags the panel's CRTC into the
	 * commit and breaks single-CRTC page flips.
	 */
	if (connector->state && connector->state->crtc != state->crtc &&
	    !drm_atomic_get_new_connector_state(state->state, connector)) {
		cstate->output_color_mode = 0;
		return 0;
	}
	conn_state = drm_atomic_get_connector_state(state->state, connector);
	if (IS_ERR(conn_state))
		return PTR_ERR(conn_state);
	if (state->enable && conn_state->crtc == state->crtc) {
		struct hdr_output_metadata *metadata;

		if (conn_state->hdr_output_metadata &&
		    conn_state->hdr_output_metadata->length != sizeof(*metadata)) {
			return -EINVAL;
		}
		metadata = conn_state->hdr_output_metadata ?
			conn_state->hdr_output_metadata->data : NULL;
		if (metadata && (metadata->metadata_type ||
		    metadata->hdmi_metadata_type1.metadata_type ||
		    metadata->hdmi_metadata_type1.eotf != HDMI_EOTF_SMPTE_ST2084)) {
			return -EINVAL;
		}
		if (metadata && (conn_state->colorspace != DRM_MODE_COLORIMETRY_BT2020_RGB ||
				 conn_state->max_requested_bpc < 10)) {
			return -EINVAL;
		}
		if (conn_state->colorspace == DRM_MODE_COLORIMETRY_BT2020_RGB)
			mode = metadata ? 1 : 2;
		if (mode) {
			struct drm_crtc_state *old_state;
			bool gamma_already_checked;

			old_state = drm_atomic_get_old_crtc_state(state->state, state->crtc);
			/* DRM blobs are immutable; page flips can reuse a validated ramp. */
			gamma_already_checked = to_dpu_crtc_state(old_state)->output_color_mode &&
				old_state->gamma_lut == state->gamma_lut;
			if (hweight32(state->encoder_mask) != 1 || state->ctm ||
			    state->degamma_lut) {
				return -EINVAL;
			}
			if (!gamma_already_checked && !gamma_lut_is_identity(state->gamma_lut)) {
				return -EINVAL;
			}
		}
	}
	if (mode != cstate->output_color_mode)
		state->color_mgmt_changed = true;
	cstate->output_color_mode = mode;
	ret = mode && !dpu_lutdma_ready(kms->lutdma) ? -EIO : 0;
	return ret;
}

MODULE_FIRMWARE("qcom/sm8750/mojito-boe-display.bin");
