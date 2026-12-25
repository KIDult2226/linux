/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TB522FU_AW_REQUEST_H
#define TB522FU_AW_REQUEST_H

#include <linux/unaligned.h>
#include "q6apm.h"

#define PAYLOAD (GPR_HDR_SIZE + APM_CMD_HDR_SIZE)

/* Both stock APM opens carry the same 52 bytes: the TX port feeds the RX
 * port with the IV intent and a mandatory link property. Only IIDs change. */
static const struct {
	struct apm_module_param_data header;
	u32 words[13];
	u32 padding;
} imcl = {
	.header = { APM_MODULE_INSTANCE_ID, 0x08001061, 52, 0 },
	.words = { 1, AW_TX_IID, 0x80000000, AW_RX_IID, 0x80000000, 2,
		   0x08001062, 8, 1, 0x08001231, 0x0800136f, 4, 1 },
};

static struct gpr_pkt *param(u32 opcode, u32 iid, u32 pid, const void *data, size_t len)
{
	struct apm_module_param_data *p;
	struct gpr_pkt *pkt = audioreach_alloc_apm_cmd_pkt(sizeof(*p) + ALIGN(len, 8), opcode, 0);

	if (IS_ERR(pkt))
		return pkt;
	p = (void *)pkt + PAYLOAD;
	p->module_instance_id = iid;
	p->param_id = pid;
	p->param_size = len;
	if (data)
		memcpy(p + 1, data, len);
	return pkt;
}

struct transaction {
	struct completion done;
	gpr_port_t *port;
	u32 token, opcode, iid, pid, status;
	u32 length, words[18]; /* 40-byte PAL extended header + 32-byte ST */
	int rc;
};

static int reply(const struct gpr_resp_pkt *rsp, void *priv, int op)
{
	struct transaction *x = priv;
	const struct apm_module_param_data *p;
	const u8 *buf = rsp->payload;
	int n = rsp->payload_size;

	if (!rsp->hdr.token || rsp->hdr.src_port != APM_MODULE_INSTANCE_ID ||
	    cmpxchg(&x->token, rsp->hdr.token, 0) != rsp->hdr.token)
		return 0;
	x->rc = -EBADMSG;
	if (!buf || n < 4)
		goto done;
	if (x->opcode == APM_CMD_SHARED_MEM_MAP_REGIONS &&
	    rsp->hdr.opcode == APM_CMD_RSP_SHARED_MEM_MAP_REGIONS) {
		x->words[0] = get_unaligned_le32(buf);
		if (n == sizeof(u32) && x->words[0])
			x->rc = 0;
		goto done;
	}
	if (rsp->hdr.opcode == GPR_BASIC_RSP_RESULT) {
		if (n != 8 || get_unaligned_le32(buf) != x->opcode)
			goto done;
		x->status = get_unaligned_le32(buf + 4);
		if (x->status)
			x->rc = -EREMOTEIO;
		else if (x->opcode != APM_CMD_GET_CFG && x->opcode != APM_CMD_SHARED_MEM_MAP_REGIONS)
			x->rc = 0;
		goto done;
	}
	if (x->opcode != APM_CMD_GET_CFG || rsp->hdr.opcode != APM_CMD_RSP_GET_CFG)
		goto done;
	x->status = get_unaligned_le32(buf);
	if (x->status) {
		x->rc = -EREMOTEIO;
		goto done;
	}
	if (n < 4 + (int)sizeof(*p))
		goto done;
	p = (const void *)(buf + 4);
	if (p->module_instance_id != x->iid || p->param_id != x->pid)
		goto done;
	if (p->error_code) {
		x->status = p->error_code;
		x->rc = -EREMOTEIO;
		goto done;
	}
	if (p->param_size > sizeof(x->words) || n < 4 + sizeof(*p) + p->param_size)
		goto done;
	x->length = p->param_size;
	memcpy(x->words, p + 1, x->length);
	x->rc = 0;
done:
	complete(&x->done);
	return 0;
}

/* Each request owns its reply record through gpr_free_port(), which drains
 * live callbacks in the pinned APR build. A delayed reply cannot satisfy CLOSE. */
static int request(struct q6apm *apm, struct gpr_pkt *packet, const char *stage,
		   struct transaction *result)
{
	struct gpr_pkt *pkt __free(kfree) = packet;
	struct transaction x = {};
	const struct apm_module_param_data *p;
	int rc;

	if (IS_ERR(pkt))
		return PTR_ERR(pkt);
	init_completion(&x.done);
	x.port = gpr_alloc_port(apm->gdev, apm->dev, reply, &x);
	if (IS_ERR(x.port))
		return PTR_ERR(x.port);
	if (pkt->hdr.pkt_size >= PAYLOAD + sizeof(*p)) {
		p = (const void *)pkt + PAYLOAD;
		x.iid = p->module_instance_id;
		x.pid = p->param_id;
	}
	x.opcode = pkt->hdr.opcode;
	x.token = atomic_inc_return(&apm->oob_seq);
	pkt->hdr.src_port = x.port->id;
	pkt->hdr.token = x.token;
	rc = gpr_send_port_pkt(x.port, pkt);
	if (rc >= 0) {
		if (!wait_for_completion_timeout(&x.done, 2 * HZ))
			rc = -ETIMEDOUT;
		else
			rc = x.rc;
	}
	gpr_free_port(x.port);
	if (!rc && x.opcode == APM_CMD_GET_CFG && !result && x.length != sizeof(u32))
		rc = -EBADMSG;
	if (!rc && result) {
		result->length = x.length;
		memcpy(result->words, x.words, sizeof(x.words));
	}
	aw_trace("%s op=%#x iid=%#x pid=%#x status=%u bytes=%u value=%#x rc=%d\n",
		stage, x.opcode, x.iid, x.pid, x.status, x.length, x.words[0], rc);
	return rc;
}

static int exchange(struct q6apm *apm, struct gpr_pkt *packet, const char *stage)
{
	return request(apm, packet, stage, NULL);
}

static u32 checksum(const u32 *frame, u32 bytes)
{
	const u8 *data = (const u8 *)frame;
	u32 i, sum = 0;

	for (i = 4; i < bytes; i++)
		sum += data[i];
	return sum;
}

/* PAL 0x3989d0: select with command-only framing, then GET. Never send
 * an inner WRITE. Extended replies include a checksum and a channel. */
static int read_aw(struct q6apm *apm, u32 ch, u32 inner, u32 *data, u32 len)
{
	static const u32 outer[] = { 0x10013d2a, 0x10013d2b, 0x10013d37 };
	const u32 pid = outer[ch / 2];
	const bool ext = ch >= 4;
	u32 legacy[6] = { 1, inner, 1 };
	u32 header[10] = { 0, 0x10000000, 0, inner, ch, 1, len };
	const u32 total = len + (ext ? sizeof(header) : 0);
	struct transaction response = {};
	const u32 *w = response.words;
	int rc;

	header[0] = checksum(header, sizeof(header));
	rc = exchange(apm, param(APM_CMD_SET_CFG, AW_RX_IID, pid,
				 ext ? header : legacy, ext ? sizeof(header) : sizeof(legacy)),
		      "select-read");
	if (!rc)
		rc = request(apm, param(APM_CMD_GET_CFG, AW_RX_IID, pid,
					NULL, ALIGN(total, 8)), "read", &response);
	if (rc)
		return rc;
	if (response.length != total && response.length != ALIGN(total, 8))
		return -EBADMSG;
	if (ext && (w[0] != checksum(w, total) || w[1] != header[1] || w[2] != 2 ||
		    w[3] != inner || w[4] != ch || w[5] != 1 || w[6] != len))
		return -EBADMSG;
	memcpy(data, w + (ext ? ARRAY_SIZE(header) : 0), len);
	return 0;
}

/* PAL 0x3985d8 / 0x397448: VMAX write framing. Legacy ch0..3 uses the
 * 24-byte aw_dsp_msg_t header + raw u32; ch4..5 uses the 40-byte extended
 * header with checksum over bytes [4, 44) + raw u32. */
static int write_aw(struct q6apm *apm, u32 ch, u32 inner, u32 value)
{
	static const u32 outer[] = { 0x10013d2a, 0x10013d2b, 0x10013d37 };
	const u32 pid = outer[ch / 2];
	const bool ext = ch >= 4;
	u32 frame[11] = {};
	u32 len;

	if (ext) {
		frame[1] = 0x10000000;
		frame[2] = 1;		/* WRITE_DATA */
		frame[3] = inner;
		frame[4] = ch;
		frame[5] = 1;
		frame[6] = sizeof(value);
		frame[10] = value;
		frame[0] = checksum(frame, sizeof(frame));
		len = sizeof(frame);
	} else {
		frame[0] = 0;		/* aw_dsp_msg_t.type */
		frame[1] = inner;
		frame[2] = 1;		/* version */
		frame[6] = value;
		len = 7 * sizeof(u32);
	}
	return exchange(apm, param(APM_CMD_SET_CFG, AW_RX_IID, pid, frame, len),
			ext ? "write-vmax-ext" : "write-vmax");
}

#endif
