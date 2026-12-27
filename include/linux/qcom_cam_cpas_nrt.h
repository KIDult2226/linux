/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Bridge between non-DT consumers (e.g. mainline qcom-jenc) and a registered
 * CPAS NRT client provider (downstream camera_qcs9100 CPAS driver).
 */

#ifndef __LINUX_QCOM_CAM_CPAS_NRT_H__
#define __LINUX_QCOM_CAM_CPAS_NRT_H__

#include <linux/module.h>

struct qcom_cam_cpas_nrt_ops {
	struct module *owner;
	int (*get)(void *priv);
	int (*put)(void *priv);
};

int qcom_cam_cpas_nrt_register(const struct qcom_cam_cpas_nrt_ops *ops,
			       void *priv);
void qcom_cam_cpas_nrt_unregister(const struct qcom_cam_cpas_nrt_ops *ops);
int qcom_cam_cpas_nrt_get(void);
void qcom_cam_cpas_nrt_put(void);

#endif /* __LINUX_QCOM_CAM_CPAS_NRT_H__ */
