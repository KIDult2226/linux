/* SPDX-License-Identifier: GPL-2.0-only */
/* Device-private artifacts. No writes to persist or calibration mode. */
#include "aw_pair.h"
.section .rodata,"a"
.balign 8
.global aw_bank_packet
aw_bank_packet:
.long AW_RX_IID, 0x10013d12, AW_BANK_BYTES, 0
.incbin "sp-bank.bin"
.if (. - aw_bank_packet) != AW_BANK_PACKET_BYTES
.error "wrong Awinic calibration bank size"
.endif
.balign 8
.global aw_factory_re
aw_factory_re:
.incbin "sp-re.bin"
.if (. - aw_factory_re) != 48
.error "missing six-channel factory calibration"
.endif
.section .note.GNU-stack,"",%progbits
