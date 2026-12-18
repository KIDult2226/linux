// SPDX-License-Identifier: GPL-2.0-only
#include <linux/module.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include "board.h"
static const u8 slot[] __aligned(8) = {
#include "card.inc"
};

#define RSC "/soc@0/rsc@16500000"
#define PMIC RSC "/regulators-b"
#define TLMM "/soc@0/pinctrl@f100000"
#define SDCC "/soc@0/mmc@8804000"

static bool absent(const char *path)
{
    struct device_node *np = of_find_node_by_path(path);

    of_node_put(np);
    return !np;
}

/*
 * The overlay was captured from an older FDT and carries numeric phandles for
 * TLMM (cd-gpios) and PM8550 bob1 (vdd-l8-l9-supply). Phandles move whenever
 * the board DTB changes, so patch those two property values from the live FDT
 * before applying the overlay instead of hard-coding a stale DTB phandle.
 */
static int patch_overlay_phandle(u8 *blob, size_t size, const char *propname,
                                 u32 phandle)
{
    u32 off_struct, off_strings, pos;
    int patched = 0;

    if (size < 40 || get_unaligned_be32(blob) != 0xd00dfeed)
        return 0;
    off_struct = get_unaligned_be32(blob + 8);
    off_strings = get_unaligned_be32(blob + 12);
    pos = off_struct;
    while (pos + 4 <= size) {
        u32 token = get_unaligned_be32(blob + pos);
        pos += 4;
        if (token == 1) { /* FDT_BEGIN_NODE */
            while (pos < size && blob[pos])
                pos++;
            pos = (pos + 4) & ~3U;
        } else if (token == 3) { /* FDT_PROP */
            u32 len, nameoff;
            if (pos + 8 > size)
                break;
            len = get_unaligned_be32(blob + pos);
            nameoff = get_unaligned_be32(blob + pos + 4);
            pos += 8;
            if (pos + len > size || off_strings + nameoff >= size)
                break;
            if (!strcmp((const char *)(blob + off_strings + nameoff), propname) &&
                len >= 4) {
                put_unaligned_be32(phandle, blob + pos);
                patched++;
            }
            pos += (len + 3) & ~3U;
        } else if (token == 2 || token == 4) { /* END_NODE / NOP */
            continue;
        } else if (token == 9) { /* FDT_END */
            break;
        } else {
            break;
        }
    }
    return patched;
}

static int __init tb522fu_sd_init(void)
{
    struct device_node *host, *tlmm, *bob;
    u32 tlmm_phandle, bob_phandle;
    u8 *blob;
    int id = 0, ret;
    bool ok;

    if (!of_machine_is_compatible("lenovo,y900") ||
        !of_machine_is_compatible("qcom,sm8750") ||
        !absent(PMIC "/ldo9") || !absent(RSC "/regulators-b-sd"))
        return -ENODEV;

    tlmm = of_find_node_by_path(TLMM);
    ok = tlmm && of_device_is_available(tlmm) &&
        of_device_is_compatible(tlmm, "qcom,sm8750-tlmm");
    tlmm_phandle = tlmm ? tlmm->phandle : 0;
    of_node_put(tlmm);
    if (!ok || !tlmm_phandle)
        return -ENODEV;

    bob = of_find_node_by_path(PMIC "/bob1");
    ok = bob && of_device_is_available(bob);
    bob_phandle = bob ? bob->phandle : 0;
    of_node_put(bob);
    if (!ok || !bob_phandle)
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

    blob = kmemdup(slot, sizeof(slot), GFP_KERNEL);
    if (!blob)
        return -ENOMEM;
    if (!patch_overlay_phandle(blob, sizeof(slot), "cd-gpios", tlmm_phandle) ||
        !patch_overlay_phandle(blob, sizeof(slot), "vdd-l8-l9-supply", bob_phandle)) {
        kfree(blob);
        return -EINVAL;
    }

    ret = of_overlay_fdt_apply(blob, sizeof(slot), &id, NULL);
    kfree(blob);
    if (ret && id > 0)
        of_overlay_remove(&id);
    return ret;
}

// Boot-lifetime hardware, not a removable overlay while filesystems can be live.
module_init(tb522fu_sd_init);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Lenovo TB522FU SDCC2 slot on the factory level shifter");
