# SPDX-License-Identifier: BSD-3-Clause
# TB522FU stock LL companion splitter (0x07001011 @ 0x418e).
# ACDB b0000002/0x418e config:
#   0x0800103c 60 B: 07000000 03000000 00000000 05000000 00000000 07000000 00000000 09000000 00000000 0b000000 00000000 0d000000 00000000 0f000000 00000000
#   0x080014fc 12 B: 01000000 0b000000 02000000
include(`util/util.m4') dnl

define(`AR_MODULE_SPLITTER',
`SectionVendorTuples."NAME_PREFIX.splitter$1_tuples" {'
`        tokens "audioreach_tokens"'
`        tuples."word.u32_data" {'
`                AR_TKN_U32_MODULE_INSTANCE_ID STR($4)'
`                AR_TKN_U32_MODULE_ID "0x07001011"'
`                AR_TKN_U32_MODULE_MAX_IP_PORTS STR($5)'
`                AR_TKN_U32_MODULE_MAX_OP_PORTS STR($6)'
`                AR_TKN_U32_MODULE_SRC_OP_PORT_ID STR($7)'
`                AR_TKN_U32_MODULE_DST_IN_PORT_ID STR($8)'
`                AR_TKN_U32_MODULE_SRC_INSTANCE_ID STR($4)'
`                AR_TKN_U32_MODULE_DST_INSTANCE_ID STR($9)'
`        }'
`}'
`SectionData."NAME_PREFIX.splitter$1_data" {'
`        tuples "NAME_PREFIX.splitter$1_tuples"'
`}'
`SectionData."NAME_PREFIX.splitter$1_cfg" {'
`        words "0x00000080, 0x01001006, 0x00000000, 0x00000000,'
`               0x0000418e, 0x0800103c, 0x0000003c, 0x00000000,'
`               0x00000007, 0x00000003, 0x00000000, 0x00000005,'
`               0x00000000, 0x00000007, 0x00000000, 0x00000009,'
`               0x00000000, 0x0000000b, 0x00000000, 0x0000000d,'
`               0x00000000, 0x0000000f, 0x00000000, 0x00000000,'
`               0x0000418e, 0x080014fc, 0x0000000c, 0x00000000,'
`               0x00000001, 0x0000000b, 0x00000002, 0x00000000"'
`}'
`SectionWidget."NAME_PREFIX.splitter$1" {'
`        index STR($1)'
`        type "src"'
`        no_pm "true"'
`        subseq "10"'
`        data ['
`                "NAME_PREFIX.sub_graph$2_data"'
`                "NAME_PREFIX.container$3_data"'
`                "NAME_PREFIX.splitter$1_data"'
`                "NAME_PREFIX.splitter$1_cfg"'
`        ]'
`}') dnl
