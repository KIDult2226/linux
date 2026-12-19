// SPDX-License-Identifier: GPL-2.0-only
/*
 * TB522FU loom9. Only the password-bound Gaze template key crosses this
 * interface. No UFS data, keyslots, firmware changes, or TPM emulation.
 */
#include <crypto/aead.h>
#include <linux/cred.h>
#include <crypto/sha2.h>
#include <linux/clk.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/mutex.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/random.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include "gaze_hwkm.h"

/* drivers/soc/qcom/ice.c: qcom_ice_check_supported, HWKM v2 only. */
#define ICE_VERSION 0x8
#define ICE_FUSE_SETTING 0x10

static DEFINE_MUTEX(ice_lock);

/* Re-prepare on every use. Never use the wrapped bytes as an AES key. */
static int set_key(struct crypto_aead *tfm, const struct gaze_request *request)
{
	struct {
		u8 domain[32];
		u8 factor[GAZE_KEY_LEN];
	} input = { .domain = "TB522FU/Gaze/1001/AES256-GCM/v2" };
	u8 eph[GAZE_WRAP_LEN], secret[SHA256_DIGEST_SIZE], derived[SHA256_DIGEST_SIZE];
	int ret;

	ret = qcom_scm_prepare_ice_key(request->blob.wrapped, GAZE_WRAP_LEN, eph, sizeof(eph));
	if (ret)
		goto out;
	ret = qcom_scm_derive_sw_secret(eph, sizeof(eph), secret, sizeof(secret));
	if (ret)
		goto out;
	if (!memchr_inv(secret, 0, sizeof(secret))) {
		ret = -EKEYREJECTED;
		goto out;
	}
	memcpy(input.factor, request->password_key, sizeof(input.factor));
	hmac_sha256_usingrawkey(secret, sizeof(secret), (const u8 *)&input, sizeof(input), derived);
	memzero_explicit(&input, sizeof(input));
	ret = crypto_aead_setkey(tfm, derived, sizeof(derived));
out:
	memzero_explicit(derived, sizeof(derived));
	memzero_explicit(secret, sizeof(secret));
	memzero_explicit(eph, sizeof(eph));
	return ret;
}

static int protect(struct gaze_request *request, bool seal)
{
	DECLARE_CRYPTO_WAIT(wait);
	struct crypto_aead *tfm;
	struct aead_request *req;
	struct scatterlist sg;
	struct gaze_blob *blob = &request->blob;
	u8 iv[sizeof(blob->nonce)];
	int ret;

	tfm = crypto_alloc_aead("gcm(aes)", 0, 0);
	if (IS_ERR(tfm))
		return PTR_ERR(tfm);
	ret = crypto_aead_setauthsize(tfm, GAZE_TAG_LEN);
	if (ret)
		goto out;
	if (seal) {
		ret = qcom_scm_generate_ice_key(blob->wrapped, sizeof(blob->wrapped));
		if (ret)
			goto out;
		get_random_bytes(blob->nonce, sizeof(blob->nonce));
	}
	ret = set_key(tfm, request);
	if (ret)
		goto out;
	req = aead_request_alloc(tfm, GFP_KERNEL);
	if (!req) {
		ret = -ENOMEM;
		goto out;
	}
	memcpy(iv, blob->nonce, sizeof(iv));
	sg_init_one(&sg, blob, sizeof(*blob));
	aead_request_set_callback(req, CRYPTO_TFM_REQ_MAY_BACKLOG | CRYPTO_TFM_REQ_MAY_SLEEP,
				  crypto_req_done, &wait);
	aead_request_set_ad(req, offsetof(struct gaze_blob, box));
	aead_request_set_crypt(req, &sg, &sg, seal ? GAZE_KEY_LEN : sizeof(blob->box), iv);
	ret = crypto_wait_req(seal ? crypto_aead_encrypt(req) : crypto_aead_decrypt(req), &wait);
	aead_request_free(req);
out:
	crypto_free_aead(tfm);
	return ret;
}

/* The board's UFS driver has no ICE link. Do not change that link or bind a
 * new driver. Hold the shared UFS PHY domain and the two ICE clock votes
 * while checking the documented identification registers, read only.
 */
static int check_and_run(struct device_node *ice, struct device *ufs,
			 struct gaze_request *request, bool seal)
{
	struct resource res;
	void __iomem *base;
	struct clk *core, *iface;
	u32 ice_version;
	int ret;

	if (of_address_to_resource(ice, 0, &res) || res.start != 0x1d88000 ||
	    resource_size(&res) != 0x18000)
		return -ENODEV;
	core = of_clk_get_by_name(ice, "core");
	if (IS_ERR(core))
		return PTR_ERR(core);
	iface = of_clk_get_by_name(ice, "iface");
	if (IS_ERR(iface)) {
		ret = PTR_ERR(iface);
		goto put_core;
	}
	ret = pm_runtime_resume_and_get(ufs);
	if (ret)
		goto put_iface;
	ret = clk_prepare_enable(core);
	if (ret)
		goto put_pm;
	ret = clk_prepare_enable(iface);
	if (ret)
		goto disable_core;
	ret = -EBUSY;
	if (!request_mem_region(res.start, resource_size(&res), KBUILD_MODNAME))
		goto disable_iface;
	base = ioremap(res.start, SZ_4K);
	if (!base) {
		ret = -ENOMEM;
		goto release;
	}
	ice_version = readl(base + ICE_VERSION);
	ret = -EOPNOTSUPP;
	if (ice_version < 0x03020001 || ice_version == U32_MAX ||
	    (readl(base + ICE_FUSE_SETTING) & GENMASK(2, 0)))
		goto unmap;
	ret = protect(request, seal);
unmap:
	iounmap(base);
release:
	release_mem_region(res.start, resource_size(&res));
disable_iface:
	clk_disable_unprepare(iface);
disable_core:
	clk_disable_unprepare(core);
put_pm:
	pm_runtime_put_autosuspend(ufs);
put_iface:
	clk_put(iface);
put_core:
	clk_put(core);
	return ret;
}

static int with_hardware(struct gaze_request *request, bool seal)
{
	struct device_node *ice __free(device_node) = of_find_node_by_path("/soc@0/crypto@1d88000");
	struct device_node *ufs __free(device_node) = of_find_node_by_path("/soc@0/ufs@1d84000");
	struct platform_device *host;
	u32 a[2], b[2];
	int ret;

	if (!ice || !ufs || !of_device_is_compatible(ice, "qcom,sm8750-inline-crypto-engine") ||
	    of_device_is_available(ice) || of_property_present(ufs, "qcom,ice") ||
	    of_property_read_u32_array(ufs, "power-domains", a, 2) ||
	    of_property_read_u32_array(ice, "power-domains", b, 2) ||
	    memcmp(a, b, sizeof(a)) || !qcom_scm_is_available() ||
	    !qcom_scm_has_wrapped_key_support())
		return -ENODEV;
	host = of_find_device_by_node(ufs);
	if (!host)
		return -ENODEV;
	ret = check_and_run(ice, &host->dev, request, seal);
	platform_device_put(host);
	return ret;
}

static long gaze_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct gaze_request __user *user = (void __user *)arg;
	struct gaze_request *request;
	int ret;

	if (!uid_eq(current_euid(), GLOBAL_ROOT_UID) || current_user_ns() != &init_user_ns)
		return -EPERM;
	if (cmd != GAZE_SEAL && cmd != GAZE_OPEN)
		return -ENOTTY;
	request = kzalloc(sizeof(*request), GFP_KERNEL);
	if (!request)
		return -ENOMEM;
	if (copy_from_user(request, user, sizeof(*request))) {
		ret = -EFAULT;
		goto out;
	}
	ret = mutex_lock_interruptible(&ice_lock);
	if (ret)
		goto out;
	ret = with_hardware(request, cmd == GAZE_SEAL);
	mutex_unlock(&ice_lock);
	/* Do not publish even partial plaintext on authentication failure. */
	if (ret > 0)
		ret = -EIO;
	if (!ret && cmd == GAZE_SEAL &&
	    copy_to_user(&user->blob, &request->blob, sizeof(request->blob)))
		ret = -EFAULT;
	if (!ret && cmd == GAZE_OPEN &&
	    copy_to_user(user->blob.box, request->blob.box, GAZE_KEY_LEN))
		ret = -EFAULT;
out:
	kfree_sensitive(request);
	return ret;
}

static const struct file_operations gaze_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = gaze_ioctl,
};

static struct miscdevice gaze_hwkm = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = GAZE_DEVICE,
	.mode = 0600,
	.fops = &gaze_fops,
};

static int __init gaze_init(void)
{
	if (!of_machine_is_compatible("lenovo,y900") || !of_machine_is_compatible("qcom,sm8750"))
		return -ENODEV;
	return misc_register(&gaze_hwkm);
}

static void __exit gaze_exit(void)
{
	misc_deregister(&gaze_hwkm);
}
module_init(gaze_init);
module_exit(gaze_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("TB522FU password-bound Gaze template key protection with Qualcomm HWKM");
