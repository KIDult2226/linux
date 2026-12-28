# SPDX-License-Identifier: BSD-3-Clause
# TB522FU stock LL companion protection limiter (SAL 0x07001010 @ 0x4012).
# Raw config follows the stock ACDB b0000002/0x4012 payloads:
#   0x08001016=ffffffff, 0x0800101e=01000000, 0x08001047=01002100 (raw LE -> 0x00210001),
#   0x08001050=36 B (6de7fb0700010000b87e0000210000008195430b1f85eb01 008000000080000000000008).
include(`util/util.m4') dnl

define(`AR_MODULE_SAL',
`SectionVendorTuples."NAME_PREFIX.sal$1_tuples" {'
`        tokens "audioreach_tokens"'
`        tuples."word.u32_data" {'
`                AR_TKN_U32_MODULE_INSTANCE_ID STR($4)'
`                AR_TKN_U32_MODULE_ID "0x07001010"'
`                AR_TKN_U32_MODULE_MAX_IP_PORTS STR($5)'
`                AR_TKN_U32_MODULE_MAX_OP_PORTS STR($6)'
`                AR_TKN_U32_MODULE_SRC_OP_PORT_ID STR($7)'
`                AR_TKN_U32_MODULE_DST_IN_PORT_ID STR($8)'
`                AR_TKN_U32_MODULE_SRC_INSTANCE_ID STR($4)'
`                AR_TKN_U32_MODULE_DST_INSTANCE_ID STR($9)'
`        }'
`}'
`SectionData."NAME_PREFIX.sal$1_data" {'
`        tuples "NAME_PREFIX.sal$1_tuples"'
`}'
`SectionData."NAME_PREFIX.sal$1_cfg" {'
`        words "0x00000090, 0x01001006, 0x00000000, 0x00000000,'
`               0x00004012, 0x08001016, 0x00000004, 0x00000000, 0xffffffff, 0x00000000,'
`               0x00004012, 0x0800101e, 0x00000004, 0x00000000, 0x00000001, 0x00000000,'
`               0x00004012, 0x08001047, 0x00000004, 0x00000000, 0x00210001, 0x00000000,'
`               0x00004012, 0x08001050, 0x00000024, 0x00000000,'
`               0x07fbe76d, 0x00000100, 0x00007eb8, 0x00000021,'
`               0x0b439581, 0x01eb851f, 0x00008000, 0x00008000, 0x08000000, 0x00000000"'
`}'
`SectionWidget."NAME_PREFIX.sal$1" {'
`        index STR($1)'
`        type "src"'
`        no_pm "true"'
`        subseq "10"'
`        data ['
`                "NAME_PREFIX.sub_graph$2_data"'
`                "NAME_PREFIX.container$3_data"'
`                "NAME_PREFIX.sal$1_data"'
`                "NAME_PREFIX.sal$1_cfg"'
`        ]'
`}') dnl
