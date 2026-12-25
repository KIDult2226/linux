/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TB522FU_AW_PAIR_H
#define TB522FU_AW_PAIR_H

/* This build pairs graph 40 with the original speaker and VI modules. */
#define AW_GRAPH 40
#define AW_RX_IID 0x49fb
#define AW_TX_IID 0x49fa
#define AW_RX_MODULE 0x10013d01
#define AW_TX_MODULE 0x10013d00
#define MODULE_ID_IIR_MBDRC 0x07001017
#define MBDRC_CONFIG 0x08001028
#define MBDRC_XOVER 0x08001029
#define AW_BANK_BYTES 32712
#define AW_BANK_PACKET_BYTES (16 + AW_BANK_BYTES)

#ifndef __ASSEMBLY__
#include "q6apm.h"

extern const u8 aw_bank_packet[AW_BANK_PACKET_BYTES];
extern const u8 aw_factory_re[48];

size_t aw_control_size(void);
void aw_control_copy(void *dest);
bool tb522fu_mbdrc_enabled(void);
int aw_configure(struct q6apm *apm);
int aw_start(struct q6apm *apm, u32 mbdrc_iid);
#include "speaker.h"
int aw_snapshot(struct q6apm *apm, struct sp_lane *lanes, u32 mbdrc_iid,
		const u32 *vmax_offsets);
int aw_read_vmax(struct q6apm *apm, u32 ch, u32 *vmax);
int aw_write_vmax(struct q6apm *apm, u32 ch, u32 vmax);
#endif
#endif
