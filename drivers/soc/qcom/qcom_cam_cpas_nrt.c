// SPDX-License-Identifier: GPL-2.0-only
/*
 * Built-in bridge for holding the camera CPAS NRT path awake from modules
 * that are not CPAS DT clients themselves.
 *
 * The bridge holds a sleeping mutex around provider callbacks (which sleep
 * in cam_cpas_start()/cam_cpas_stop()) and pins the provider module for the
 * entire lifetime of an acquired NRT reference.
 */

#include <linux/errno.h>
#include <linux/mutex.h>
#include <linux/printk.h>
#include <linux/qcom_cam_cpas_nrt.h>

static DEFINE_MUTEX(qcom_cam_cpas_nrt_lock);
static const struct qcom_cam_cpas_nrt_ops *nrt_ops;
static void *nrt_priv;
static unsigned int nrt_active_users;

int qcom_cam_cpas_nrt_register(const struct qcom_cam_cpas_nrt_ops *ops,
			       void *priv)
{
	int rc = 0;

	if (!ops || !ops->get || !ops->put)
		return -EINVAL;

	mutex_lock(&qcom_cam_cpas_nrt_lock);
	if (nrt_ops) {
		rc = (nrt_ops == ops && nrt_priv == priv) ? 0 : -EEXIST;
		goto out;
	}
	nrt_ops = ops;
	nrt_priv = priv;

out:
	mutex_unlock(&qcom_cam_cpas_nrt_lock);
	return rc;
}
EXPORT_SYMBOL_GPL(qcom_cam_cpas_nrt_register);

void qcom_cam_cpas_nrt_unregister(const struct qcom_cam_cpas_nrt_ops *ops)
{
	if (!ops)
		return;

	mutex_lock(&qcom_cam_cpas_nrt_lock);
	if (nrt_ops == ops) {
		if (nrt_active_users) {
			/*
			 * Keep ops/priv installed so outstanding put() calls can
			 * still reach the provider callbacks.  Module references
			 * taken in get() prevent provider unload in the meantime.
			 */
			WARN_ON(nrt_active_users != 0);
			pr_warn("qcom-cpas-nrt: unregister with %u active users; keeping ops\n",
				nrt_active_users);
		} else {
			nrt_ops = NULL;
			nrt_priv = NULL;
		}
	}
	mutex_unlock(&qcom_cam_cpas_nrt_lock);
}
EXPORT_SYMBOL_GPL(qcom_cam_cpas_nrt_unregister);

int qcom_cam_cpas_nrt_get(void)
{
	const struct qcom_cam_cpas_nrt_ops *ops;
	void *priv;
	int rc;

	mutex_lock(&qcom_cam_cpas_nrt_lock);
	if (!nrt_ops) {
		mutex_unlock(&qcom_cam_cpas_nrt_lock);
		return 0;
	}

	ops = nrt_ops;
	priv = nrt_priv;
	if (!try_module_get(ops->owner)) {
		mutex_unlock(&qcom_cam_cpas_nrt_lock);
		return 0;
	}

	rc = ops->get(priv);
	if (rc) {
		module_put(ops->owner);
		mutex_unlock(&qcom_cam_cpas_nrt_lock);
		return rc < 0 ? rc : -EIO;
	}

	nrt_active_users++;
	mutex_unlock(&qcom_cam_cpas_nrt_lock);
	return 1;
}
EXPORT_SYMBOL_GPL(qcom_cam_cpas_nrt_get);

void qcom_cam_cpas_nrt_put(void)
{
	const struct qcom_cam_cpas_nrt_ops *ops;
	void *priv;
	int rc = 0;

	mutex_lock(&qcom_cam_cpas_nrt_lock);
	if (WARN_ON(nrt_active_users == 0)) {
		mutex_unlock(&qcom_cam_cpas_nrt_lock);
		return;
	}
	if (!nrt_ops || !nrt_ops->put) {
		WARN_ON_ONCE(1);
		nrt_active_users--;
		mutex_unlock(&qcom_cam_cpas_nrt_lock);
		return;
	}

	ops = nrt_ops;
	priv = nrt_priv;
	rc = ops->put(priv);
	nrt_active_users--;
	module_put(ops->owner);
	mutex_unlock(&qcom_cam_cpas_nrt_lock);

	if (rc)
		pr_warn_ratelimited("qcom-cpas-nrt: provider put returned %d\n", rc);
}
EXPORT_SYMBOL_GPL(qcom_cam_cpas_nrt_put);
