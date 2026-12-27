// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/clk.h>
#include <linux/interconnect.h>
#include <linux/interrupt.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_opp.h>
#include <linux/pm_runtime.h>
#include <linux/qcom_cam_cpas_nrt.h>
#include <linux/slab.h>

#include <media/v4l2-mem2mem.h>

#include "qcom_jenc_dev.h"
#include "qcom_jenc_ops.h"
#include "qcom_jenc_res.h"
#include "qcom_jenc_v4l2.h"

#define QCOM_JPEG_ICC_AHB_AVG_KBPS	150000
#define QCOM_JPEG_ICC_AHB_PEAK_KBPS	300000
#define QCOM_JPEG_ICC_SF_AVG_KBPS	524288
#define QCOM_JPEG_ICC_SF_PEAK_KBPS	1048576

static bool jenc_icc_enable = true;
module_param_named(icc_enable, jenc_icc_enable, bool, 0644);
MODULE_PARM_DESC(icc_enable, "Vote AHB and CAMNOC SF interconnects during JPEG runtime resume");

bool qcom_jpeg_icc_enabled(void)
{
	return READ_ONCE(jenc_icc_enable);
}

static bool jenc_cpas_nrt_enable = true;
module_param_named(cpas_nrt_enable, jenc_cpas_nrt_enable, bool, 0644);
MODULE_PARM_DESC(cpas_nrt_enable, "Hold CPAS NRT path via CPAS NRT bridge during JPEG runtime resume");

bool qcom_jpeg_cpas_nrt_enabled(void)
{
	return READ_ONCE(jenc_cpas_nrt_enable);
}

enum jpeg_opp_clks_id {
	JPEG_OPP_CNOC_IDX = 0,
	JPEG_OPP_CORE_IDX
};

static const char * const opp_clk_names[] = {
	[JPEG_OPP_CNOC_IDX] = "cnoc_axi",
	[JPEG_OPP_CORE_IDX] = "jpeg",
	NULL,
};

static struct dev_pm_opp_config opp_config = {
	.clk_names = opp_clk_names,
	.config_clks = dev_pm_opp_config_clks_simple,
};

static int qcom_jpeg_opp_init(struct qcom_jenc_dev *jenc)
{
	struct dev_pm_opp *opp;
	int rc;

	if (!of_find_property(jenc->dev->of_node, "operating-points-v2", NULL)) {
		jenc->has_opp = false;
		jenc->max_freq = jenc->res->ref_clk_hz;
		jenc->opt_freq = jenc->max_freq;
		return 0;
	}

	rc = devm_pm_opp_set_config(jenc->dev, &opp_config);
	if (rc)
		return rc;

	rc = devm_pm_opp_of_add_table(jenc->dev);
	if (rc && rc != -ENODEV)
		return rc;

	/* initialize the maximum available frequency for the JPEG core */
	jenc->max_freq = ULONG_MAX;
	opp = dev_pm_opp_find_freq_floor_indexed(jenc->dev, &jenc->max_freq, JPEG_OPP_CORE_IDX);
	if (IS_ERR(opp))
		return PTR_ERR(opp);

	jenc->has_opp = true;
	dev_pm_opp_put(opp);

	/* initialize the default optimized frequency for the JPEG core */
	jenc->opt_freq = jenc->max_freq;

	dev_dbg(jenc->dev, "JPEG max clocks is: %lu\n", jenc->max_freq);

	return 0;
}

static int qcom_jpeg_clk_init(struct qcom_jenc_dev *jenc)
{
	jenc->num_clks = devm_clk_bulk_get_all(jenc->dev, &jenc->clks);
	if (jenc->num_clks < 0)
		return jenc->num_clks;

	return 0;
}

static int qcom_jpeg_icc_init(struct qcom_jenc_dev *jenc)
{
	jenc->icc_ahb = devm_of_icc_get(jenc->dev, "ahb");
	if (IS_ERR(jenc->icc_ahb))
		return PTR_ERR(jenc->icc_ahb);

	jenc->icc_sf = devm_of_icc_get(jenc->dev, "sf_0");
	if (IS_ERR(jenc->icc_sf))
		return PTR_ERR(jenc->icc_sf);

	return 0;
}

static int qcom_jpeg_icc_on(struct qcom_jenc_dev *jenc)
{
	int rc;

	if (!READ_ONCE(jenc_icc_enable)) {
		jenc->icc_active = false;
		return 0;
	}

	rc = icc_set_bw(jenc->icc_ahb, QCOM_JPEG_ICC_AHB_AVG_KBPS,
			QCOM_JPEG_ICC_AHB_PEAK_KBPS);
	if (rc)
		return rc;

	rc = icc_set_bw(jenc->icc_sf, QCOM_JPEG_ICC_SF_AVG_KBPS,
			QCOM_JPEG_ICC_SF_PEAK_KBPS);
	if (rc) {
		icc_set_bw(jenc->icc_ahb, 0, 0);
		return rc;
	}

	jenc->icc_active = true;
	return 0;
}

static void qcom_jpeg_icc_off(struct qcom_jenc_dev *jenc)
{
	if (!jenc->icc_active)
		return;

	icc_set_bw(jenc->icc_sf, 0, 0);
	icc_set_bw(jenc->icc_ahb, 0, 0);
	jenc->icc_active = false;
}

static int qcom_jpeg_clk_on(struct qcom_jenc_dev *jenc)
{
	struct dev_pm_opp *opp;
	int rc;

	rc = clk_bulk_prepare_enable(jenc->num_clks, jenc->clks);
	if (rc)
		return rc;

	if (!jenc->has_opp)
		return 0;

	/* setup the OPP according to the calculated optimal frequency */
	opp = dev_pm_opp_find_freq_ceil_indexed(jenc->dev, &jenc->opt_freq, JPEG_OPP_CORE_IDX);
	if (IS_ERR(opp)) {
		rc = PTR_ERR(opp);
		goto err_clk_disable;
	}

	rc = dev_pm_opp_set_opp(jenc->dev, opp);
	if (rc)
		goto err_dev_pm_opp;

	dev_dbg(jenc->dev, "selected OPP clocks cnoc=%lu, core=%lu\n",
		dev_pm_opp_get_freq_indexed(opp, JPEG_OPP_CNOC_IDX),
		dev_pm_opp_get_freq_indexed(opp, JPEG_OPP_CORE_IDX));

	dev_pm_opp_put(opp);

	return 0;

err_dev_pm_opp:
	dev_pm_opp_put(opp);
err_clk_disable:
	clk_bulk_disable_unprepare(jenc->num_clks, jenc->clks);

	return rc;
}

static void qcom_jpeg_clk_off(struct qcom_jenc_dev *jenc)
{
	if (jenc->has_opp)
		dev_pm_opp_set_opp(jenc->dev, NULL);
	clk_bulk_disable_unprepare(jenc->num_clks, jenc->clks);
	jenc->opt_freq = jenc->max_freq;
}

/* qcom_jpeg_camss_get - resume the parent CAMSS device */
static int qcom_jpeg_camss_get(struct qcom_jenc_dev *jenc)
{
	if (jenc->camss_dev && jenc->camss_dev->driver)
		return pm_runtime_resume_and_get(jenc->camss_dev);
	return 0;
}

/* qcom_jpeg_camss_put - release the parent CAMSS device */
static void qcom_jpeg_camss_put(struct qcom_jenc_dev *jenc)
{
	if (jenc->camss_dev && jenc->camss_dev->driver)
		pm_runtime_put_sync(jenc->camss_dev);
}

static int qcom_jpeg_pm_suspend(struct device *dev)
{
	struct qcom_jenc_dev *jenc = dev_get_drvdata(dev);

	qcom_jpeg_clk_off(jenc);
	qcom_jpeg_icc_off(jenc);
	if (jenc->nrt_held) {
		jenc->nrt_held = false;
		qcom_cam_cpas_nrt_put();
	}
	qcom_jpeg_camss_put(jenc);

	return 0;
}

static int qcom_jpeg_pm_resume(struct device *dev)
{
	struct qcom_jenc_dev *jenc = dev_get_drvdata(dev);
	int rc;

	rc = qcom_jpeg_camss_get(jenc);
	if (rc)
		return rc;

	jenc->nrt_held = false;
	if (qcom_jpeg_cpas_nrt_enabled()) {
		rc = qcom_cam_cpas_nrt_get();
		if (rc == 1) {
			jenc->nrt_held = true;
		} else if (rc < 0) {
			dev_err(jenc->dev, "CPAS NRT bridge get failed: %d\n", rc);
			qcom_jpeg_camss_put(jenc);
			return rc;
		} else {
			dev_warn_once(jenc->dev, "CPAS NRT bridge provider not available; continuing without CPAS NRT hold\n");
		}
	}

	rc = qcom_jpeg_icc_on(jenc);
	if (rc) {
		if (jenc->nrt_held) {
			jenc->nrt_held = false;
			qcom_cam_cpas_nrt_put();
		}
		qcom_jpeg_camss_put(jenc);
		return rc;
	}

	rc = qcom_jpeg_clk_on(jenc);
	if (rc) {
		qcom_jpeg_icc_off(jenc);
		if (jenc->nrt_held) {
			jenc->nrt_held = false;
			qcom_cam_cpas_nrt_put();
		}
		qcom_jpeg_camss_put(jenc);
		return rc;
	}

	return 0;
}

static int qcom_jpeg_pm_system_suspend(struct device *dev)
{
	struct qcom_jenc_dev *jenc = dev_get_drvdata(dev);
	int rc;

	v4l2_m2m_suspend(jenc->m2m_dev);

	rc = pm_runtime_force_suspend(dev);
	if (rc)
		v4l2_m2m_resume(jenc->m2m_dev);

	return rc;
}

static int qcom_jpeg_pm_system_resume(struct device *dev)
{
	struct qcom_jenc_dev *jenc = dev_get_drvdata(dev);
	int rc;

	rc = pm_runtime_force_resume(dev);
	if (rc)
		return rc;

	v4l2_m2m_resume(jenc->m2m_dev);

	return 0;
}

static _DEFINE_DEV_PM_OPS(qcom_jpeg_pm_ops,
			  qcom_jpeg_pm_system_suspend, qcom_jpeg_pm_system_resume,
			  qcom_jpeg_pm_suspend, qcom_jpeg_pm_resume, NULL);

static void qcom_jenc_unregister_v4l2(void *data)
{
	v4l2_device_unregister(data);
}

static int qcom_jpeg_probe(struct platform_device *pdev)
{
	const struct qcom_dev_resources *res;
	struct qcom_jenc_dev *jenc;
	int rc;

	jenc = devm_kzalloc(&pdev->dev, sizeof(*jenc), GFP_KERNEL);
	if (!jenc)
		return -ENOMEM;

	jenc->dev = &pdev->dev;
	jenc->camss_dev = pdev->dev.parent;
	platform_set_drvdata(pdev, jenc);
	rc = devm_mutex_init(&pdev->dev, &jenc->dev_mutex);
	if (rc)
		goto err_free_jenc;
	spin_lock_init(&jenc->hw_lock);
	init_completion(&jenc->reset_complete);
	init_completion(&jenc->stop_complete);

	res = device_get_match_data(jenc->dev);
	if (!res) {
		rc = dev_err_probe(jenc->dev, -ENODEV, "unsupported SoC\n");
		goto err_free_jenc;
	}
	jenc->res = res;

	if (!jenc->res->hw_ops) {
		rc = dev_err_probe(jenc->dev, -EINVAL, "missing hw resources\n");
		goto err_free_jenc;
	}

	rc = dma_set_mask_and_coherent(jenc->dev, DMA_BIT_MASK(32));
	if (rc) {
		dev_err_probe(jenc->dev, rc, "failed to set DMA mask\n");
		goto err_free_jenc;
	}

	jenc->jpeg_base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(jenc->jpeg_base)) {
		rc = dev_err_probe(jenc->dev, PTR_ERR(jenc->jpeg_base),
				   "failed to map JPEG resource\n");
		goto err_free_jenc;
	}

	rc = qcom_jpeg_opp_init(jenc);
	if (rc) {
		dev_err_probe(jenc->dev, rc, "failed to init OPP\n");
		goto err_free_jenc;
	}

	rc = qcom_jpeg_clk_init(jenc);
	if (rc) {
		dev_err_probe(jenc->dev, rc, "failed to init clocks\n");
		goto err_free_jenc;
	}

	rc = qcom_jpeg_icc_init(jenc);
	if (rc) {
		dev_err_probe(jenc->dev, rc, "failed to init interconnects\n");
		goto err_free_jenc;
	}

	jenc->irq = platform_get_irq(pdev, 0);
	if (jenc->irq < 0) {
		rc = dev_err_probe(jenc->dev, jenc->irq, "failed to get IRQ\n");
		goto err_free_jenc;
	}

	rc = devm_request_threaded_irq(jenc->dev, jenc->irq,
				       jenc->res->hw_ops->hw_irq_top,
				       jenc->res->hw_ops->hw_irq_bot,
				       IRQF_ONESHOT | IRQF_NO_AUTOEN, dev_name(jenc->dev), jenc);
	if (rc) {
		dev_err_probe(jenc->dev, rc, "failed to request IRQ\n");
		goto err_free_jenc;
	}

	rc = v4l2_device_register(jenc->dev, &jenc->v4l2_dev);
	if (rc) {
		dev_err_probe(jenc->dev, rc, "failed to register V4L2 device\n");
		goto err_free_jenc;
	}

	rc = devm_add_action_or_reset(jenc->dev, qcom_jenc_unregister_v4l2,
				      &jenc->v4l2_dev);
	if (rc)
		goto err_free_jenc;

	rc = devm_pm_runtime_enable(jenc->dev);
	if (rc)
		goto err_free_jenc;

	rc = qcom_jpeg_v4l2_register(jenc);
	if (rc) {
		dev_err_probe(jenc->dev, rc, "failed to register video device\n");
		goto err_free_jenc;
	}

	dev_dbg(jenc->dev, "Qualcomm JPEG encoder registered\n");

	return 0;

err_free_jenc:
	return rc;
}

static const struct of_device_id qcom_jpeg_of_match[] = {
	{
		.compatible	= "qcom,sm8250-jenc",
		.data		= &qcom_t165_t480_jpeg_drvdata
	},
	{
		.compatible	= "qcom,sm8750-jenc",
		.data		= &qcom_t165_t480_jpeg_drvdata
	},
	{ }
};
MODULE_DEVICE_TABLE(of, qcom_jpeg_of_match);

static struct platform_driver qcom_jpeg_platform_driver = {
	.probe  = qcom_jpeg_probe,
	.driver = {
		.name = QCOM_JPEG_ENC_NAME,
		.of_match_table = qcom_jpeg_of_match,
		.pm             = pm_ptr(&qcom_jpeg_pm_ops),
	},
};

module_platform_driver(qcom_jpeg_platform_driver);

MODULE_DESCRIPTION("QCOM JPEG mem2mem V4L2 encoder");
MODULE_LICENSE("GPL");
