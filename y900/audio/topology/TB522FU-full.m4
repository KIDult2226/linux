# SPDX-License-Identifier: BSD-3-Clause
# Copyright, Linaro Ltd, 2023
# Graphs derived from the upstream SM8550-HDK AudioReach topology.
# Board microphone selection is provided by the codec routes and UCM.
include(`audioreach/audioreach.m4')
include(`audioreach/stream-subgraph.m4')
include(`audioreach/device-subgraph.m4')
include(`util/route.m4')
include(`util/mixer.m4')
include(`audioreach/tokens.m4')
include(`tb522fu/module_tdm.m4')
include(`tb522fu/module_mfc_cfg.m4')
include(`tb522fu/module_tdm_source.m4')
include(`audioreach/module_vol_ctrl.m4')
include(`audioreach/module_log.m4')
include(`tb522fu/module_sal.m4')
include(`tb522fu/module_splitter.m4')

# Stereo frontend, no DSP gain stage. Amplifier controls enforce the board cap.
STREAM_SG_PCM_ADD(tb522fu/subgraph-stream-playback.m4, FRONTEND_DAI_MULTIMEDIA1,
    `S16_LE', 48000, 48000, 2, 2,
    0x00004001, 0x00004001, 0x00006001, `110000')

# SKTune runs on FL/FR after 32-bit conversion, before the existing speaker
# slot fan-out. It is not the separate Awinic SP_RX protection module.
define(`NAME_PREFIX', `device40') dnl
AR_SUBGRAPH(1, SECONDARY_TDM_RX_0, 0x00004010,
	APM_SG_PERF_MODE_LOW_LATENCY, APM_SUB_GRAPH_DIRECTION_RX, APM_SUB_GRAPH_SID_AUDIO_PLAYBACK)
AR_CONTAINER(1, 0x00004010, APM_CONTAINER_TYPE_ID_GC, 16384,
	APM_CONT_GRAPH_POS_STREAM, APM_PROC_DOMAIN_ID_ADSP)
ifdef(`TB522FU_IIR_TRIAL', `
# MBDRC needs Q15 or Q27. Keep the original stereo Q31 converter for
# SKTune downstream, including in the matched bypass control.
include(`tb522fu/module_iir_mbdrc.m4')
AR_MODULE_LOG(1, 1, 1, 0x00006100, 1, 1, 1, 2, 0x000019ab, 1, 0, 0x00006105)
AR_MODULE_MFC_CFG(3, 1, 1, 0x00006105, 1, 1, 1, 2, 0x00004017)
SectionData."device40.mfc3_cfg" {
	words "0x0000002c, 0x01001006, 0x00000000, 0x00000000,
		0x00006105, 0x08001024, 0x0000000c, 0x00000000,
		0x0000bb80, 0x00020010, 0x00020001"
}
AR_MODULE_IIR_MBDRC(1, 1, 1, 0x00004017, 1, 1, 1, 2, 0x00006104)
', `
AR_MODULE_LOG(1, 1, 1, 0x00006100, 1, 1, 1, 2, 0x000019ab, 1, 0, 0x00006104)
')dnl
AR_MODULE_MFC_CFG(1, 1, 1, 0x00006104, 1, 1, 1, 2, 0x00006103)
SectionVendorTuples."device40.skt_tuples" {
	tokens "audioreach_tokens"
	tuples."word.u32_data" {
		AR_TKN_U32_MODULE_INSTANCE_ID "0x00006103"
		AR_TKN_U32_MODULE_ID "0x10013d02"
		AR_TKN_U32_MODULE_MAX_IP_PORTS "1"
		AR_TKN_U32_MODULE_MAX_OP_PORTS "1"
		AR_TKN_U32_MODULE_SRC_OP_PORT_ID "1"
		AR_TKN_U32_MODULE_DST_IN_PORT_ID "2"
		AR_TKN_U32_MODULE_SRC_INSTANCE_ID "0x00006103"
		AR_TKN_U32_MODULE_DST_INSTANCE_ID "0x00006101"
	}
}
SectionData."device40.skt_data" {
	tuples "device40.skt_tuples"
}
SectionData."device40.skt_cfg" {
	words "include(`skt-cal.m4')"
}
SectionWidget."device40.skt" {
	index "1"
	type "src"
	no_pm "true"
	subseq "10"
	data [
		"device40.sub_graph1_data"
		"device40.container1_data"
		"device40.skt_data"
		"device40.skt_cfg"
	]
}
# Stock LL volume control: instance 0x4057, master gain 1.0 (0x2000), before 8ch MFC.
AR_MODULE_VOL_CTRL(1, 1, 1, 0x00004057, 1, 1, 1, 2, 0x00006101)
AR_MODULE_MFC_CFG(2, 1, 1, 0x00006101, 1, 1, 1, 10, 0x00004012)
# Stock companion protection limiter (SAL 0x07001010 @ 0x4012), before SP_RX.
AR_MODULE_SAL(1, 1, 1, 0x00004012, 21, 1, 1, 2, 0x00004617)
# Stock companion chain: SAL 0x4012 -> logger 0x4617 -> SP_RX 0x49fb ->
# SPLITTER 0x418e -> logger 0x4007 -> TDM_RX.
AR_MODULE_LOG(2, 1, 1, 0x00004617, 1, 1, 1, 2, 0x00001586, 0x00004024, 0, 0x000049fb)
AR_MODULE_SPLITTER(1, 1, 1, 0x0000418e, 1, 8, 1, 2, 0x00004007)
AR_MODULE_LOG(3, 1, 1, 0x00004007, 1, 1, 1, 2, 0x00001586, 0x00000d00, 0, 0x000049f6)
SectionVendorTuples."device40.sp_rx_tuples" {
	tokens "audioreach_tokens"
	tuples."word.u32_data" {
		AR_TKN_U32_MODULE_INSTANCE_ID "0x000049fb"
		AR_TKN_U32_MODULE_ID "0x10013d01"
		AR_TKN_U32_MODULE_MAX_IP_PORTS "1"
		AR_TKN_U32_MODULE_MAX_OP_PORTS "1"
		AR_TKN_U32_MODULE_SRC_OP_PORT_ID "1"
		AR_TKN_U32_MODULE_DST_IN_PORT_ID "2"
		AR_TKN_U32_MODULE_SRC_INSTANCE_ID "0x000049fb"
		AR_TKN_U32_MODULE_DST_INSTANCE_ID "0x0000418e"
	}
}
SectionData."device40.sp_rx_data" {
	tuples "device40.sp_rx_tuples"
}
SectionWidget."device40.sp_rx" {
	index "1"
	type "src"
	no_pm "true"
	subseq "10"
	data [
		"device40.sub_graph1_data"
		"device40.container1_data"
		"device40.sp_rx_data"
	]
}
AR_MODULE_TDM_RX(1, 1, 1, 0x000049f6, LPAIF_INTF_TYPE_LPAIF, I2S_INTF_TYPE_SECONDARY,
	DATA_FORMAT_FIXED_POINT, 0xff, 8, 32, 2, 1, 1, 0, 0, 0, `Secondary TDM0')

# TB522FU stock ACDB MFC instance 0x4174 uses unity stereo duplication:
# left to even slots, right to odd slots (one 8x2 table in Q14).
# The last two slots have no amplifier on this six-speaker board.
# Normalize logical output labels to the kernel map while retaining the
# stock per-slot coefficients. The MFC applies
# a table only when its channel maps equal the stream's, otherwise it falls
# back to its built-in ITU-R BS.775 upmix, which leaves slots 2-7 silent.
# Input: FL FR (the stereo front end).  Output: the kernel's default
# eight-channel map, which the MFC output media format carries:
# FL FR LFE FC LS RS LB RB = 1 2 6 3 4 5 8 9.
# Words are little endian; two u16 fields share a word, low half first.
SectionData."device40.mfc1_cfg" {
	words "0x0000002c, 0x01001006, 0x00000000, 0x00000000,
		0x00006104, 0x08001024, 0x0000000c, 0x00000000,
		0x0000bb80, 0x00020020, 0x00020001"
}
# Header: 44-byte config, module-cfg type, two reserved words, instance
# 0x6104, PARAM_ID_MFC_OUTPUT_MEDIA_FORMAT 0x08001024: 48 kHz, 32-bit,
# 2 channels FL/FR.  There is no 0x0800101f channel-mixer table here; the
# stock 0x401d 8->2/6->2 downmix is not loaded for a 2ch input.

SectionData."device40.mfc2_cfg" {
	words "0x00000060, 0x01001006, 0x00000000, 0x00000000,
		0x00006101, 0x0800101f, 0x0000003c, 0x00000000,
		0x00000001, 0x00020008, 0x00020001, 0x00030006,
		0x00050004, 0x00090008, 0x00020001, 0x00004000,
		0x40000000, 0x00004000, 0x40000000, 0x00004000,
		0x40000000, 0x00004000, 0x40000000, 0x00000000"
}
# Header: blob size 96 including it, SND_SOC_AR_TPLG_MODULE_CFG_TYPE, two
# reserved words.  Parameter: instance 0x6101, id, size 60, error code.
# Payload: production normalized 8x2 Q14 table; output labels exactly match
# Linux q6dsp_map_channels(8): {1,2,6,3,4,5,8,9}; the stock 0x4174 label
# order differs and would silently fall back.

SectionGraph."Secondary TDM0 Hardware Graph" {
	index "1"
	lines [
		"device40.logger1, , Secondary TDM0 Audio Mixer"
ifdef(`TB522FU_IIR_TRIAL', `
		"device40.mfc3, , device40.logger1"
		"device40.mbdrc1, , device40.mfc3"
		"device40.mfc1, , device40.mbdrc1"
', `
		"device40.mfc1, , device40.logger1"
')dnl
		"device40.skt, , device40.mfc1"
		"device40.vol_ctrl1, , device40.skt"
		"device40.mfc2, , device40.vol_ctrl1"
		"device40.sal1, , device40.mfc2"
		"device40.logger2, , device40.sal1"
		"device40.sp_rx, , device40.logger2"
		"device40.splitter1, , device40.sp_rx"
		"device40.logger3, , device40.splitter1"
		"device40.tdm_rx1, , device40.logger3"
		"Secondary TDM0 Playback, , device40.tdm_rx1"
	]
}
STREAM_DEVICE_PLAYBACK_MIXER(SECONDARY_TDM_RX_0, ``Secondary TDM0'', ``MultiMedia1'')
STREAM_DEVICE_PLAYBACK_ROUTE(SECONDARY_TDM_RX_0, ``Secondary TDM0 Audio Mixer'', ``MultiMedia1, stream0.logger1'')

# WCD939x analog microphones. Use the upstream capture graphs and mainline
# TX DMA channel map; the board/UCM selects AMIC1 + AMIC3 through DEC0/1.
STREAM_SG_PCM_ADD(audioreach/subgraph-stream-capture.m4, FRONTEND_DAI_MULTIMEDIA3,
    `S16_LE', 48000, 48000, 2, 2,
    0x00004003, 0x00004003, 0x00006020, `110000')
DEVICE_SG_ADD(audioreach/subgraph-device-codec-dma-capture.m4,
    `TX_CODEC_DMA_TX_3', TX_CODEC_DMA_TX_3,
    `S16_LE', 48000, 48000, 2, 2,
    LPAIF_INTF_TYPE_RXTX, CODEC_INTF_IDX_TX3, 0, DATA_FORMAT_FIXED_POINT,
    0x00004009, 0x00004009, 0x00006090)
STREAM_DEVICE_CAPTURE_MIXER(FRONTEND_DAI_MULTIMEDIA3, ``TX_CODEC_DMA_TX_3'')
STREAM_DEVICE_CAPTURE_ROUTE(FRONTEND_DAI_MULTIMEDIA3, ``MultiMedia3 Mixer'',
    ``TX_CODEC_DMA_TX_3, device120.logger1'')

# The playback DAI owns both subgraphs. No PCM client is allowed to open
# a second instance of the VI source; the only sink is the SP_TX control link.
define(`NAME_PREFIX', `device41') dnl
AR_SUBGRAPH(1, SECONDARY_TDM_RX_0, 0x00004011,
	APM_SG_PERF_MODE_LOW_LATENCY, APM_SUB_GRAPH_DIRECTION_TX,
	APM_SUB_GRAPH_SID_AUDIO_RECORD)
AR_CONTAINER(1, 0x00004011, APM_CONTAINER_TYPE_ID_GC, 16384,
	APM_CONT_GRAPH_POS_GLOBAL_DEV, APM_PROC_DOMAIN_ID_ADSP)
AR_MODULE_TDM_SOURCE(1, 1, 1, 0x00006200, LPAIF_INTF_TYPE_LPAIF,
	I2S_INTF_TYPE_SECONDARY, DATA_FORMAT_FIXED_POINT, 0xff, 8, 32, 1, 1, 1, 0, 0, 0,
	0x000049fa, `Secondary TDM0')
SectionVendorTuples."device41.sp_tx_tuples" {
	tokens "audioreach_tokens"
	tuples."word.u32_data" {
		AR_TKN_U32_MODULE_INSTANCE_ID "0x000049fa"
		AR_TKN_U32_MODULE_ID "0x10013d00"
		AR_TKN_U32_MODULE_MAX_IP_PORTS "1"
		AR_TKN_U32_MODULE_MAX_OP_PORTS "1"
	}
}
SectionData."device41.sp_tx_data" {
	tuples "device41.sp_tx_tuples"
}
SectionWidget."device41.sp_tx" {
	index "1"
	type "src"
	no_pm "true"
	subseq "10"
	data [
		"device41.sub_graph1_data"
		"device41.container1_data"
		"device41.sp_tx_data"
	]
}
SectionGraph."Secondary TDM0 VI Graph" {
	index "1"
	lines [
		"device41.tdm_tx1, , Secondary TDM0 Capture"
		"device41.sp_tx, , device41.tdm_tx1"
	]
}

