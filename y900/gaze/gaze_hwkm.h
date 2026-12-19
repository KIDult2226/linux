/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef TB522FU_GAZE_HWKM_H
#define TB522FU_GAZE_HWKM_H
#include <linux/ioctl.h>
#include <linux/types.h>

/* Fixed sizes, no pointers or padding. Salt and all header fields are AAD.
 * SEAL takes a 32-byte data key in box and generates the wrap and nonce.
 * OPEN returns only the authenticated data key in box, never the SCM secret.
 */
#define GAZE_DEVICE "tb522fu-gaze-hwkm"
#define GAZE_KEY_LEN 32
#define GAZE_WRAP_LEN 100
#define GAZE_TAG_LEN 16
struct gaze_blob {
	__u8 salt[16];
	__u8 wrapped[GAZE_WRAP_LEN];
	__u8 nonce[12];
	__u8 box[GAZE_KEY_LEN + GAZE_TAG_LEN];
};
struct gaze_request {
	__u8 password_key[GAZE_KEY_LEN];
	struct gaze_blob blob;
};
#define GAZE_SEAL _IOWR('G', 0xa0, struct gaze_request)
#define GAZE_OPEN _IOWR('G', 0xa1, struct gaze_request)
#endif
