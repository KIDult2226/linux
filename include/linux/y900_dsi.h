/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_Y900_DSI_H
#define _LINUX_Y900_DSI_H

#include <linux/of.h>
#include <drm/drm_atomic.h>
#include <drm/drm_connector.h>
#include <drm/drm_crtc.h>

/* Both DSI hosts and the panel bridge must agree for this commit only.
 * In particular, TEST_ONLY and a queued page flip cannot change the result.
 * A full panel cycle would also tear down the shared NT36536 touch follower.
 */
static inline bool y900_keep_dsi_link(struct drm_atomic_commit *state,
				      struct drm_encoder *encoder)
{
	struct drm_connector *conn;
	struct drm_connector_state *before, *after;
	struct drm_crtc_state *old, *new;

	if (!of_machine_is_compatible("lenovo,y900"))
		return false;
	conn = drm_atomic_get_old_connector_for_encoder(state, encoder);
	if (!conn || conn->connector_type != DRM_MODE_CONNECTOR_DSI ||
	    conn != drm_atomic_get_new_connector_for_encoder(state, encoder))
		return false;
	before = drm_atomic_get_old_connector_state(state, conn);
	after = drm_atomic_get_new_connector_state(state, conn);
	if (!before->crtc || before->crtc != after->crtc ||
	    before->link_status != DRM_LINK_STATUS_GOOD ||
	    after->link_status != DRM_LINK_STATUS_GOOD)
		return false;
	old = drm_atomic_get_old_crtc_state(state, before->crtc);
	new = drm_atomic_get_new_crtc_state(state, after->crtc);
	return old && new && old->active && new->active && new->mode_changed &&
	       !old->self_refresh_active && !new->self_refresh_active &&
	       old->mode.hdisplay == 3840 && new->mode.hdisplay == 3840 &&
	       old->mode.vdisplay == 2560 && new->mode.vdisplay == 2560 &&
	       old->mode.flags == new->mode.flags &&
	       (old->mode.clock != new->mode.clock ||
		old->mode.vtotal != new->mode.vtotal || new->color_mgmt_changed);
}

void y900_dsi_panel_init_begin(void);
void y900_dsi_panel_init_end(void);

#endif /* _LINUX_Y900_DSI_H */
