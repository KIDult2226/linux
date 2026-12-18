// SPDX-License-Identifier: GPL-2.0-only
#include <linux/module.h>
#include <linux/of.h>
#include "board.h"
static const u8 slot[] __aligned(8) = {
#include "card.inc"
};

#define RSC "/soc@0/rsc@16500000"
#define PMIC RSC "/regulators-b"
#define TLMM "/soc@0/pinctrl@f100000"
#define SDCC "/soc@0/mmc@8804000"

static bool matches(const char *path, phandle handle)
{
    struct device_node *np = of_find_node_by_path(path);
    bool ok = np && np->phandle == handle && of_device_is_available(np);

    of_node_put(np);
    return ok;
}

static bool absent(const char *path)
{
    struct device_node *np = of_find_node_by_path(path);

    of_node_put(np);
    return !np;
}

static int __init tb522fu_sd_init(void)
{
    struct device_node *host;
    int id = 0, ret;
    bool ok;

    if (!of_machine_is_compatible("lenovo,y900") ||
        !of_machine_is_compatible("qcom,sm8750") ||
        !matches(TLMM, TLMM_PHANDLE) || !matches(PMIC "/bob1", BOB_PHANDLE) ||
        !absent(PMIC "/ldo9") || !absent(RSC "/regulators-b-sd"))
        return -ENODEV;

    host = of_find_node_by_path(SDCC);
    ok = host && of_device_is_compatible(host, "qcom,sm8750-sdhci") &&
        of_property_match_string(host, "status", "disabled") == 0 &&
        !of_property_present(host, "vmmc-supply") &&
        !of_property_present(host, "vqmmc-supply") &&
        !of_property_present(host, "cd-gpios");
    of_node_put(host);
    if (!ok)
        return -ENODEV;

    ret = of_overlay_fdt_apply(slot, sizeof(slot), &id, NULL);
    if (ret && id > 0)
        of_overlay_remove(&id);
    return ret;
}

// Boot-lifetime hardware, not a removable overlay while filesystems can be live.
module_init(tb522fu_sd_init);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Lenovo TB522FU SDCC2 slot on the factory level shifter");
