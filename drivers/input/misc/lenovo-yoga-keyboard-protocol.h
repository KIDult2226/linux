/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Lenovo Yoga keyboard UART framing.
 * Protocol reference: Lenovo's GPL owb_ppp.c, published in
 * AkarinServer/Y700-Gen3-Droidian at 124f2c154a6e34a66df56afc08336cadd193d9f0.
 * Framing/dictionary verified against the TB522FU stock driver and wire logs.
 */
#ifndef _LENOVO_YOGA_KEYBOARD_PROTOCOL_H
#define _LENOVO_YOGA_KEYBOARD_PROTOCOL_H

#include <linux/errno.h>
#include <linux/types.h>

#define LY_FRAME_MAX 255
#define LY_CONTACTS 4
#define LY_TOUCH_X_MAX 3211
#define LY_TOUCH_Y_MAX 1879

static const u8 ly_dictionary[64] = {
	0xb8, 0x02, 0xd9, 0x57, 0xc6, 0x48, 0xc2, 0x13,
	0xd7, 0xa6, 0x30, 0xbf, 0x40, 0xd3, 0x07, 0xce,
	0xc3, 0xab, 0xfa, 0x51, 0x62, 0x18, 0xbd, 0x84,
	0x7d, 0xca, 0xe0, 0xcf, 0xf2, 0xac, 0xbc, 0x12,
	0xf5, 0x14, 0xd0, 0x72, 0xdc, 0x1a, 0x50, 0x00,
	0x00, 0x32, 0xd1, 0x7b, 0x33, 0xb6, 0x10, 0xdd,
	0x6a, 0x21, 0xeb, 0x7e, 0x52, 0x5b, 0x3d, 0x9f,
	0x85, 0xcb, 0x1f, 0x66, 0x73, 0x96, 0xa1, 0x60,
};

struct ly_receiver {
	u8 wire[LY_FRAME_MAX];
	unsigned int length;
};

/* Decode the escaped body, including seed and checksum, without delimiters. */
static inline int ly_decode(const u8 *wire, unsigned int length, u8 *payload)
{
	unsigned int i = 0, n = 0, last_start = 0, start;
	u8 decoded[LY_FRAME_MAX], sum = 0, value;

	if (length > LY_FRAME_MAX)
		return -EMSGSIZE;
	while (i < length) {
		start = i;
		value = wire[i++];
		if (value == 0x7e)
			return -EBADMSG;
		if (value == 0x7d) {
			if (i == length || (wire[i] != 0x5d && wire[i] != 0x5e))
				return -EBADMSG;
			value = wire[i++] ^ 0x20;
		}
		decoded[n++] = value;
		last_start = start;
	}
	if (n < 3)
		return -EBADMSG;
	for (i = 0; i < last_start; i++)
		sum += wire[i];
	if (sum != decoded[n - 1])
		return -EBADMSG;
	for (i = 1; i < n - 1; i++)
		payload[i - 1] = decoded[i] ^ ly_dictionary[(decoded[0] + i - 1) % 64];
	return n - 2;
}

/* Returns a payload length, zero while incomplete, or a rejected-frame errno. */
static inline int ly_receive_byte(struct ly_receiver *rx, u8 value, u8 *payload)
{
	int ret;

	if (!rx->length) {
		if (value == 0x7e)
			rx->wire[rx->length++] = value;
	} else if (rx->length == 1) {
		if (value == 0xff)
			rx->wire[rx->length++] = value;
		else if (value != 0x7e)
			rx->length = 0;
	} else if (value == 0x7e) {
		ret = ly_decode(rx->wire + 2, rx->length - 2, payload);
		/* Permit a shared end/start flag and recover after malformed frames. */
		rx->length = 1;
		rx->wire[0] = 0x7e;
		return ret;
	} else if (rx->length >= LY_FRAME_MAX - 1) {
		rx->length = 0;
		return -EMSGSIZE;
	} else {
		rx->wire[rx->length++] = value;
	}
	return 0;
}

static inline int ly_put_escaped(u8 value, u8 *wire, unsigned int *length)
{
	unsigned int needed = (value == 0x7d || value == 0x7e) ? 2 : 1;

	if (*length + needed >= LY_FRAME_MAX)
		return -EMSGSIZE;
	if (needed == 2) {
		wire[(*length)++] = 0x7d;
		wire[(*length)++] = value ^ 0x20;
	} else {
		wire[(*length)++] = value;
	}
	return 0;
}

static inline int ly_encode(const u8 *payload, unsigned int count, u8 seed, u8 *wire)
{
	unsigned int i, length = 3;
	u8 sum = 0;
	int ret;

	if (!count || count > LY_FRAME_MAX - 6 || seed > 127)
		return -EINVAL;
	wire[0] = 0x7e;
	wire[1] = 0x7e;
	wire[2] = 0xff;
	ret = ly_put_escaped(seed, wire, &length);
	if (ret)
		return ret;
	for (i = 0; i < count; i++) {
		ret = ly_put_escaped(payload[i] ^ ly_dictionary[(seed + i) % 64],
				     wire, &length);
		if (ret)
			return ret;
	}
	for (i = 3; i < length; i++)
		sum += wire[i];
	ret = ly_put_escaped(sum, wire, &length);
	if (ret)
		return ret;
	wire[length++] = 0x7e;
	return length;
}

/* Reject an entire malformed input report before emitting any input events. */
static inline bool ly_valid_keyboard(const u8 *payload, unsigned int length)
{
	return length == 10 && payload[0] == 0x11 && payload[1] == 8;
}

static inline bool ly_valid_consumer(const u8 *payload, unsigned int length)
{
	return length == 6 && payload[0] == 0x12 && payload[1] == 4;
}

static inline bool ly_valid_touch(const u8 *payload, unsigned int length)
{
	unsigned int contacts, i, slot, seen = 0, x, y;
	const u8 *p;

	if (length < 3 || payload[0] != 0x13 || !payload[1] ||
	    (payload[1] - 1) % 5)
		return false;
	contacts = (payload[1] - 1) / 5;
	if (contacts > LY_CONTACTS || length != 3 + contacts * 5)
		return false;
	for (i = 0; i < contacts; i++) {
		p = payload + 3 + i * 5;
		slot = p[0] >> 4;
		x = p[1] | (p[2] << 8);
		y = p[3] | (p[4] << 8);
		if (slot >= LY_CONTACTS || (seen & (1U << slot)) ||
		    x > LY_TOUCH_X_MAX || y > LY_TOUCH_Y_MAX)
			return false;
		seen |= 1U << slot;
	}
	return true;
}

#endif
