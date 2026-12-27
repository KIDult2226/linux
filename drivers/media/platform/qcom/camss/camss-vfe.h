/* SPDX-License-Identifier: GPL-2.0 */
/*
 * camss-vfe.h
 *
 * Qualcomm MSM Camera Subsystem - VFE (Video Front End) Module
 *
 * Copyright (c) 2013-2015, The Linux Foundation. All rights reserved.
 * Copyright (C) 2015-2018 Linaro Ltd.
 */
#ifndef QC_MSM_CAMSS_VFE_H
#define QC_MSM_CAMSS_VFE_H

#include <linux/clk.h>
#include <linux/mutex.h>
#include <linux/spinlock_types.h>
#include <media/media-entity.h>
#include <media/v4l2-device.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-subdev.h>

#include "camss-video.h"
#include "camss-vfe-gen1.h"

#define MSM_VFE_PAD_SINK 0
#define MSM_VFE_PAD_SRC 1
#define MSM_VFE_PADS_NUM 2

#define MSM_VFE_IMAGE_MASTERS_NUM 7
#define MSM_VFE_COMPOSITE_IRQ_NUM 4

/* VFE halt timeout */
#define VFE_HALT_TIMEOUT_MS 100
/* Frame drop value. VAL + UPDATES - 1 should not exceed 31 */
#define VFE_FRAME_DROP_VAL 30

#define vfe_line_array(ptr_line)	\
	((const struct vfe_line (*)[]) &(ptr_line)[-(ptr_line)->id])

#define to_vfe(ptr_line)	\
	container_of(vfe_line_array(ptr_line), struct vfe_device, line)

enum vfe_output_state {
	VFE_OUTPUT_OFF,
	VFE_OUTPUT_RESERVED,
	VFE_OUTPUT_SINGLE,
	VFE_OUTPUT_CONTINUOUS,
	VFE_OUTPUT_IDLE,
	VFE_OUTPUT_STOPPING,
	VFE_OUTPUT_ON,
};

enum vfe_line_id {
	VFE_LINE_NONE = -1,
	VFE_LINE_RDI0 = 0,
	VFE_LINE_RDI1 = 1,
	VFE_LINE_RDI2 = 2,
	VFE_LINE_PIX = 3,
	VFE_LINE_NUM_MAX = 4
};

struct vfe_output {
	u8 wm_num;
	u8 wm_idx[3];

	struct camss_buffer *buf[2];
	struct camss_buffer *last_buffer;
	struct list_head pending_bufs;

	unsigned int drop_update_idx;

	union {
		struct {
			int active_buf;
			int wait_sof;
		} gen1;
		struct {
			int active_num;
		} gen2;
	};
	enum vfe_output_state state;
	unsigned int sequence;

	int wait_reg_update;
	struct completion sof;
	struct completion reg_update;
};

struct vfe_line {
	enum vfe_line_id id;
	struct v4l2_subdev subdev;
	struct v4l2_ctrl_handler ctrls;
	struct media_pad pads[MSM_VFE_PADS_NUM];
	struct v4l2_mbus_framefmt fmt[MSM_VFE_PADS_NUM];
	struct v4l2_rect compose;
	struct v4l2_rect crop;
	struct camss_video video_out;
	struct vfe_output output;
	const struct camss_format_info *formats;
	unsigned int nformats;
};

struct vfe_device;

#define VFE980_FD_MIN_WIDTH 64
#define VFE980_FD_MIN_HEIGHT 48
#define VFE980_FD_CC131_WORDS 10
#define VFE980_FD_WB141_WORDS 3
#define VFE980_FD_WB141_GAIN_UNITY 0x0400
#define VFE980_FD_WB141_GAIN_MAX 0x7fff
#define VFE980_FD_BLS_GAIN_GROUPS 3
#define VFE980_FD_BLS_GAIN_CHANNELS 4
#define VFE980_FD_GLUT_ENTRIES 64
#define VFE980_FD_CST120_WORDS 18
#define VFE980_FD_LSC_MESH_W 17
#define VFE980_FD_LSC_MESH_H 13
#define VFE980_FD_LSC_MESH_NODES (VFE980_FD_LSC_MESH_W * VFE980_FD_LSC_MESH_H)
#define VFE980_FD_LSC_CHANNELS 4
#define VFE980_FD_LSC_GAIN_UNITY 0x0400
#define VFE980_FD_LSC_GAIN_MAX 0x3fff
#define VFE980_FD_AE_BG_GRID_W 16
#define VFE980_FD_AE_BG_GRID_H 16
#define VFE980_FD_AE_BG_CELLS (VFE980_FD_AE_BG_GRID_W * VFE980_FD_AE_BG_GRID_H)
#define VFE980_FD_AE_BG_CELL_WORDS 20
#define VFE980_FD_AE_BG_WORDS (VFE980_FD_AE_BG_CELLS * VFE980_FD_AE_BG_CELL_WORDS)
#define VFE980_FD_AE_BG_BUF_SIZE (VFE980_FD_AE_BG_WORDS * sizeof(u32))
#define VFE980_FD_AE_BG64_GRID_W 64
#define VFE980_FD_AE_BG64_GRID_H 48
#define VFE980_FD_AE_BG64_CELLS (VFE980_FD_AE_BG64_GRID_W * VFE980_FD_AE_BG64_GRID_H)
#define VFE980_FD_AE_BG64_WORDS (VFE980_FD_AE_BG64_CELLS * VFE980_FD_AE_BG_CELL_WORDS)
#define VFE980_FD_AE_BG64_BUF_SIZE (VFE980_FD_AE_BG64_WORDS * sizeof(u32))
/* Backing DMA allocation covers both 16x16 and 64x48 modes. */
#define VFE980_FD_AE_BG_DMA_ALLOC_SIZE VFE980_FD_AE_BG64_BUF_SIZE
/* 4 rows of 64 cells = 256 cells per page -> 12 pages; dims {256, 20}. */
#define VFE980_FD_AE_BG64_PAGE_CELLS 256
#define VFE980_FD_AE_BG64_PAGES (VFE980_FD_AE_BG64_CELLS / VFE980_FD_AE_BG64_PAGE_CELLS)
#define VFE980_FD_CAF_GRID_W 4
#define VFE980_FD_CAF_GRID_H 3
#define VFE980_FD_CAF_CELLS (VFE980_FD_CAF_GRID_W * VFE980_FD_CAF_GRID_H)
#define VFE980_FD_CAF_CELL_WORDS 24
#define VFE980_FD_CAF_WORDS (VFE980_FD_CAF_CELLS * VFE980_FD_CAF_CELL_WORDS)
#define VFE980_FD_CAF_BUF_SIZE (VFE980_FD_CAF_WORDS * sizeof(u32))
#define VFE980_FD_CAF_DMA_SIZE		0x12000

#define VFE980_FD_DIRTY_CC131		BIT(0)
#define VFE980_FD_DIRTY_GLUT_LUT	BIT(1)
#define VFE980_FD_DIRTY_GLUT_EN		BIT(2)
#define VFE980_FD_DIRTY_CST120		BIT(3)
#define VFE980_FD_DIRTY_LSC_MESH	BIT(4)
#define VFE980_FD_DIRTY_LSC_EN		BIT(5)
#define VFE980_FD_DIRTY_ABF		BIT(6)
#define VFE980_FD_DIRTY_WB141		BIT(7)
#define VFE980_FD_DIRTY_BLS_GAIN	BIT(8)
#define VFE980_FD_DIRTY_PDPC		BIT(9)
#define VFE980_FD_DIRTY_AE_BG_GRID	BIT(10)
#define VFE980_FD_ABF_LUT_WORDS		64
#define VFE980_FD_ABF_D870_WORDS	12
#define VFE980_FD_ABF_D900_WORDS	10
#define VFE980_FD_ABF_D928_WORDS	16
#define VFE980_FD_ABF_CFG_WORDS		(1 + VFE980_FD_ABF_D870_WORDS + \
					 VFE980_FD_ABF_D900_WORDS + \
					 VFE980_FD_ABF_D928_WORDS + \
					 VFE980_FD_ABF_LUT_WORDS)
#define VFE980_FD_DIRTY_ALL		(VFE980_FD_DIRTY_CC131 | \
					 VFE980_FD_DIRTY_GLUT_LUT | \
					 VFE980_FD_DIRTY_GLUT_EN | \
					 VFE980_FD_DIRTY_CST120 | \
					 VFE980_FD_DIRTY_LSC_MESH | \
					 VFE980_FD_DIRTY_LSC_EN | \
					 VFE980_FD_DIRTY_ABF | \
					 VFE980_FD_DIRTY_WB141 | \
					 VFE980_FD_DIRTY_BLS_GAIN | \
					 VFE980_FD_DIRTY_PDPC | \
					 VFE980_FD_DIRTY_AE_BG_GRID)

struct vfe980_fd_iq {
	spinlock_t lock;
	u32 dirty;
	bool glut_enable;
	bool lsc_enable;
	bool swap_rb;
	u8 glut_bank;
	u8 lsc_bank;
	u8 abf_bank;
	u32 abf_strength;
	u32 lsc_module_cfg;
	u32 wb141[VFE980_FD_WB141_WORDS];
	u16 bls_gain[VFE980_FD_BLS_GAIN_GROUPS][VFE980_FD_BLS_GAIN_CHANNELS];
	bool abf_lut_custom;
	u32 abf_cfg[VFE980_FD_ABF_CFG_WORDS];
	u32 pdpc_cfg;
	u32 cc131[VFE980_FD_CC131_WORDS];
	u32 glut[3][VFE980_FD_GLUT_ENTRIES];
	u32 cst120[VFE980_FD_CST120_WORDS];
	u16 lsc_mesh[VFE980_FD_LSC_CHANNELS][VFE980_FD_LSC_MESH_NODES];
	u32 ae_bg_grid;
	u32 ae_bg_frame_bytes;
	u32 ae_bg_in_w, ae_bg_in_h;
	u32 ae_bg64_page;
	struct mutex ae_bg64_lock;
	bool ae_bg64_frozen;
	u32 *ae_bg64_snapshot;
	u32 caf_seq;
	u32 *ae_bg_cpu;
	dma_addr_t ae_bg_dma;
	u32 *ae_bg_snapshot;
	u32 *caf_cpu;
	dma_addr_t caf_dma;
	u32 *caf_snapshot;
};

struct vfe_hw_ops {
	void (*addr_update)(struct vfe_device *vfe, enum vfe_line_id line_id);
	void (*addr_update_clear)(struct vfe_device *vfe,
				  enum vfe_line_id line_id);
	void (*enable_irq)(struct vfe_device *vfe);
	void (*global_reset)(struct vfe_device *vfe);
	u32 (*hw_version)(struct vfe_device *vfe);
	irqreturn_t (*isr)(int irq, void *dev);
	void (*isr_read)(struct vfe_device *vfe, u32 *value0, u32 *value1);
	void (*pm_domain_off)(struct vfe_device *vfe);
	int (*pm_domain_on)(struct vfe_device *vfe);
	void (*reg_update)(struct vfe_device *vfe, enum vfe_line_id line_id);
	void (*reg_update_clear)(struct vfe_device *vfe,
				 enum vfe_line_id line_id);
	void (*subdev_init)(struct device *dev, struct vfe_device *vfe);
	int (*vfe_disable)(struct vfe_line *line);
	int (*vfe_enable)(struct vfe_line *line);
	int (*vfe_halt)(struct vfe_device *vfe);
	void (*violation_read)(struct vfe_device *vfe);
	void (*vfe_wm_start)(struct vfe_device *vfe, u8 wm,
			     struct vfe_line *line);
	void (*vfe_wm_stop)(struct vfe_device *vfe, u8 wm);
	void (*vfe_buf_done)(struct vfe_device *vfe, int port_id);
	void (*vfe_wm_update)(struct vfe_device *vfe, u8 wm, u32 addr,
			      struct vfe_line *line);
};

struct vfe_isr_ops {
	void (*reset_ack)(struct vfe_device *vfe);
	void (*halt_ack)(struct vfe_device *vfe);
	void (*reg_update)(struct vfe_device *vfe, enum vfe_line_id line_id);
	void (*sof)(struct vfe_device *vfe, enum vfe_line_id line_id);
	void (*comp_done)(struct vfe_device *vfe, u8 comp);
	void (*wm_done)(struct vfe_device *vfe, u8 wm);
};

struct vfe_subdev_resources {
	bool is_lite;
	u8 line_num;
	bool has_pd;
	char *pd_name;
	bool has_vbif;
	char *vbif_name;
	const struct vfe_hw_ops *hw_ops;
	const struct camss_formats *formats_rdi;
	const struct camss_formats *formats_pix;
};

struct vfe_device {
	struct camss *camss;
	u8 id;
	u8 line_num;
	struct clk_bulk_data fd_clocks[3];
	void __iomem *base;
	void __iomem *vbif_base;
	u32 irq;
	char irq_name[30];
	struct camss_clock *clock;
	int nclocks;
	struct completion reset_complete;
	struct completion halt_complete;
	struct mutex power_lock;
	int power_count;
	struct mutex stream_lock;
	int stream_count;
	spinlock_t output_lock;
	enum vfe_line_id wm_output_map[MSM_VFE_IMAGE_MASTERS_NUM];
	struct vfe_line line[VFE_LINE_NUM_MAX];
	u32 reg_update;
	u8 was_streaming;
	const struct vfe_subdev_resources *res;
	const struct vfe_hw_ops_gen1 *ops_gen1;
	struct vfe_isr_ops isr_ops;
	struct camss_video_ops video_ops;
	struct device *genpd;
	struct device_link *genpd_link;
	struct vfe980_fd_iq fd_iq;
};

struct camss_subdev_resources;

int msm_vfe_subdev_init(struct camss *camss, struct vfe_device *vfe,
			const struct camss_subdev_resources *res, u8 id);

void msm_vfe_genpd_cleanup(struct vfe_device *vfe);

int msm_vfe_register_entities(struct vfe_device *vfe,
			      struct v4l2_device *v4l2_dev);

void msm_vfe_unregister_entities(struct vfe_device *vfe);

/*
 * vfe_buf_add_pending - Add output buffer to list of pending
 * @output: VFE output
 * @buffer: Video buffer
 */
void vfe_buf_add_pending(struct vfe_output *output, struct camss_buffer *buffer);

struct camss_buffer *vfe_buf_get_pending(struct vfe_output *output);

int vfe_flush_buffers(struct camss_video *vid, enum vb2_buffer_state state);

/*
 * vfe_isr_comp_done - Process composite image done interrupt
 * @vfe: VFE Device
 * @comp: Composite image id
 */
void vfe_isr_comp_done(struct vfe_device *vfe, u8 comp);

void vfe_isr_reset_ack(struct vfe_device *vfe);
int vfe_put_output(struct vfe_line *line);
int vfe_release_wm(struct vfe_device *vfe, u8 wm);
int vfe_reserve_wm(struct vfe_device *vfe, enum vfe_line_id line_id);

/*
 * vfe_reset - Trigger reset on VFE module and wait to complete
 * @vfe: VFE device
 *
 * Return 0 on success or a negative error code otherwise
 */
int vfe_reset(struct vfe_device *vfe);

/*
 * vfe_disable - Disable streaming on VFE line
 * @line: VFE line
 *
 * Return 0 on success or a negative error code otherwise
 */
int vfe_disable(struct vfe_line *line);

/*
 * vfe_pm_domain_off - Disable power domains specific to this VFE.
 * @vfe: VFE Device
 */
void vfe_pm_domain_off(struct vfe_device *vfe);

/*
 * vfe_pm_domain_on - Enable power domains specific to this VFE.
 * @vfe: VFE Device
 */
int vfe_pm_domain_on(struct vfe_device *vfe);

extern const struct camss_formats vfe_formats_rdi_8x16;
extern const struct camss_formats vfe_formats_pix_8x16;
extern const struct camss_formats vfe_formats_rdi_8x96;
extern const struct camss_formats vfe_formats_pix_8x96;
extern const struct camss_formats vfe_formats_rdi_845;
extern const struct camss_formats vfe_formats_pix_845;

extern const struct vfe_hw_ops vfe_ops_4_1;
extern const struct vfe_hw_ops vfe_ops_4_7;
extern const struct vfe_hw_ops vfe_ops_4_8;
extern const struct vfe_hw_ops vfe_ops_170;
extern const struct vfe_hw_ops vfe_ops_340;
extern const struct vfe_hw_ops vfe_ops_480;
extern const struct vfe_hw_ops vfe_ops_680;
extern const struct vfe_hw_ops vfe_ops_980;
extern const struct vfe_hw_ops vfe_ops_gen3;
extern const struct vfe_hw_ops vfe_ops_gen4;
void vfe980_fd_iq_init(struct vfe_device *vfe);
void vfe980_program_fd(struct vfe_device *vfe, u32 sink_code,
		       unsigned int in_width, unsigned int in_height,
		       unsigned int out_width, unsigned int out_height);
bool vfe980_fd_apply_pending_iq(struct vfe_device *vfe);
int vfe980_fd_init_ctrls(struct vfe_line *line);
void vfe980_fd_free_ctrls(struct vfe_line *line);

int vfe_get(struct vfe_device *vfe);
void vfe_put(struct vfe_device *vfe);

/*
 * vfe_is_lite - Return if VFE is VFE lite.
 * @vfe: VFE Device
 *
 * Some VFE lites have a different register layout.
 *
 * Return whether VFE is VFE lite
 */
bool vfe_is_lite(struct vfe_device *vfe);

/*
 * vfe_hw_version - Process write master done interrupt
 * @vfe: VFE Device
 *
 * Return vfe hw version
 */
u32 vfe_hw_version(struct vfe_device *vfe);
/*
 * vfe_enable - Enable streaming on VFE line
 * @line: VFE line
 *
 * Return 0 on success or a negative error code otherwise
 */
int vfe_enable_v2(struct vfe_line *line);

/*
 * vfe_buf_done - Process write master done interrupt
 * @vfe: VFE Device
 * @wm: Write master id
 */
void vfe_buf_done(struct vfe_device *vfe, int wm);

/*
 * vfe_get_output_v2 - Get vfe output line
 * line: VFE line
 *
 * Return 0 on success or a negative error code otherwise
 */
int vfe_get_output_v2(struct vfe_line *line);

/*
 * vfe_enable_output_v2 - Enable vfe output line
 * line: VFE line
 *
 * Return 0 on success or a negative error code otherwise
 */
int vfe_enable_output_v2(struct vfe_line *line);

/*
 * vfe_queue_buffer_v2 - Add empty buffer
 * @vid: Video device structure
 * @buf: Buffer to be enqueued
 *
 * Add an empty buffer - depending on the current number of buffers it will be
 * put in pending buffer queue or directly given to the hardware to be filled.
 *
 * Return 0 on success or a negative error code otherwise
 */
int vfe_queue_buffer_v2(struct camss_video *vid,
			struct camss_buffer *buf);

#endif /* QC_MSM_CAMSS_VFE_H */
