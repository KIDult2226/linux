// SPDX-License-Identifier: GPL-2.0
// Shared Awinic tuning transport. Does not own a stream or amplifier.
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/slab.h>
#include "q6apm.h"
#include "aw_pair.h"

#define SKT_OOB_CAPACITY 14000u

int skt_stereo_send_oob(struct q6apm *apm, const void *payload, size_t len)
{
	struct q6apm_oob *oob;
	int ret, urc;

	if (!apm || !payload || !len || (len > SKT_OOB_CAPACITY &&
	    (payload != aw_bank_packet || len != sizeof(aw_bank_packet))))
		return -EINVAL;


	/* One OOB transaction at a time; this also serializes APM remove. */
	mutex_lock(&q6apm_oob_call_lock);
	if (atomic_read(&q6apm_oob_removed)) {
		ret = -ENODEV;
		goto out;
	}
	oob = kzalloc(sizeof(*oob), GFP_KERNEL);
	if (!oob) {
		ret = -ENOMEM;
		goto out;
	}
	/* Object creation owns the initial reference; covers early EBUSY/
	 * EPROBE_DEFER/ENODEV returns so the caller's put is always valid. */
	refcount_set(&oob->ref, 1);

	ret = q6apm_oob_map(apm, oob, len);
	if (ret) {
		/* A timeout/unknown handle path keeps DSP ownership and the
		 * heap object alive; never free or reuse it here. */
		if (!oob->dsp_owned) {
			q6apm_oob_free(apm, oob);
			q6apm_oob_put(oob);
		}
		goto out;
	}

	ret = q6apm_oob_set_cfg(apm, oob, payload, len);
	if (!ret && payload == aw_bank_packet) {
		const struct apm_module_param_data *bank = oob->buf;

		dma_rmb();
		if (bank->error_code)
			ret = -EREMOTEIO;
	}
	if (oob->dsp_owned) {
		urc = q6apm_oob_unmap(apm, oob);
		if (!ret)
			ret = urc;
	}
	if (!oob->dsp_owned) {
		q6apm_oob_free(apm, oob);
		q6apm_oob_put(oob);
	}
out:
	mutex_unlock(&q6apm_oob_call_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(skt_stereo_send_oob);
MODULE_LICENSE("GPL");
