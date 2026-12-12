// SPDX-License-Identifier: GPL-2.0+
/*
 * NVIDIA Tegra Video decoder driver
 *
 * Copyright (C) 2016-2022 Dmitry Osipenko <digetx@gmail.com>
 *
 */

#include <linux/iopoll.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/iommu.h>
#include <linux/pm_runtime.h>
#include <linux/reset.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/debugfs.h>
#include <linux/vmalloc.h>
#include <asm/cacheflush.h>

#include <media/v4l2-h264.h>

#include "trace.h"
#include "vde.h"

static unsigned int vde_off20;
module_param_named(off20, vde_off20, uint, 0644);
MODULE_PARM_DESC(off20, "research: byte offset added to the Y second-frame pointer");

static bool vde_ppeinit;
module_param_named(ppeinit, vde_ppeinit, bool, 0644);
MODULE_PARM_DESC(ppeinit, "research: vendor T124 PPE/deblocking start sequence");

static bool vde_smmuflush;
module_param_named(smmuflush, vde_smmuflush, bool, 0644);
MODULE_PARM_DESC(smmuflush, "research: flush the VDE IOMMU TLB before every decode");

static int vde_pitch_ov = -1;
module_param_named(lpitch, vde_pitch_ov, int, 0644);
MODULE_PARM_DESC(lpitch, "research: override luma atoms pitch");
static int vde_tfe4_ov = -1;
module_param_named(tfe4, vde_tfe4_ov, int, 0644);
MODULE_PARM_DESC(tfe4, "research: TFE[4] override (-1=driver default)");
static int vde_vdma1c_ov = -1;
module_param_named(vdma1c, vde_vdma1c_ov, int, 0644);
MODULE_PARM_DESC(vdma1c, "research: VDMA[0x1c] override (-1=skip)");

static int vde_vdma0_ov = -1;
module_param_named(vdma0, vde_vdma0_ov, int, 0644);
MODULE_PARM_DESC(vdma0, "research: VDMA[0] value to write per frame (-1=skip)");

static unsigned int vde_off0;
module_param_named(off0, vde_off0, uint, 0644);
MODULE_PARM_DESC(off0, "research: byte offset added to the main Y entry");

static int vde_catoms_ov = -1;
module_param_named(catoms, vde_catoms_ov, int, 0644);
MODULE_PARM_DESC(catoms, "research: override chroma atoms pitch (-1=computed)");

static int vde_cpitch_ov = -1;
module_param_named(cpitch, vde_cpitch_ov, int, 0644);
MODULE_PARM_DESC(cpitch, "research: override chroma atoms pitch");
static int vde_h_ov = -1;
module_param_named(mbsh, vde_h_ov, int, 0644);
MODULE_PARM_DESC(mbsh, "research: override mbs height");

static unsigned int vde_off48;
module_param_named(off48, vde_off48, uint, 0644);
MODULE_PARM_DESC(off48, "research: byte offset added to the third frame pointer");

static unsigned int vde_cr480;
module_param_named(cr480, vde_cr480, uint, 0644);
MODULE_PARM_DESC(cr480, "research: +0x480 source: 0=Y+off48 (current), 1=Cr, 2=0");

static unsigned int vde_off24;
module_param_named(off24, vde_off24, uint, 0644);
MODULE_PARM_DESC(off24, "research: byte offset added to the Cb second-frame pointer");

static int vde_frameid0_bit31 = -1;
module_param_named(fid31, vde_frameid0_bit31, int, 0644);
MODULE_PARM_DESC(fid31,
		 "research: T124 output FRAMEID+0 bit31 (-1=unchanged, 0=clear, 1=set)");

static int vde_ref_bit31 = -1;
module_param_named(fid31_ref, vde_ref_bit31, int, 0644);
MODULE_PARM_DESC(fid31_ref,
		 "research: T124 populated reference FRAMEID bit31 (-1=unchanged, 0=clear, 1=set)");

static unsigned int vde_frameid_sentinel;
module_param_named(fidsent, vde_frameid_sentinel, uint, 0644);
MODULE_PARM_DESC(fidsent,
		 "research: unique per-slot Y/Cb/Cr canary for unused FRAMEID slots");

static unsigned int vde_frameid_log;
module_param_named(fidlog, vde_frameid_log, uint, 0644);
MODULE_PARM_DESC(fidlog,
		 "research: log FRAMEID register snapshot per decode");

static unsigned int vde_fillref;
module_param_named(fillref, vde_fillref, uint, 0644);
MODULE_PARM_DESC(fillref,
		 "research: diagnostic, program unused FRAMEID slots with the first reference");

static int vde_pitch_ref = -1;
module_param_named(pitch_ref, vde_pitch_ref, int, 0644);
MODULE_PARM_DESC(pitch_ref,
		 "research: override luma atoms pitch of reference FRAMEID slots only");

static int vde_s2ref = -1;
module_param_named(s2ref, vde_s2ref, int, 0644);
MODULE_PARM_DESC(s2ref,
		 "research: reference slot second pointers (-1=normal, 0=zero them)");

static unsigned int vde_botoff;
module_param_named(botoff, vde_botoff, uint, 0644);
MODULE_PARM_DESC(botoff,
		 "research: byte offset of current slot bottom-field pointers (A_BOT=Y+botoff)");

static unsigned int vde_nslots = 17;
module_param_named(nslots, vde_nslots, uint, 0644);
MODULE_PARM_DESC(nslots, "research: FRAMEID slots to programme (17 or 20, default 17)");

static unsigned int vde_fidbyfn;
module_param_named(fidbyfn, vde_fidbyfn, uint, 0644);
MODULE_PARM_DESC(fidbyfn, "research: 1 = write FRAMEID at frame_num instead of DPB index");

static unsigned int vde_fid2sent;
module_param_named(fid2sent, vde_fid2sent, uint, 0644);
MODULE_PARM_DESC(fid2sent,
		 "research: canary for second-pointer arrays of unused FRAMEID slots");

static unsigned int vde_refrow = 0xffffffff;
module_param_named(refrow, vde_refrow, uint, 0644);
MODULE_PARM_DESC(refrow, "research: override whole IRAM L0 row0 word (0xffffffff=off)");

static int vde_sxe78 = -1;
module_param_named(sxe78, vde_sxe78, int, 0644);
MODULE_PARM_DESC(sxe78, "research: value written to SXE 0x78 SLC_PARAMS2 before decode (-1 = off)");

static int vde_sxe4c = -1;
module_param_named(sxe4c, vde_sxe4c, int, 0644);
MODULE_PARM_DESC(sxe4c, "research: override SXE+0x4c bits27:24 (-1=off)");

static int vde_refidx = -1;
module_param_named(refidx, vde_refidx, int, 0644);
MODULE_PARM_DESC(refidx,
		 "research: override IRAM L0 row0 reference index field (-1=off)");

static unsigned int vde_fillbase;
module_param_named(fillbase, vde_fillbase, uint, 0644);
MODULE_PARM_DESC(fillbase, "research: byte offset added to filled slot Y/Cb/Cr bases");

static unsigned int vde_fillstep;
module_param_named(fillstep, vde_fillstep, uint, 0644);
MODULE_PARM_DESC(fillstep, "research: per-slot byte step for filled slot bases");

/*
 * research: overwrite one FRAMEID word (byte offset into the FRAMEID block)
 * after the normal programming, P/reference decodes only.
 * pokesrc 0: raw pokeval; 1: first reference Cr>>8;
 * 2: (pokeval & ~0xff) | (first reference Cr>>8 & 0xff).
 */
static int vde_pokeoff = -1;
module_param_named(pokeoff, vde_pokeoff, int, 0644);
MODULE_PARM_DESC(pokeoff, "research: FRAMEID byte offset to overwrite (-1=off)");
static unsigned int vde_pokesrc;
module_param_named(pokesrc, vde_pokesrc, uint, 0644);
MODULE_PARM_DESC(pokesrc, "research: 0=raw pokeval, 1=ref Cr>>8, 2=pokeval high|ref Cr>>8 low byte");
static unsigned int vde_pokeval;
module_param_named(pokeval, vde_pokeval, uint, 0644);
MODULE_PARM_DESC(pokeval, "research: value for pokeoff");

static int vde_fill31 = -1;
module_param_named(fill31, vde_fill31, int, 0644);
MODULE_PARM_DESC(fill31,
		 "research: bit31 for slots filled from fill_frame (-1=unchanged, 0/1)");

static unsigned int vde_cabac_en;
module_param_named(cabac_en, vde_cabac_en, uint, 0644);
MODULE_PARM_DESC(cabac_en, "research: 1 = accept CABAC PPS and program the entropy/CABAC bits (step B)");

static int vde_slctype = -1;
module_param_named(slctype, vde_slctype, int, 0644);
MODULE_PARM_DESC(slctype, "research: H.264 SLC_CONFIG slice type override (-1=auto IDR/P/B)");

static int vde_ccidx = -1;
module_param_named(ccidx, vde_ccidx, int, 0644);
MODULE_PARM_DESC(ccidx,
		 "research: vendor 0xCC current/first-list index command (-1=off, 0..63)");

static unsigned int vde_term;
module_param_named(term, vde_term, uint, 0644);
MODULE_PARM_DESC(term,
		 "research: invalid IRAM ref-list row encoding (0=0x3f legacy, 1=vendor 0xFC000000)");

static int vde_a2mode = -1;
module_param_named(a2mode, vde_a2mode, int, 0644);
MODULE_PARM_DESC(a2mode,
		 "research: MBE A2/A3 source (-1=canary, 1=reference aux, 2=current aux)");

static int vde_mhref = -1;
module_param_named(mhref, vde_mhref, int, 0644);
MODULE_PARM_DESC(mhref,
		 "research: override SCREEN_RES_Y of reference FRAMEID slots (-1=off)");

static unsigned int vde_botref;
module_param_named(botref, vde_botref, uint, 0644);
MODULE_PARM_DESC(botref,
		 "research: byte offset of reference bottom-field pointers (A_BOT=Y+botref)");

static unsigned int vde_fillsrc = 1;
module_param_named(fillsrc, vde_fillsrc, uint, 0644);
MODULE_PARM_DESC(fillsrc,
		 "research: frame used to fill unused slots (1=first reference, 2=current)");

static unsigned int vde_fillmask;
module_param_named(fillmask, vde_fillmask, uint, 0644);
MODULE_PARM_DESC(fillmask,
		 "research: planes to fill in unused slots, bit0 Y bit1 Cb bit2 Cr (default all)");

static unsigned int vde_mbeforce;
module_param_named(mbeforce, vde_mbeforce, uint, 0644);
MODULE_PARM_DESC(mbeforce,
		 "research: force MBE reference-frame-index programming regardless of POC type");

#define FLAG_B_FRAME		0x1
#define FLAG_REFERENCE		0x2
#define FLAG_LONG_TERM		0x4

struct tegra_vde_h264_decoder_ctx {
	unsigned int dpb_frames_nb;
	unsigned int dpb_ref_frames_with_earlier_poc_nb;
	unsigned int baseline_profile;
	unsigned int level_idc;
	unsigned int log2_max_pic_order_cnt_lsb;
	unsigned int log2_max_frame_num;
	unsigned int pic_order_cnt_type;
	unsigned int direct_8x8_inference_flag;
	unsigned int weighted_pred_flag;
	unsigned int weighted_bipred_idc;
	unsigned int pic_width_in_mbs;
	unsigned int pic_height_in_mbs;
	unsigned int pic_init_qp;
	unsigned int deblocking_filter_control_present_flag;
	unsigned int constrained_intra_pred_flag;
	unsigned int chroma_qp_index_offset;
	unsigned int second_chroma_qp_index_offset;
	unsigned int transform_8x8_mode_flag;
	unsigned int high_profile;
	unsigned int delta_pic_order_always_zero_flag;
	const struct v4l2_ctrl_h264_scaling_matrix *scaling;
	unsigned int pic_order_present_flag;
	unsigned int num_ref_idx_l0_active_minus1;
	unsigned int num_ref_idx_l1_active_minus1;
	unsigned int entropy_coding_mode_flag;
	unsigned int slice_type;
	int frameid0_bit31;
	int ref_bit31;
	unsigned int frameid_sentinel;
	unsigned int frameid_log;
	unsigned int fillref;
	unsigned int mbeforce;
	unsigned int fillmask;
	unsigned int fillsrc;
	unsigned int botoff;
	unsigned int botref;
	int mhref;
	int a2mode;
	unsigned int term;
	int ccidx;
	int fill31;
	int refidx;
	int sxe4c;
	unsigned int refrow;
	unsigned int fillbase;
	unsigned int fillstep;
	unsigned int nslots;
	int s2ref;
	int pitch_ref;
};

struct h264_reflists {
	struct v4l2_h264_reference p[V4L2_H264_NUM_DPB_ENTRIES];
	struct v4l2_h264_reference b0[V4L2_H264_NUM_DPB_ENTRIES];
	struct v4l2_h264_reference b1[V4L2_H264_NUM_DPB_ENTRIES];
};

static int tegra_vde_wait_mbe(struct tegra_vde *vde)
{
	u32 tmp;

	return readl_relaxed_poll_timeout(vde->mbe + 0x8C, tmp,
					  tmp >= 0x10, 1, 100);
}

static unsigned int vde_d0bits;
module_param_named(d0bits, vde_d0bits, uint, 0644);
MODULE_PARM_DESC(d0bits, "research: 1 = add the vendor mandatory 0x50000 bits to MBE 0xD0 frame-index commands");

static unsigned int vde_d0or;
module_param_named(d0or, vde_d0or, uint, 0644);
MODULE_PARM_DESC(d0or, "research: OR these bits into every MBE 0xD0 frame-index command (vendor field parity 0x200000/0x400000)");

static unsigned int vde_c0width;
module_param_named(c0width, vde_c0width, uint, 0644);
MODULE_PARM_DESC(c0width, "research: 1 = MBE 0xC0 carries width_mbs<<3 (vendor form) instead of the frame mask");

/* -1 = auto: the verified T124 value on Tegra124, 0 elsewhere */
#define VDE_T124_PARAM(vde, p, t124) \
	(READ_ONCE(p) >= 0 ? (unsigned int)READ_ONCE(p) : \
	 ((vde)->soc->has_bsev_clock ? (t124) : 0))

static int vde_refb25 = -1;
module_param_named(refb25, vde_refb25, int, 0644);
MODULE_PARM_DESC(refb25, "research: list rows bit25 = 1 for all references (vendor valid bit)");

static int vde_rawfn = -1;
module_param_named(rawfn, vde_rawfn, int, 0644);
MODULE_PARM_DESC(rawfn, "research: reference rows carry the raw DPB frame_num, not FrameNumWrap");

static int vde_wbipred = -1;
module_param_named(wbipred, vde_wbipred, int, 0644);
MODULE_PARM_DESC(wbipred, "research: MBE NEWPIC weighted_pred_flag/weighted_bipred_idc from the PPS");

static int vde_pocd0 = -1;
module_param_named(pocd0, vde_pocd0, int, 0644);
MODULE_PARM_DESC(pocd0, "research: put top/bottom POC into the MBE SETPOC (0xD0/0xD02) words");

static unsigned int vde_mbeseq;
module_param_named(mbeseq, vde_mbeseq, uint, 0644);
MODULE_PARM_DESC(mbeseq, "research: 1 = vendor MBE frame-index sequence (B0, C0=width<<3, D0 per record with top/bottom POC)");

static unsigned int vde_mbedata;
module_param_named(mbedata, vde_mbedata, uint, 0644);
MODULE_PARM_DESC(mbedata, "research: mbeseq record words: 0=POC pair, 2=Y+Cb, 3=Y+aux, 4=Y>>8+Cb>>8");

static u32 tegra_vde_pocw(struct tegra_vde *vde, const struct tegra_video_frame *f,
			   bool cur, bool bottom)
{
	unsigned int v = VDE_T124_PARAM(vde, vde_pocd0, 2);
	u32 poc = bottom ? f->bottom_poc : f->top_poc;

	switch (v) {
	case 1: return poc & 0xffff;
	case 2: return bottom ? 0 : poc & 0xffff;
	case 3: return (poc * 2) & 0xffff;
	case 4: return cur ? 0 : poc & 0xffff;
	case 5: return cur ? poc & 0xffff : 0;
	default: return 0;
	}
}

static int tegra_vde_setup_mbe_frame_idx(struct tegra_vde *vde,
					 unsigned int refs_nb,
					 bool setup_refs,
					 u32 mbs_width)
{
	u32 value, frame_idx_enb_mask = 0, lt;
	unsigned int frame_idx;
	unsigned int idx;
	u32 d0 = 0xD0000000;
	int err;

	if (READ_ONCE(vde_d0bits))
		d0 |= 0x50000;

	d0 |= READ_ONCE(vde_d0or);

	tegra_vde_writel(vde, d0 | (0 << 23) |
			 tegra_vde_pocw(vde, &vde->frames[0], true, false),
			 vde->mbe, 0x80);
	tegra_vde_writel(vde, (0xD0200000 | (READ_ONCE(vde_d0bits) ? 0x50000 : 0) |
			       READ_ONCE(vde_d0or)) | (0 << 23) |
			 tegra_vde_pocw(vde, &vde->frames[0], true, true),
			 vde->mbe, 0x80);

	err = tegra_vde_wait_mbe(vde);
	if (err)
		return err;

	if (!setup_refs)
		return 0;

	for (idx = 0, frame_idx = 1; idx < refs_nb; idx++, frame_idx++) {
		frame_idx = vde->frames[idx + 1].slot;
		lt = (vde->frames[idx + 1].flags & FLAG_LONG_TERM) ? BIT(22) : 0;
		tegra_vde_writel(vde, d0 | lt | (frame_idx << 23) |
				 tegra_vde_pocw(vde, &vde->frames[idx + 1], false, false),
				 vde->mbe, 0x80);
		tegra_vde_writel(vde, (0xD0200000 | (READ_ONCE(vde_d0bits) ? 0x50000 : 0) |
				       READ_ONCE(vde_d0or)) | lt | (frame_idx << 23) |
				 tegra_vde_pocw(vde, &vde->frames[idx + 1], false, true),
				 vde->mbe, 0x80);

		frame_idx_enb_mask |= frame_idx << (6 * (idx % 4));

		if (idx % 4 == 3 || idx == refs_nb - 1) {
			value = 0xC0000000;
			if (READ_ONCE(vde_c0width)) {
				value |= (mbs_width & 0x7ff) << 3;
			} else {
				value |= (idx >> 2) << 24;
				value |= frame_idx_enb_mask;
			}

			tegra_vde_writel(vde, value, vde->mbe, 0x80);

			err = tegra_vde_wait_mbe(vde);
			if (err)
				return err;

			frame_idx_enb_mask = 0;
		}
	}

	return 0;
}

static int tegra_vde_setup_mbe_vendor_seq(struct tegra_vde *vde,
					  struct tegra_video_frame *frames,
					  unsigned int refs_nb,
					  u32 mbs_width)
{
	unsigned int i;
	u32 member, d0;
	int err;

	if (READ_ONCE(vde_mbeseq) < 3) {
		tegra_vde_writel(vde, 0xB0000000, vde->mbe, 0x80);
		tegra_vde_writel(vde, 0xC0000000 | ((mbs_width & 0x7ff) << 3),
				 vde->mbe, 0x80);
	}

	for (i = 0; i < 20; i++) {
		struct tegra_video_frame *fr = NULL;
		unsigned int j;

		if (READ_ONCE(vde_mbeseq) == 4) {
			for (j = 0; j <= refs_nb; j++)
				if (frames[j].slot == i)
					fr = &frames[j];
			member = fr && fr != &frames[0];
		} else {
			member = (i >= 1 && i <= refs_nb) ? 1 : 0;
		}
		if (READ_ONCE(vde_mbeseq) >= 2)
			/* vendor: both fields of a reference frame, count 2 */
			d0 = 0xD0000000 | 0x50000 | ((i & 0x1f) << 23) |
			     (member ? (2u << 19) | (2u << 21) : 0);
		else
			d0 = 0xD0000000 | 0x50000 | (member << 15) | ((i & 0x1f) << 23);
		tegra_vde_writel(vde, d0, vde->mbe, 0x80);
		{
			u32 w0 = 0, w1 = 0;

			if (READ_ONCE(vde_mbeseq) == 4) {
				w0 = fr ? fr->top_poc : 0;
				w1 = fr ? fr->bottom_poc : 0;
			} else if (READ_ONCE(vde_mbeseq) >= 2 && i > refs_nb) {
				w0 = 0;
				w1 = 0;
			} else if (i < V4L2_H264_NUM_DPB_ENTRIES + 1) {
				switch (READ_ONCE(vde_mbedata)) {
				case 2:
					w0 = (u32)frames[i].y_addr;
					w1 = (u32)frames[i].cb_addr;
					break;
				case 3:
					w0 = (u32)frames[i].y_addr;
					w1 = (u32)frames[i].aux_addr;
					break;
				case 4:
					w0 = (u32)frames[i].y_addr >> 8;
					w1 = (u32)frames[i].cb_addr >> 8;
					break;
				default:
					w0 = frames[i].top_poc;
					w1 = frames[i].bottom_poc;
				}
			}
			tegra_vde_writel(vde, w0, vde->mbe, 0x80);
			tegra_vde_writel(vde, w1, vde->mbe, 0x80);
		}
		err = tegra_vde_wait_mbe(vde);
		if (err)
			return err;
	}

	if (READ_ONCE(vde_mbeseq) >= 3) {
		u32 mask = 0;

		for (i = 0; i < refs_nb; i++) {
			mask |= frames[i + 1].slot << (6 * (i % 4));
			if (i % 4 == 3 || i == refs_nb - 1) {
				tegra_vde_writel(vde, 0xC0000000 | ((i >> 2) << 24) | mask,
						 vde->mbe, 0x80);
				err = tegra_vde_wait_mbe(vde);
				if (err)
					return err;
				mask = 0;
			}
		}
	}

	return 0;
}

static void tegra_vde_mbe_set_0xa_reg(struct tegra_vde *vde, int reg, u32 val)
{
	tegra_vde_writel(vde, 0xA0000000 | (reg << 24) | (val & 0xFFFF),
			 vde->mbe, 0x80);
	tegra_vde_writel(vde, 0xA0000000 | ((reg + 1) << 24) | (val >> 16),
			 vde->mbe, 0x80);
}

static unsigned int vde_bsevlog;
module_param_named(bsevlog, vde_bsevlog, uint, 0644);
MODULE_PARM_DESC(bsevlog, "research: log BSEV INTR_STATUS and last commands on timeout (read-only)");
static u32 vde_bsev_hist[8];
static unsigned int vde_bsev_hist_n;

static void tegra_vde_bsev_report(struct tegra_vde *vde, const char *stage, u32 st)
{
	unsigned int i, n = vde_bsev_hist_n;

	if (!vde_bsevlog)
		return;
	dev_info(vde->dev,
		 "bsevlog %s: INTR_STATUS=%08x ICQ_FULL=%u ICQ_EMPTY=%u UCQ_EMPTY=%u MEMDMA_BUSY=%u err22_12=%08x\n",
		 stage, st, !!(st & BIT(2)), !!(st & BIT(3)), !!(st & BIT(4)),
		 !!(st & BIT(23)), st & 0x007ff000);
	for (i = n > 8 ? n - 8 : 0; i < n; i++)
		dev_info(vde->dev, "bsevlog cmd[%u]=%08x\n", i, vde_bsev_hist[i % 8]);
}

static int tegra_vde_wait_bsev(struct tegra_vde *vde, bool wait_dma)
{
	struct device *dev = vde->dev;
	u32 value;
	int err;

	err = readl_relaxed_poll_timeout(vde->bsev + INTR_STATUS, value,
					 !(value & BIT(2)), 1, 100);
	if (err) {
		dev_err(dev, "BSEV unknown bit timeout\n");
		tegra_vde_bsev_report(vde, "icq_full", value);
		return err;
	}

	err = readl_relaxed_poll_timeout(vde->bsev + INTR_STATUS, value,
					 (value & BSE_ICMDQUE_EMPTY), 1, 100);
	if (err) {
		dev_err(dev, "BSEV ICMDQUE flush timeout\n");
		tegra_vde_bsev_report(vde, "icq_flush", value);
		return err;
	}

	if (!wait_dma)
		return 0;

	err = readl_relaxed_poll_timeout(vde->bsev + INTR_STATUS, value,
					 !(value & BSE_DMA_BUSY), 1, 1000);
	if (err) {
		dev_err(dev, "BSEV DMA timeout\n");
		tegra_vde_bsev_report(vde, "dma", value);
		return err;
	}

	return 0;
}

static int tegra_vde_push_to_bsev_icmdqueue(struct tegra_vde *vde,
					    u32 value, bool wait_dma)
{
	vde_bsev_hist[vde_bsev_hist_n++ % 8] = value;
	tegra_vde_writel(vde, value, vde->bsev, ICMDQUE_WR);

	return tegra_vde_wait_bsev(vde, wait_dma);
}

static void tegra_vde_setup_frameid(struct tegra_vde *vde,
				    struct tegra_video_frame *frame,
				    unsigned int frameid,
				    u32 mbs_width, u32 mbs_height,
				    int frameid0_bit31, int ref_bit31,
				    unsigned int unique_sentinel,
				    struct tegra_video_frame *fill_frame,
				    unsigned int fill_planes)
{
	/* Unmapped canary; with unique_sentinel the slot id is recoverable
	 * from a faulting address, otherwise the historical constant is used.
	 * Mode 2 encodes the plane in the top byte: Y 0x61, Cb 0x62, Cr 0x63.
	 */
	u32 sy = 0x6CDEAD00, sc = 0x6CDEAD00, st = 0x6CDEAD00;

	if (unique_sentinel == 1) {
		sy = sc = st = frameid ? 0x6CDE0000 + (frameid << 12) : 0x6CDEAD00;
	} else if (unique_sentinel == 2 && frameid) {
		sy = 0x61000000 + (frameid << 12);
		sc = 0x62000000 + (frameid << 12);
		st = 0x63000000 + (frameid << 12);
	} else if (unique_sentinel == 4 && frameid) {
		/* one-hot: an OR of slots decodes to the set of slots */
		sy = sc = st = 1u << (frameid + 12);
	} else if (unique_sentinel == 3 && frameid) {
		/* 1 MiB per slot: a fault directly identifies slot and offset */
		sy = 0x61000000 + (frameid << 20);
		sc = 0x62000000 + (frameid << 20);
		st = 0x63000000 + (frameid << 20);
	}
	unsigned int foff = (!frame && frameid >= 2) ?
			    vde_fillbase + (frameid - 2) * vde_fillstep : 0;
	u32 y_addr  = frame ? frame->y_addr  :
		      (fill_frame && (fill_planes & 1)) ? fill_frame->y_addr + foff : sy;
	u32 cb_addr = frame ? frame->cb_addr :
		      (fill_frame && (fill_planes & 2)) ? fill_frame->cb_addr + foff : sc;
	u32 cr_addr = frame ? frame->cr_addr :
		      (fill_frame && (fill_planes & 4)) ? fill_frame->cr_addr + foff : st;
	struct tegra_video_frame *src = frame ? frame :
					 (fill_frame && fill_planes) ? fill_frame : NULL;
	u32 lp = src ? (vde_pitch_ov >= 0 ? (u32)vde_pitch_ov : src->luma_atoms_pitch) : 0;
	if (frame && frameid && vde_pitch_ref >= 0)
		lp = (u32)vde_pitch_ref;
	u32 mh = src ? (vde_h_ov >= 0 ? (u32)vde_h_ov : mbs_height) : 0;
	if (frame && frameid && vde_mhref >= 0)
		mh = (u32)vde_mhref;
	u32 value1 = src ? ((lp << 16) | mh) : 0;
	u32 cp = src ? (vde_cpitch_ov >= 0 ? (u32)vde_cpitch_ov : src->chroma_atoms_pitch) : 0;
	u32 value2 = src ? ((cp << 6) | 1) : 0;
	u32 y_value = (y_addr + (frame ? vde_off0 : 0)) >> 8;
	int bit31 = (frameid == 0) ? frameid0_bit31 : ref_bit31;
	bool override = vde->soc->has_second_frame_ptrs && frame && bit31 >= 0;
	int fill31 = READ_ONCE(vde_fill31);

	if (READ_ONCE(vde_cabac_en) && !frame && fill_frame)
		fill31 = 1;

	if (!override && vde->soc->has_second_frame_ptrs && !frame && fill_frame &&
	    fill31 >= 0) {
		bit31 = fill31;
		override = true;
	}

	if (override) {
		y_value &= ~BIT(31);
		if (bit31)
			y_value |= BIT(31);
	}

	tegra_vde_writel(vde, y_value, vde->frameid, 0x000 + frameid * 4);
	tegra_vde_writel(vde, cb_addr >> 8, vde->frameid, 0x100 + frameid * 4);
	tegra_vde_writel(vde, cr_addr >> 8, vde->frameid, 0x180 + frameid * 4);
	tegra_vde_writel(vde, value1,       vde->frameid, 0x080 + frameid * 4);
	tegra_vde_writel(vde, value2,       vde->frameid, 0x280 + frameid * 4);

	bool s2zero = frame && (vde_s2ref == 2 ||
				 (vde_s2ref == 0 && frameid));

	if (vde->soc->has_second_frame_ptrs && (frame || fill_frame) && !s2zero) {
		u32 boff = (frame && !frameid) ? vde_botoff :
			   (frame && frameid) ? vde_botref : 0;
		u32 by = y_addr + boff;
		u32 bc = cb_addr + boff / 4;
		/*
		 * Tegra124 deblocking pass surface pointers, matching the AVP
		 * ucode: Y and Cb addresses, third register cleared.
		 * Hardware result: no more 0xFF rows and no SMMU faults, but
		 * the bottom 4 rows of each MB row still receive wrong data;
		 * the vendor offsets for these pointers are still unknown.
		 */
		tegra_vde_writel(vde, (by + vde_off20) >> 8, vde->frameid, 0x380 + frameid * 4);
		tegra_vde_writel(vde, (bc + vde_off24) >> 8, vde->frameid, 0x400 + frameid * 4);
		{
			u32 s2 = (by + vde_off48) >> 8;

			if (READ_ONCE(vde_cr480) == 1)
				s2 = cr_addr >> 8;
			else if (READ_ONCE(vde_cr480) == 2)
				s2 = 0;
			tegra_vde_writel(vde, s2, vde->frameid, 0x480 + frameid * 4);
		}
	} else if (vde->soc->has_second_frame_ptrs && frame && s2zero) {
		tegra_vde_writel(vde, 0, vde->frameid, 0x380 + frameid * 4);
		tegra_vde_writel(vde, 0, vde->frameid, 0x400 + frameid * 4);
		tegra_vde_writel(vde, 0, vde->frameid, 0x480 + frameid * 4);
	} else if (vde->soc->has_second_frame_ptrs && !frame && !fill_frame &&
		   READ_ONCE(vde_fid2sent)) {
		u32 c1 = 0x64000000u + (frameid << 16) + 0x8000;
		u32 c2 = 0x65000000u + (frameid << 16) + 0x8000;
		u32 c3 = 0x66000000u + (frameid << 16) + 0x8000;

		tegra_vde_writel(vde, c1 >> 8, vde->frameid, 0x380 + frameid * 4);
		tegra_vde_writel(vde, c2 >> 8, vde->frameid, 0x400 + frameid * 4);
		tegra_vde_writel(vde, c3 >> 8, vde->frameid, 0x480 + frameid * 4);
	}

	if (vde_frameid_log)
		dev_info(vde->dev,
			 "slot %u y=%08x s2=%08x/%08x/%08x\n", frameid, y_value,
			 tegra_vde_readl(vde, vde->frameid, 0x380 + frameid * 4),
			 tegra_vde_readl(vde, vde->frameid, 0x400 + frameid * 4),
			 tegra_vde_readl(vde, vde->frameid, 0x480 + frameid * 4));
	if (override || (vde_frameid_log && frame))
		dev_info_ratelimited(vde->dev,
			"research fid31=%d/%d slot=%u y_wr=%08x y_rd=%08x cb=%08x cr=%08x "
			"b=%08x e=%08x s2y=%08x s2c=%08x s2t=%08x Y=%08x Cb=%08x Cr=%08x\n",
			frameid0_bit31, ref_bit31, frameid, y_value,
			tegra_vde_readl(vde, vde->frameid, 0x000 + frameid * 4),
			tegra_vde_readl(vde, vde->frameid, 0x100 + frameid * 4),
			tegra_vde_readl(vde, vde->frameid, 0x180 + frameid * 4),
			value1, value2,
			tegra_vde_readl(vde, vde->frameid, 0x380 + frameid * 4),
			tegra_vde_readl(vde, vde->frameid, 0x400 + frameid * 4),
			tegra_vde_readl(vde, vde->frameid, 0x480 + frameid * 4),
			y_addr, cb_addr, cr_addr);
}

static void tegra_vde_dump_frameid(struct tegra_vde *vde)
{
	static const u32 offs[] = {0x000, 0x080, 0x100, 0x180, 0x280, 0x380, 0x400, 0x480};
	unsigned int a, i, n = READ_ONCE(vde_nslots);
	u32 v[20];

	for (a = 0; a < ARRAY_SIZE(offs); a++) {
		for (i = 0; i < n; i++)
			v[i] = tegra_vde_readl(vde, vde->frameid, offs[a] + i * 4);
		dev_info(vde->dev,
			 "FID %03x: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
			 offs[a], v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7],
			 v[8], v[9], v[10], v[11], v[12], v[13], v[14], v[15],
			 v[16], v[17], v[18], v[19]);
	}
}

/*
 * research (EVID-0073): the T124 reads a P reference plane at
 * FRAMEID[12] | FRAMEID[16]. orfix=1 programs the first reference into
 * slot 16 as a FRAME surface and clears every word of slot 12.
 */
static unsigned int vde_orfix;
module_param_named(orfix, vde_orfix, uint, 0644);
MODULE_PARM_DESC(orfix, "research: 1=first ref, 2=last ref in FRAMEID slot16; slot12 zeroed (EVID-0073)");

static bool vde_orfixauto = true;
module_param_named(orfixauto, vde_orfixauto, bool, 0644);
MODULE_PARM_DESC(orfixauto, "research: automatically use orfix=3 for pictures with <=2 active references (default list form required)");

static unsigned int vde_vram124;
module_param_named(vram124, vde_vram124, uint, 0644);
MODULE_PARM_DESC(vram124, "research: T124 vendor VRAM layout mask (bit0 lists, bit1 MCE, bit2 MBINFO, bit3 BSEV98, bit4 list len 0x100)");

static unsigned int vde_a4val;
module_param_named(a4val, vde_a4val, uint, 0644);
MODULE_PARM_DESC(a4val, "research: MBE A4/A5 value (0 = sentinel 0x62DEAD00)");
static unsigned int vde_a6val;
module_param_named(a6val, vde_a6val, uint, 0644);
MODULE_PARM_DESC(a6val, "research: MBE A6/A7 value (0 = sentinel 0x63DEAD00)");

static unsigned int vde_listdma;
module_param_named(listdma, vde_listdma, uint, 0644);
MODULE_PARM_DESC(listdma, "research: 1 = upload ref lists with the vendor DRAM-source DMA form");
/* VRAM word of the scaling block and its source in the DRAM list window */
#define VDE_SCALING_VRAM	0x38B4
#define VDE_SCALING_DRAM	0x10000

static void tegra_vde_fill_scaling(struct tegra_vde *vde,
				   const struct v4l2_ctrl_h264_scaling_matrix *sm)
{
	/* 4x4: IntraY Cb Cr, 0, InterY Cb Cr, 0; 8x8: IntraY, InterY */
	static const s8 slot4[8] = { 0, 1, 2, -1, 3, 4, 5, -1 };
	u8 *blk = (u8 *)vde->iram_dram + VDE_SCALING_DRAM;
	unsigned int i;

	/* the VDE takes the V4L2 raster order unchanged */
	for (i = 0; i < 8; i++) {
		if (slot4[i] < 0)
			memset(blk + i * 16, 0, 16);
		else
			memcpy(blk + i * 16, sm->scaling_list_4x4[slot4[i]], 16);
	}
	memcpy(blk + 128, sm->scaling_list_8x8[0], 64);
	memcpy(blk + 192, sm->scaling_list_8x8[1], 64);

	if (vde->iram_dram_dma != DMA_MAPPING_ERROR)
		dma_sync_single_for_device(vde->dev,
					   vde->iram_dram_dma + VDE_SCALING_DRAM,
					   256, DMA_TO_DEVICE);
}

static unsigned int vde_vramdump;
module_param_named(vramdump, vde_vramdump, uint, 0644);
MODULE_PARM_DESC(vramdump, "research: 1 = read VRAM 0x3620/0x0E34 back after decode (vendor flag form)");

static unsigned int vde_listwait;
module_param_named(listwait, vde_listwait, uint, 0644);
MODULE_PARM_DESC(listwait, "research: after list DMA wait (status & 0x00800018) == 0x18 (vendor FUN_8e4)");

static unsigned int vde_mbclear;
module_param_named(mbclear, vde_mbclear, uint, 0644);
MODULE_PARM_DESC(mbclear, "research: 1 = vendor two-word MBINFO clear 0x400 words at VRAM 0x1820");

static unsigned int vde_slcmap;
module_param_named(slcmap, vde_slcmap, uint, 0644);
MODULE_PARM_DESC(slcmap, "research: 1 = vendor MB2SLC map: clear (mbs+7)>>3 words below VRAM 0x1000, SXE 0x54 there");

static unsigned int vde_listdelay;
module_param_named(listdelay, vde_listdelay, uint, 0644);
MODULE_PARM_DESC(listdelay, "research: sleep in us after the list upload (race test)");

static unsigned int vde_listlog;
module_param_named(listlog, vde_listlog, uint, 0644);
MODULE_PARM_DESC(listlog, "research: 1 = log the built list rows (tables 0..3, rows 0..1) and SXE/FID regs once per picture");

static int vde_row1id = -1;
module_param_named(row1id, vde_row1id, int, 0644);
MODULE_PARM_DESC(row1id, "research: >=0 overrides the FRAME_ID field (bits 31:26) of active list row 1");

static unsigned int vde_row1aux;
module_param_named(row1aux, vde_row1aux, uint, 0644);
MODULE_PARM_DESC(row1aux, "research: 1 = row-1 aux = row-0 aux, 2 = row-1 aux = current aux");

static unsigned int vde_l1inv;
module_param_named(l1inv, vde_l1inv, uint, 0644);
MODULE_PARM_DESC(l1inv, "research: 1 = fill tables 2/3 with vendor-style invalid rows (0xFC000000)");

static unsigned int vde_stableslot;
module_param_named(stableslot, vde_stableslot, uint, 0644);
MODULE_PARM_DESC(stableslot, "research: refs use FRAMEID slot = capture buffer index % 16 + 1");

static unsigned int vde_a2bcol;
module_param_named(a2bcol, vde_a2bcol, uint, 0644);
MODULE_PARM_DESC(a2bcol, "research: B only: 1 = MBE A2/A3 = L1[0] colocated aux, 2 = current aux");

static unsigned int vde_auxpoison;
module_param_named(auxpoison, vde_auxpoison, uint, 0644);
MODULE_PARM_DESC(auxpoison, "research: before B decode fill L1[0] aux: 1=0x00, 2=0xff (needs auxmap)");

static unsigned int vde_colvendor;
module_param_named(colvendor, vde_colvendor, uint, 0644);
MODULE_PARM_DESC(colvendor, "research: vendor colocated path per picture type (1: B reads A4=c4, 2: B reads c4+MB*0x60)");

static unsigned int vde_fcbits;
module_param_named(fcbits, vde_fcbits, uint, 0644);
MODULE_PARM_DESC(fcbits, "research: OR these low bits into the MBE final control word (vendor 0xFC000001|bits)");

static unsigned int vde_a0val;
module_param_named(a0val, vde_a0val, uint, 0644);
MODULE_PARM_DESC(a0val, "research: MBE A0 value (0 = driver default 0x9FC, vendor 0x2420)");

static unsigned int vde_a4scratch;
module_param_named(a4scratch, vde_a4scratch, uint, 0644);
MODULE_PARM_DESC(a4scratch, "research: 1 = A4/A5 = c4 scratch base instead of the canary");

static unsigned int vde_a6scratch;
module_param_named(a6scratch, vde_a6scratch, uint, 0644);
MODULE_PARM_DESC(a6scratch, "research: 1 = A6/A7 = c4 scratch base + MBcount*0x60 instead of the canary");

static unsigned int vde_kickdelay;
module_param_named(kickdelay, vde_kickdelay, uint, 0644);
MODULE_PARM_DESC(kickdelay, "research: sleep in us between BSEV start (0x8C=1) and the SXE kick");

static unsigned int vde_kickflush;
module_param_named(kickflush, vde_kickflush, uint, 0644);
MODULE_PARM_DESC(kickflush, "research: us to wait after a SXE readback before BSEV start (posted-write flush)");

static unsigned int vde_postresume;
module_param_named(postresume, vde_postresume, uint, 0644);
MODULE_PARM_DESC(postresume, "research: us to sleep after runtime resume before programming");

static unsigned int vde_pocrow;
module_param_named(pocrow, vde_pocrow, uint, 0644);
MODULE_PARM_DESC(pocrow, "research: 1 = list row low 18 bits carry the reference POC instead of frame_num");

static unsigned int vde_bsecfg;
module_param_named(bsecfg, vde_bsecfg, uint, 0644);
MODULE_PARM_DESC(bsecfg, "research: override BSE_CONFIG (0 = driver default 0x150D, 0x50D = vendor normal)");

static unsigned int vde_clk_hz;
module_param_named(clk_hz, vde_clk_hz, uint, 0644);
MODULE_PARM_DESC(clk_hz, "research: if nonzero, clk_set_rate(vde->clk, this Hz) before each decode");

static unsigned int vde_clk_env;
module_param_named(clk_env, vde_clk_env, uint, 0644);
MODULE_PARM_DESC(clk_env, "research: 1=pll_c2, 2=pll_c3, 3=pll_c then clk_set_rate 480 MHz and log readback");

static unsigned int vde_orderv;
module_param_named(orderv, vde_orderv, uint, 0644);
MODULE_PARM_DESC(orderv, "research: 1 = write the SXE picture config after the MBE A-regs/FC (vendor order)");

static unsigned int vde_la_profile;
module_param_named(la_profile, vde_la_profile, uint, 0644);
MODULE_PARM_DESC(la_profile, "research: 1 = program the VDE MC latency allowances with the vendor idle values");

static unsigned int vde_vendorbases;
module_param_named(vendorbases, vde_vendorbases, uint, 0644);
MODULE_PARM_DESC(vendorbases, "research: 1 = write vendor SXE 0x70/0x74 and CBC_VRAM_ADDR (META/weight/CBC bases)");

static unsigned int vde_cbc_dump;
module_param_named(cbc_dump, vde_cbc_dump, uint, 0644);
MODULE_PARM_DESC(cbc_dump, "research: 1 = log the CBC register block once (read-only, CABAC step A)");

static void tegra_vde_program_vde_la(unsigned int profile)
{
	static unsigned int applied;
	void __iomem *mc;
	u32 a, b, c, d;

	if (profile == applied)
		return;

	mc = ioremap(0x70019000, 0x1000);
	if (!mc)
		return;

	if (profile == 1) {
		/* vendor idle tegra_latency values */
		a = 0xff; b = 0xd4; c = 0x50; d = 0x51;
	} else {
		/* mainline tegra124 defaults */
		a = 0x4f; b = 0x3d; c = 0x66; d = 0xa5;
	}

	/* 0x354: vdebsevr[7:0], vdember[23:16] */
	writel((readl(mc + 0x354) & ~0x00ff00ffu) | a | (b << 16), mc + 0x354);
	/* 0x358: vdemcer[7:0], vdetper[23:16] */
	writel((readl(mc + 0x358) & ~0x00ff00ffu) | c | (d << 16), mc + 0x358);
	/* 0x35c/0x360: write clients; vendor 255, mainline default 128 */
	writel((readl(mc + 0x35c) & ~0x00ff00ffu) |
	       (profile == 1 ? 0x00ff00ffu : 0x00800080u), mc + 0x35c);
	writel((readl(mc + 0x360) & ~0x00ff00ffu) |
	       (profile == 1 ? 0x00ff00ffu : 0x00800080u), mc + 0x360);

	iounmap(mc);
	applied = profile;
}

static unsigned int vde_listsync = 1;
module_param_named(listsync, vde_listsync, uint, 0644);
MODULE_PARM_DESC(listsync, "research: 1 = dma_sync the DRAM list window for the device before the list DMA (default); 0 = old flush_dcache_page only");

static unsigned int vde_listclean;
module_param_named(listclean, vde_listclean, uint, 0644);
MODULE_PARM_DESC(listclean, "research: clean+invalidate the DRAM list window to PoC before BSEV DMA (flush_dcache_page is a no-op on VIPT caches)");

static unsigned int vde_lldiag;
module_param_named(lldiag, vde_lldiag, uint, 0644);
MODULE_PARM_DESC(lldiag, "research: listlog side-effect split: 1 reg reads, 2 mdelay(5), 4 table reads, 8 MCE 0x10 read");

static void tegra_vde_orfix_slots(struct tegra_vde *vde,
				  struct tegra_video_frame *frames,
				  unsigned int frames_nb,
				  u32 mbs_width, u32 mbs_height)
{
	static const u32 arrays[] = {0x000, 0x080, 0x100, 0x180, 0x280,
				      0x380, 0x400, 0x480};
	unsigned int a;
	unsigned int orfix = READ_ONCE(vde_orfix);

	if (!orfix && READ_ONCE(vde_orfixauto) &&
	    !READ_ONCE(vde_listdma) &&
	    vde->soc->has_second_frame_ptrs &&
	    frames_nb >= 2 && frames_nb - 1 <= 2)
		orfix = 3;

	if (!orfix || frames_nb < 2)
		return;

	if (orfix == 3) {
		/* hardware reads ref_idx 0 at [16]|[12], older refs at [16]|[8] */
		for (a = 0; a < ARRAY_SIZE(arrays); a++)
			tegra_vde_writel(vde, 0, vde->frameid, arrays[a] + 16 * 4);
		tegra_vde_setup_frameid(vde, &frames[1], 12, mbs_width, mbs_height,
					1, 1, 0, NULL, 0);
		if (frames_nb > 2)
			tegra_vde_setup_frameid(vde, &frames[2], 8, mbs_width, mbs_height,
						1, 1, 0, NULL, 0);
		else
			for (a = 0; a < ARRAY_SIZE(arrays); a++)
				tegra_vde_writel(vde, 0, vde->frameid, arrays[a] + 8 * 4);
		return;
	}

	tegra_vde_setup_frameid(vde, &frames[orfix == 2 ? frames_nb - 1 : 1], 16, mbs_width, mbs_height,
				1, 1, 0, NULL, 0);

	for (a = 0; a < ARRAY_SIZE(arrays); a++)
		tegra_vde_writel(vde, 0, vde->frameid, arrays[a] + 12 * 4);
}

static void tegra_setup_frameidx(struct tegra_vde *vde,
				 struct tegra_video_frame *frames,
				 unsigned int frames_nb,
				 u32 mbs_width, u32 mbs_height,
				 int frameid0_bit31, int ref_bit31,
				 unsigned int unique_sentinel, unsigned int fillref,
				 unsigned int fillmask)
{
	unsigned int idx, nslots = READ_ONCE(vde_nslots);
	bool used[32] = { };
	bool byfn = READ_ONCE(vde_fidbyfn);

	for (idx = 0; idx < frames_nb; idx++) {
		unsigned int slot = frames[idx].slot;

		if (byfn && frames[idx].frame_num < ARRAY_SIZE(used))
			slot = frames[idx].frame_num;

		if (slot < ARRAY_SIZE(used))
			used[slot] = true;

		tegra_vde_setup_frameid(vde, &frames[idx], slot,
					mbs_width, mbs_height, frameid0_bit31,
					ref_bit31, unique_sentinel, NULL, 0);
	}

	for (idx = 0; idx < nslots; idx++) {
		bool fill_this = false;

		if (idx < ARRAY_SIZE(used) && used[idx])
			continue;

		if (fillref && frames_nb > 1) {
			if (fillref == 20)
				fill_this = idx >= 17;
			else if (fillref >= 17)
				fill_this = true;
			else
				fill_this = (fillref == idx);
		}
		tegra_vde_setup_frameid(vde, NULL, idx, mbs_width, mbs_height,
					-1, fill_this ? ref_bit31 : -1,
					unique_sentinel,
					fill_this ?
					&frames[vde_fillsrc == 2 ? 0 : 1] : NULL,
					fillmask);
	}
}

static void tegra_vde_setup_iram_entry(struct tegra_vde *vde,
				       unsigned int table,
				       unsigned int row,
				       u32 value1, u32 value2)
{
	u32 *iram_tables = vde->iram;

	trace_vde_setup_iram_entry(table, row, value1, value2);

	iram_tables[0x20 * table + row * 2 + 0] = value1;
	iram_tables[0x20 * table + row * 2 + 1] = value2;
}

static void tegra_vde_setup_iram_tables(struct tegra_vde *vde,
					struct tegra_video_frame *dpb_frames,
					unsigned int ref_frames_nb,
					unsigned int with_earlier_poc_nb)
{
	struct tegra_video_frame *frame;
	int with_later_poc_nb;
	u32 value, aux_addr;
	unsigned int i, k;

	trace_vde_ref_l0(dpb_frames[0].frame_num);

	for (i = 0; i < 16; i++) {
		if (i < ref_frames_nb) {
			frame = &dpb_frames[i + 1];

			aux_addr = frame->aux_addr;

			value  = frame->slot << 26;
			value |= (VDE_T124_PARAM(vde, vde_refb25, 1) ? 1 : !(frame->flags & FLAG_B_FRAME)) << 25;
			value |= !(frame->flags & FLAG_LONG_TERM) << 24;
			value |= READ_ONCE(vde_pocrow) ?
				 (frame->top_poc & 0x3ffff) : frame->frame_num;
		} else {
			aux_addr = 0x6ADEAD00;
			value = READ_ONCE(vde_term) ? 0xFC000000 : 0x3f;
		}

		if (i == 1 && i < ref_frames_nb && READ_ONCE(vde_row1id) >= 0) {
			value &= ~(0x3fu << 26);
			value |= ((u32)READ_ONCE(vde_row1id) & 0x3f) << 26;
		}
		if (i == 1 && i < ref_frames_nb && READ_ONCE(vde_row1aux) == 1)
			aux_addr = dpb_frames[1].aux_addr;
		else if (i == 1 && i < ref_frames_nb && READ_ONCE(vde_row1aux) == 2)
			aux_addr = dpb_frames[0].aux_addr;

		{
			u32 value_l0 = value;

			if (i == 0 && READ_ONCE(vde_refrow) != 0xffffffff)
				value_l0 = READ_ONCE(vde_refrow);
			else if (i == 0 && READ_ONCE(vde_refidx) >= 0)
				value_l0 = (value_l0 & ~(0x1fu << 26)) |
					   (((u32)READ_ONCE(vde_refidx) & 0x1f) << 26);
			tegra_vde_setup_iram_entry(vde, 0, i, value_l0, aux_addr);
			tegra_vde_setup_iram_entry(vde, 1, i, value_l0, aux_addr);
		}
		tegra_vde_setup_iram_entry(vde, 2, i, value, aux_addr);
		tegra_vde_setup_iram_entry(vde, 3, i, value, aux_addr);
	}

	if (READ_ONCE(vde_l1inv)) {
		unsigned int r;

		for (r = 0; r < 16; r++) {
			tegra_vde_setup_iram_entry(vde, 2, r, 0xFC000000, 0x6ADEAD00);
			tegra_vde_setup_iram_entry(vde, 3, r, 0xFC000000, 0x6ADEAD00);
		}
	}

	if (READ_ONCE(vde_lldiag)) {
		u32 m = READ_ONCE(vde_lldiag), acc = 0;
		u32 *t = vde->iram;
		unsigned int q;

		if (m & 1)
			acc ^= tegra_vde_readl(vde, vde->sxe, 0x54) ^
			       tegra_vde_readl(vde, vde->sxe, 0x58) ^
			       tegra_vde_readl(vde, vde->sxe, 0x5c) ^
			       tegra_vde_readl(vde, vde->mce, 0x10);
		if (m & 8)
			acc ^= tegra_vde_readl(vde, vde->mce, 0x10);
		if (m & 4)
			for (q = 0; q < 8; q++)
				acc ^= READ_ONCE(t[0x20 * (q >> 1) + (q & 1) * 2]);
		if (m & 2)
			mdelay(5);
		if (m & 16)
			flush_cache_all();
		if (m & 32)
			msleep(30);
		WRITE_ONCE(vde->lldiag_sink, acc);
	}

	if (READ_ONCE(vde_listlog)) {
		u32 *t = vde->iram;
		unsigned int tb, r;

		dev_info(vde->dev,
			 "listlog src=%#x sx54=%#x sx58=%#x sx5c=%#x mce10=%#x\n",
			 (u32)vde->iram_lists_addr,
			 tegra_vde_readl(vde, vde->sxe, 0x54),
			 tegra_vde_readl(vde, vde->sxe, 0x58),
			 tegra_vde_readl(vde, vde->sxe, 0x5c),
			 tegra_vde_readl(vde, vde->mce, 0x10));
		for (tb = 0; tb < 4; tb++)
			for (r = 0; r < 2; r++)
				dev_info(vde->dev, "listlog t%u r%u v=%08x a=%08x\n",
					 tb, r, t[0x20 * tb + r * 2],
					 t[0x20 * tb + r * 2 + 1]);
	}

	if (!(dpb_frames[0].flags & FLAG_B_FRAME))
		return;

	if (with_earlier_poc_nb >= ref_frames_nb)
		return;

	with_later_poc_nb = ref_frames_nb - with_earlier_poc_nb;

	trace_vde_ref_l1(with_later_poc_nb, with_earlier_poc_nb);

	for (i = 0, k = with_earlier_poc_nb; i < with_later_poc_nb; i++, k++) {
		frame = &dpb_frames[k + 1];

		aux_addr = frame->aux_addr;

		value  = frame->slot << 26;
		value |= (VDE_T124_PARAM(vde, vde_refb25, 1) ? 1 : !(frame->flags & FLAG_B_FRAME)) << 25;
		value |= !(frame->flags & FLAG_LONG_TERM) << 24;
		value |= READ_ONCE(vde_pocrow) ?
			 (frame->top_poc & 0x3ffff) : frame->frame_num;

		tegra_vde_setup_iram_entry(vde, 2, i, value, aux_addr);
	}

	for (k = 0; i < ref_frames_nb; i++, k++) {
		frame = &dpb_frames[k + 1];

		aux_addr = frame->aux_addr;

		value  = frame->slot << 26;
		value |= (VDE_T124_PARAM(vde, vde_refb25, 1) ? 1 : !(frame->flags & FLAG_B_FRAME)) << 25;
		value |= !(frame->flags & FLAG_LONG_TERM) << 24;
		value |= READ_ONCE(vde_pocrow) ?
			 (frame->top_poc & 0x3ffff) : frame->frame_num;

		tegra_vde_setup_iram_entry(vde, 2, i, value, aux_addr);
	}
}

static void tegra_vde_program_sxe(struct tegra_vde *vde,
				  struct tegra_vde_h264_decoder_ctx *ctx,
				  struct tegra_video_frame *dpb_frames,
				  dma_addr_t bitstream_data_addr,
				  size_t bitstream_data_size)
{
	u32 value;

	value = 0x00800005;
	value |= ctx->pic_width_in_mbs << 11;
	value |= ctx->pic_height_in_mbs << 3;

	tegra_vde_writel(vde, value, vde->sxe, 0x10);

	value = (ctx->high_profile ? 2 : !ctx->baseline_profile) << 17;
	value |= !!ctx->direct_8x8_inference_flag << 23;
	value |= !!ctx->delta_pic_order_always_zero_flag << 12;
	value |= ctx->level_idc << 13;
	value |= ctx->log2_max_pic_order_cnt_lsb << 7;
	value |= ctx->pic_order_cnt_type << 5;
	value |= ctx->log2_max_frame_num;

	tegra_vde_writel(vde, value, vde->sxe, 0x40);

	value = ctx->pic_init_qp << 25;
	value |= !!(ctx->deblocking_filter_control_present_flag) << 2;
	value |= !!ctx->pic_order_present_flag;

	tegra_vde_writel(vde, value, vde->sxe, 0x44);

	value = ctx->chroma_qp_index_offset;
	value |= ctx->num_ref_idx_l0_active_minus1 << 5;
	value |= ctx->num_ref_idx_l1_active_minus1 << 10;
	value |= !!ctx->constrained_intra_pred_flag << 15;
	value |= (ctx->entropy_coding_mode_flag & 1) << 20;
	value |= (ctx->transform_8x8_mode_flag & 1) << 21;
	value |= (ctx->second_chroma_qp_index_offset & 0x1f) << 22;
	if (VDE_T124_PARAM(vde, vde_wbipred, 1))
		value |= (ctx->weighted_pred_flag & 1) << 17 |
			 (ctx->weighted_bipred_idc & 3) << 18;

	tegra_vde_writel(vde, value, vde->sxe, 0x48);

	value = 0x0C000000;
	value |= !!(dpb_frames[0].flags & FLAG_B_FRAME) << 24;
	if (ctx->sxe4c >= 0)
		value = (value & ~0x0f000000) |
			(((u32)ctx->sxe4c & 0xf) << 24);

	tegra_vde_writel(vde, value, vde->sxe, 0x4C);

	if (READ_ONCE(vde_cabac_en)) {
		/* Vendor slice setup: SLC_CONFIG slice type in 18:16,
		 * slice index+1 in the low byte; CABAC_INIT_IDC/PPS_ID are 0
		 * for a single-PPS I-slice (ghidra-other-paths.log:223).
		 * BSEV+0xa4 bit0 = CODING_MODE CABAC; CBC VRAM_ADDR 0x1020.
		 */
		tegra_vde_writel(vde, 1 | ((ctx->slice_type & 7) << 16),
				 vde->sxe, 0x64);
		tegra_vde_writel(vde, (ctx->entropy_coding_mode_flag & 1) |
				 (ctx->transform_8x8_mode_flag & 1) << 3 |
				 !!ctx->scaling << 2,
				 vde->bsev, 0xa4);
		if (vde->cbc)
			tegra_vde_writel(vde, 0x00001020, vde->cbc, 0x00);
	}

	value = 0x03800000;
	value |= bitstream_data_size & GENMASK(19, 15);

	tegra_vde_writel(vde, value, vde->sxe, 0x68);

	tegra_vde_writel(vde, bitstream_data_addr, vde->sxe, 0x6C);
	if (READ_ONCE(vde_sxe78) >= 0)
		tegra_vde_writel(vde, (u32)READ_ONCE(vde_sxe78), vde->sxe, 0x78);

	if (vde->soc->supports_ref_pic_marking)
		tegra_vde_writel(vde, vde->secure_bo->dma_addr, vde->sxe, 0x7c);
}

static int tegra_vde_setup_hw_context(struct tegra_vde *vde,
				      struct tegra_vde_h264_decoder_ctx *ctx,
				      struct tegra_video_frame *dpb_frames,
				      dma_addr_t bitstream_data_addr,
				      size_t bitstream_data_size,
				      unsigned int macroblocks_nb)
{
	struct device *dev = vde->dev;
	u32 value;
	int err;

	tegra_vde_set_bits(vde, 0x000A, vde->sxe, 0xF0);
	tegra_vde_set_bits(vde, 0x000B, vde->bsev, CMDQUE_CONTROL);
	tegra_vde_set_bits(vde, 0x8002, vde->mbe, 0x50);
	tegra_vde_set_bits(vde, 0x000A, vde->mbe, 0xA0);
	tegra_vde_set_bits(vde, 0x000A, vde->ppe, 0x14);
	tegra_vde_set_bits(vde, 0x000A, vde->ppe, 0x28);

	if (READ_ONCE(vde_ppeinit)) {
		u32 ppe_st = 0;
		unsigned int ppe_wait;

		tegra_vde_writel(vde, 0x00000020, vde->ppe, 0x08);
		tegra_vde_writel(vde, 0x00000003, vde->ppe, 0x00);
		for (ppe_wait = 0; ppe_wait < 0x400; ppe_wait++) {
			ppe_st = tegra_vde_readl(vde, vde->ppe, 0x00);
			if (!(ppe_st & 0x10))
				break;
			udelay(1);
		}
		value = tegra_vde_readl(vde, vde->ppe, 0x0c);
		tegra_vde_writel(vde, value | 0x1, vde->ppe, 0x0c);
		tegra_vde_writel(vde, 0x00000003, vde->ppe, 0x40);
		dev_info_ratelimited(dev,
			"research ppeinit st=%08x wait=%u cfg=%08x pp40=%08x\n",
			ppe_st, ppe_wait,
			tegra_vde_readl(vde, vde->ppe, 0x0c),
			tegra_vde_readl(vde, vde->ppe, 0x40));
	}
	tegra_vde_set_bits(vde, 0x0A00, vde->mce, 0x08);
	tegra_vde_set_bits(vde, 0x000A, vde->tfe, 0x00);
	tegra_vde_set_bits(vde, 0x0005, vde->vdma, 0x04);

	tegra_vde_writel(vde, 0x00000000, vde->vdma, 0x1C);
	tegra_vde_writel(vde, 0x00000000, vde->vdma, 0x00);
	tegra_vde_writel(vde, 0x00000007, vde->vdma, 0x04);
	tegra_vde_writel(vde, 0x00000007, vde->frameid, 0x200);
	tegra_vde_writel(vde, vde_tfe4_ov >= 0 ? (u32)vde_tfe4_ov : 0x00000005, vde->tfe, 0x04);
	if (vde_vdma1c_ov >= 0)
		tegra_vde_writel(vde, (u32)vde_vdma1c_ov, vde->vdma, 0x1C);
	tegra_vde_writel(vde, 0x00000000, vde->mbe, 0x84);
	tegra_vde_writel(vde, 0x00000010, vde->sxe, 0x08);
	if (vde_slcmap) {
		u32 n = (macroblocks_nb + 7) >> 3;

		tegra_vde_writel(vde, (0x1000 - n) & ~3u, vde->sxe, 0x54);
	} else {
		tegra_vde_writel(vde, 0x00000150, vde->sxe, 0x54);
	}
	tegra_vde_writel(vde, (vde_vram124 & 4) ? 0x00001820 : 0x0000054C, vde->sxe, 0x58);
	tegra_vde_writel(vde, (vde_vram124 & 1) ? 0x00003620 : 0x00000E34, vde->sxe, 0x5C);
	tegra_vde_writel(vde, (vde_vram124 & 2) ? 0x1C201C20 : 0x063C063C, vde->mce, 0x10);
	if ((vde_vram124 & 1) && READ_ONCE(vde_vendorbases)) {
		/* Vendor H.264 ucode: SXE 0x70 META 0x1000, SXE 0x74 weight
		 * 0x3720, CBC_VRAM_ADDR 0x1020 (ghidra-ucode.log:498-502).
		 */
		tegra_vde_writel(vde, 0x00001000, vde->sxe, 0x70);
		tegra_vde_writel(vde, 0x00003720, vde->sxe, 0x74);
		if (vde->cbc)
			tegra_vde_writel(vde, 0x00001020, vde->cbc, 0x00);
	}
	if (READ_ONCE(vde_cbc_dump) && vde->cbc) {
		static bool cbc_logged;

		if (!cbc_logged) {
			dev_info(vde->dev,
				 "cbcdump %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
				 tegra_vde_readl(vde, vde->cbc, 0x00),
				 tegra_vde_readl(vde, vde->cbc, 0x04),
				 tegra_vde_readl(vde, vde->cbc, 0x08),
				 tegra_vde_readl(vde, vde->cbc, 0x0c),
				 tegra_vde_readl(vde, vde->cbc, 0x10),
				 tegra_vde_readl(vde, vde->cbc, 0x14),
				 tegra_vde_readl(vde, vde->cbc, 0x18),
				 tegra_vde_readl(vde, vde->cbc, 0x1c),
				 tegra_vde_readl(vde, vde->cbc, 0x20));
			dev_info(vde->dev, "cbcdump2 sxe48=%08x bseva4=%08x\n",
				 tegra_vde_readl(vde, vde->sxe, 0x48),
				 tegra_vde_readl(vde, vde->bsev, 0xa4));
			cbc_logged = true;
		}
	}
	tegra_vde_writel(vde, 0x0003FC00, vde->bsev, INTR_STATUS);
	if (READ_ONCE(vde_bsecfg))
		tegra_vde_writel(vde, READ_ONCE(vde_bsecfg), vde->bsev, BSE_CONFIG);
	else
		tegra_vde_writel(vde, 0x0000150D, vde->bsev, BSE_CONFIG);
	tegra_vde_writel(vde, 0x00000100, vde->bsev, BSE_INT_ENB);
	tegra_vde_writel(vde, (vde_vram124 & 8) ? 0x00001020 : 0x00000000, vde->bsev, 0x98);
	tegra_vde_writel(vde, (vde_vram124 & 8) ? 0x00001020 : 0x00000060, vde->bsev, 0x9C);

	memset(vde->iram + 128, 0, macroblocks_nb / 2);


	tegra_setup_frameidx(vde, dpb_frames, ctx->dpb_frames_nb,
			     ctx->pic_width_in_mbs, ctx->pic_height_in_mbs,
			     ctx->frameid0_bit31, ctx->ref_bit31,
			     ctx->frameid_sentinel, ctx->fillref, ctx->fillmask);

	tegra_vde_orfix_slots(vde, dpb_frames, ctx->dpb_frames_nb,
			      ctx->pic_width_in_mbs, ctx->pic_height_in_mbs);

	{
		int off = READ_ONCE(vde_pokeoff);

		if (off >= 0 && off < 0x800 && !(off & 3) && ctx->dpb_frames_nb > 1) {
			u32 rcr = dpb_frames[1].cr_addr >> 8;
			u32 v = READ_ONCE(vde_pokeval);
			unsigned int src = READ_ONCE(vde_pokesrc);

			if (src == 1)
				v = rcr;
			else if (src == 2)
				v = (v & ~0xffu) | (rcr & 0xff);
			tegra_vde_writel(vde, v, vde->frameid, off);
			dev_info(vde->dev, "research poke frameid+%03x=%08x rd=%08x\n",
				 off, v, tegra_vde_readl(vde, vde->frameid, off));
		}
	}

	if (ctx->frameid_log >= 2)
		tegra_vde_dump_frameid(vde);

	tegra_vde_setup_iram_tables(vde, dpb_frames,
				    ctx->dpb_frames_nb - 1,
				    ctx->dpb_ref_frames_with_earlier_poc_nb);

	if (ctx->frameid_log >= 3)
		dev_info(vde->dev, "IRAM L0: %08x %08x %08x %08x | L1: %08x %08x\n",
			 vde->iram[0], vde->iram[1], vde->iram[2], vde->iram[3],
			 vde->iram[0x40], vde->iram[0x41]);

	/*
	 * The IRAM mapping is write-combine, ensure that CPU buffers have
	 * been flushed at this point.
	 */
	if (vde_vdma0_ov >= 0)
		tegra_vde_writel(vde, (u32)vde_vdma0_ov, vde->vdma, 0x00);

	if (vde->iram_dram)
		flush_dcache_page(virt_to_page(vde->iram));
	/*
	 * flush_dcache_page() does not write back on VIPT non-aliasing
	 * caches (Cortex-A15): hand the CPU-written tables to the device.
	 */
	if (vde_listsync && vde->iram_dram &&
	    vde->iram_dram_dma != DMA_MAPPING_ERROR)
		dma_sync_single_for_device(vde->dev, vde->iram_dram_dma, SZ_4K,
					   DMA_TO_DEVICE);
	if (vde_listclean && vde->iram_dram)
		__cpuc_flush_dcache_area(vde->iram_dram, SZ_4K);

	if (ctx->scaling && vde->iram_dram)
		tegra_vde_fill_scaling(vde, ctx->scaling);

	wmb();

	tegra_vde_writel(vde, 0x00000000, vde->bsev, 0x8C);
	tegra_vde_writel(vde, bitstream_data_addr + bitstream_data_size,
			 vde->bsev, 0x54);

	vde->bitstream_data_addr = bitstream_data_addr;

	value = ctx->pic_width_in_mbs << 11 | ctx->pic_height_in_mbs << 3;

	tegra_vde_writel(vde, value, vde->bsev, 0x88);

	err = tegra_vde_wait_bsev(vde, false);
	if (err)
		return err;

	if (vde_slcmap) {
		u32 n = (macroblocks_nb + 7) >> 3;
		u32 base = (0x1000 - n) & ~3u;

		/* vendor FUN_00000830(base, n): two-word VRAM clear */
		err = tegra_vde_push_to_bsev_icmdqueue(vde, 0x84000000 | (n << 12) | (base & 0xfff), false);
		if (!err)
			err = tegra_vde_push_to_bsev_icmdqueue(vde, base & 0x3fff, true);
		if (err)
			return err;
	} else {
	err = tegra_vde_push_to_bsev_icmdqueue(vde, 0x800003FC, false);
	if (err)
		return err;

	value = 0x01500000;
	value |= ((vde->iram_lists_addr + 512) >> 2) & 0xFFFF;

	err = tegra_vde_push_to_bsev_icmdqueue(vde, value, true);
	if (err)
		return err;
	}

	if (vde_mbclear) {
		/* vendor FUN_00000830(0x1820, 0x400): two-word VRAM clear */
		err = tegra_vde_push_to_bsev_icmdqueue(vde, 0x84000000 | (0x400 << 12) | (0x1820 & 0xfff), false);
		if (!err)
			err = tegra_vde_push_to_bsev_icmdqueue(vde, 0x1820 & 0x3fff, true);
	} else {
		err = tegra_vde_push_to_bsev_icmdqueue(vde, (vde_vram124 & 4) ? 0x840F1820 : 0x840F054C, false);
	}
	if (err)
		return err;

	if (vde_bsevlog)
		dev_info(vde->dev, "bsevlog lists: window iova=0 phys=%pa iram_lists_addr=%#x listdma=%u vram124=%#x\n",
			 &vde->iram_dram_phys, vde->iram_lists_addr, vde_listdma, vde_vram124);
	vde_bsev_hist_n = 0;
	if (vde_listdma && vde->iram_dram) {
		u32 dst = (vde_vram124 & 1) ? 0x3620 : 0x0E34;
		u32 len = (vde_vram124 & 16) ? 0x100 : 0x80;

		/* vendor FUN_00000868, non-IRAM source form */
		err = tegra_vde_push_to_bsev_icmdqueue(vde,
			0x88000000 | (len << 12) | (dst & 0xfff), false);
	} else {
		err = tegra_vde_push_to_bsev_icmdqueue(vde, (vde_vram124 & 16) ? 0x80000100 : 0x80000080, false);
	}
	if (err)
		return err;

	value = ((vde_vram124 & 1) ? 0x36200000 : 0x0E340000) |
		((vde->iram_lists_addr >> 2) & 0xFFFF);
	if (vde_listdma && vde->iram_dram)
		value = (vde->iram_lists_addr & ~3u) |
		((((vde_vram124 & 1) ? 0x3620 : 0x0E34) >> 12) & 3);

	err = tegra_vde_push_to_bsev_icmdqueue(vde, value, true);
	if (err)
		return err;

	if (ctx->scaling && vde->iram_dram) {
		/* vendor FUN_868(0x38B4, blk, 0x40) DRAM form + FUN_1304 */
		err = tegra_vde_push_to_bsev_icmdqueue(vde,
			0x88000000 | (0x40 << 12) | (VDE_SCALING_VRAM & 0xfff), false);
		if (!err)
			err = tegra_vde_push_to_bsev_icmdqueue(vde,
				VDE_SCALING_DRAM | ((VDE_SCALING_VRAM >> 12) & 3), true);
		if (!err)
			err = tegra_vde_push_to_bsev_icmdqueue(vde,
				0x54000000 | 2 << 24 | 1 << 23 | (VDE_SCALING_VRAM * 4), true);
		if (err)
			return err;
	}

	if (vde_bsevlog) {
		u32 st0 = tegra_vde_readl(vde, vde->bsev, INTR_STATUS);

		dev_info(vde->dev, "listdelay: after upload INTR_STATUS=%08x DMA_BUSY=%u MEMDMA_BUSY=%u\n",
			 st0, !!(st0 & BIT(9)), !!(st0 & BIT(23)));
	}
	if (vde_listdelay)
		usleep_range(vde_listdelay, vde_listdelay + 100);

	if (vde_listwait) {
		u32 st;

		if (readl_relaxed_poll_timeout(vde->bsev + INTR_STATUS, st,
					       (st & 0x00800018) == 0x18, 1, 1000))
			dev_info(vde->dev, "listwait: not idle, INTR_STATUS=%08x\n", st);
	}

	if (!READ_ONCE(vde_orderv))
		tegra_vde_program_sxe(vde, ctx, dpb_frames, bitstream_data_addr,
				      bitstream_data_size);

	value = 0x10000005;
	value |= ctx->pic_width_in_mbs << 11;
	value |= ctx->pic_height_in_mbs << 3;

	tegra_vde_writel(vde, value, vde->mbe, 0x80);

	value = 0x26800000;
	value |= ctx->level_idc << 4;
	value |= !ctx->baseline_profile << 1;
	value |= !!ctx->direct_8x8_inference_flag;
	if (VDE_T124_PARAM(vde, vde_wbipred, 1))
		value |= (ctx->weighted_pred_flag & 1) << 15 |
			 (ctx->weighted_bipred_idc & 3) << 13;

	tegra_vde_writel(vde, value, vde->mbe, 0x80);

	tegra_vde_writel(vde, 0xF4000001, vde->mbe, 0x80);
	tegra_vde_writel(vde, 0x20000000, vde->mbe, 0x80);
	tegra_vde_writel(vde, 0xF4000101, vde->mbe, 0x80);

	value = 0x20000000;
	value |= ctx->chroma_qp_index_offset << 8;

	tegra_vde_writel(vde, value, vde->mbe, 0x80);

	if (READ_ONCE(vde_mbeseq))
		err = tegra_vde_setup_mbe_vendor_seq(vde, dpb_frames,
						     ctx->dpb_frames_nb - 1,
						     ctx->pic_width_in_mbs);
	else
		err = tegra_vde_setup_mbe_frame_idx(vde,
						    ctx->dpb_frames_nb - 1,
						    ctx->pic_order_cnt_type == 0 || ctx->mbeforce,
						    ctx->pic_width_in_mbs);
	if (err) {
		dev_err(dev, "MBE frames setup failed %d\n", err);
		return err;
	}

	tegra_vde_mbe_set_0xa_reg(vde, 0, vde_a0val ? vde_a0val : 0x000009FC);
	if (ctx->a2mode == 3 && vde->a2_list) {
		u32 *list = vde->a2_list;
		unsigned int i;

		for (i = 0; i < 32; i++)
			list[i] = 0xFC000000;
		if (ctx->dpb_frames_nb > 1) {
			list[0] = 0x07000000 |
				  (dpb_frames[1].frame_num & 0xffff);
			list[1] = dpb_frames[1].aux_addr;
		}
		wmb();
		tegra_vde_mbe_set_0xa_reg(vde, 2, (u32)vde->a2_list_addr);
	} else if (ctx->a2mode == 1 && ctx->dpb_frames_nb > 1)
		tegra_vde_mbe_set_0xa_reg(vde, 2, dpb_frames[1].aux_addr);
	else if (ctx->a2mode == 2)
		tegra_vde_mbe_set_0xa_reg(vde, 2, dpb_frames[0].aux_addr);
	else if (ctx->a2mode == 4 && vde->a2_list) {
		memset(vde->a2_list, 0, vde->a2_list_size);
		wmb();
		tegra_vde_mbe_set_0xa_reg(vde, 2, (u32)vde->a2_list_addr);
	} else
		tegra_vde_mbe_set_0xa_reg(vde, 2, 0x61DEAD00);
	if (!READ_ONCE(vde_colvendor) &&
	    (READ_ONCE(vde_a4scratch) || READ_ONCE(vde_a6scratch)) &&
	    vde->c4_bo &&
	    (size_t)macroblocks_nb * 0xc0 <= vde->c4_bo->size) {
		tegra_vde_zero_bo(vde->c4_bo,
				  (size_t)macroblocks_nb * 0xc0);
		wmb();
	}
	if (READ_ONCE(vde_a4scratch) && vde->c4_bo &&
	    (size_t)macroblocks_nb * 0xc0 <= vde->c4_bo->size)
		tegra_vde_mbe_set_0xa_reg(vde, 4, (u32)vde->c4_bo->dma_addr);
	else
		tegra_vde_mbe_set_0xa_reg(vde, 4, vde_a4val ? vde_a4val : 0x62DEAD00);
	if (READ_ONCE(vde_a6scratch) && vde->c4_bo &&
	    (size_t)macroblocks_nb * 0xc0 <= vde->c4_bo->size)
		tegra_vde_mbe_set_0xa_reg(vde, 6, (u32)vde->c4_bo->dma_addr +
					  macroblocks_nb * 0x60);
	else
		tegra_vde_mbe_set_0xa_reg(vde, 6, vde_a6val ? vde_a6val : 0x63DEAD00);
	if (READ_ONCE(vde_colvendor) && vde->c4_bo &&
	    (size_t)macroblocks_nb * 0xc0 <= vde->c4_bo->size) {
		u32 c4 = (u32)vde->c4_bo->dma_addr;
		u32 c4b = c4 + macroblocks_nb * 0x60;
		bool bfr = dpb_frames[0].flags & FLAG_B_FRAME;

		tegra_vde_mbe_set_0xa_reg(vde, 4,
			(bfr && READ_ONCE(vde_colvendor) == 2) ? c4b : c4);
		tegra_vde_mbe_set_0xa_reg(vde, 6, c4b);
	}
	if (READ_ONCE(vde_a2bcol) && (dpb_frames[0].flags & FLAG_B_FRAME)) {
		unsigned int col = ctx->dpb_ref_frames_with_earlier_poc_nb + 1;

		if (READ_ONCE(vde_a2bcol) == 2)
			tegra_vde_mbe_set_0xa_reg(vde, 2, dpb_frames[0].aux_addr);
		else if (col < ctx->dpb_frames_nb)
			tegra_vde_mbe_set_0xa_reg(vde, 2, dpb_frames[col].aux_addr);
	}
	tegra_vde_mbe_set_0xa_reg(vde, 8, dpb_frames[0].aux_addr);

	if (ctx->ccidx >= 0)
		tegra_vde_writel(vde, 0xCC000000 | (ctx->ccidx & 0x3f) | 0x00ffffc0,
				 vde->mbe, 0x80);

	value = 0xFC000000;
	value |= !!(dpb_frames[0].flags & FLAG_B_FRAME) << 2;

	if (!ctx->baseline_profile)
		value |= !!(dpb_frames[0].flags & FLAG_REFERENCE) << 1;

	value |= READ_ONCE(vde_fcbits) & 0xff;
	if (READ_ONCE(vde_colvendor) && vde->c4_bo)
		value |= (dpb_frames[0].flags & FLAG_B_FRAME) ? 0x01 : 0x10;

	tegra_vde_writel(vde, value, vde->mbe, 0x80);

	err = tegra_vde_wait_mbe(vde);
	if (err) {
		dev_err(dev, "MBE programming failed %d\n", err);
		return err;
	}

	if (READ_ONCE(vde_orderv))
		tegra_vde_program_sxe(vde, ctx, dpb_frames, bitstream_data_addr,
				      bitstream_data_size);

	return 0;
}

static void tegra_vde_decode_frame(struct tegra_vde *vde,
				   unsigned int macroblocks_nb)
{
	reinit_completion(&vde->decode_completion);

	if (READ_ONCE(vde_kickflush)) {
		tegra_vde_readl(vde, vde->sxe, 0x00);
		usleep_range(vde_kickflush, vde_kickflush + 100);
	}
	tegra_vde_writel(vde, 0x00000001, vde->bsev, 0x8C);
	if (READ_ONCE(vde_kickdelay))
		usleep_range(vde_kickdelay, vde_kickdelay + 100);
	tegra_vde_writel(vde, 0x20000000 | (macroblocks_nb - 1),
			 vde->sxe, 0x00);
}

static int tegra_vde_validate_h264_ctx(struct device *dev,
				       struct tegra_vde_h264_decoder_ctx *ctx)
{
	if (ctx->dpb_frames_nb == 0 || ctx->dpb_frames_nb > 17) {
		dev_err(dev, "Bad DPB size %u\n", ctx->dpb_frames_nb);
		return -EINVAL;
	}

	if (ctx->level_idc > 15) {
		dev_err(dev, "Bad level value %u\n", ctx->level_idc);
		return -EINVAL;
	}

	if (ctx->pic_init_qp > 52) {
		dev_err(dev, "Bad pic_init_qp value %u\n", ctx->pic_init_qp);
		return -EINVAL;
	}

	if (ctx->log2_max_pic_order_cnt_lsb > 16) {
		dev_err(dev, "Bad log2_max_pic_order_cnt_lsb value %u\n",
			ctx->log2_max_pic_order_cnt_lsb);
		return -EINVAL;
	}

	if (ctx->log2_max_frame_num > 16) {
		dev_err(dev, "Bad log2_max_frame_num value %u\n",
			ctx->log2_max_frame_num);
		return -EINVAL;
	}

	if (ctx->chroma_qp_index_offset > 31) {
		dev_err(dev, "Bad chroma_qp_index_offset value %u\n",
			ctx->chroma_qp_index_offset);
		return -EINVAL;
	}

	if (ctx->pic_order_cnt_type > 2) {
		dev_err(dev, "Bad pic_order_cnt_type value %u\n",
			ctx->pic_order_cnt_type);
		return -EINVAL;
	}

	if (ctx->num_ref_idx_l0_active_minus1 > 15) {
		dev_err(dev, "Bad num_ref_idx_l0_active_minus1 value %u\n",
			ctx->num_ref_idx_l0_active_minus1);
		return -EINVAL;
	}

	if (ctx->num_ref_idx_l1_active_minus1 > 15) {
		dev_err(dev, "Bad num_ref_idx_l1_active_minus1 value %u\n",
			ctx->num_ref_idx_l1_active_minus1);
		return -EINVAL;
	}

	if (!ctx->pic_width_in_mbs || ctx->pic_width_in_mbs > 127) {
		dev_err(dev, "Bad pic_width_in_mbs value %u\n",
			ctx->pic_width_in_mbs);
		return -EINVAL;
	}

	if (!ctx->pic_height_in_mbs || ctx->pic_height_in_mbs > 127) {
		dev_err(dev, "Bad pic_height_in_mbs value %u\n",
			ctx->pic_height_in_mbs);
		return -EINVAL;
	}

	return 0;
}

static int tegra_vde_decode_begin(struct tegra_vde *vde,
				  struct tegra_vde_h264_decoder_ctx *ctx,
				  struct tegra_video_frame *dpb_frames,
				  dma_addr_t bitstream_data_addr,
				  size_t bitstream_data_size)
{
	struct device *dev = vde->dev;
	unsigned int macroblocks_nb;
	int err;

	if (READ_ONCE(vde_smmuflush) && vde->domain)
		iommu_flush_iotlb_all(vde->domain);

	/* Snapshot once so a sysfs update cannot bypass validation mid-frame. */
	ctx->frameid0_bit31 = vde->soc->has_second_frame_ptrs ?
			     READ_ONCE(vde_frameid0_bit31) : -1;
	ctx->ref_bit31 = vde->soc->has_second_frame_ptrs ?
			 READ_ONCE(vde_ref_bit31) : -1;
	ctx->frameid_sentinel = READ_ONCE(vde_frameid_sentinel);
	ctx->frameid_log = READ_ONCE(vde_frameid_log);
	ctx->fillref = READ_ONCE(vde_fillref);
	ctx->mbeforce = READ_ONCE(vde_mbeforce);
	ctx->fillmask = READ_ONCE(vde_fillmask);
	ctx->fillsrc = READ_ONCE(vde_fillsrc);
	if (READ_ONCE(vde_cabac_en) && !ctx->fillref) {
		/* CABAC read-ahead touches unused FRAMEID slots; give them a
		 * valid surface instead of the 0x6CDEAD00 sentinel.
		 */
		ctx->fillref = 17;
		ctx->fillmask = 7;
	}
	ctx->botoff = READ_ONCE(vde_botoff);
	ctx->botref = READ_ONCE(vde_botref);
	ctx->mhref = READ_ONCE(vde_mhref);
	ctx->a2mode = READ_ONCE(vde_a2mode);
	ctx->term = READ_ONCE(vde_term);
	ctx->ccidx = READ_ONCE(vde_ccidx);
	ctx->fill31 = READ_ONCE(vde_fill31);
	ctx->refidx = READ_ONCE(vde_refidx);
	ctx->sxe4c = READ_ONCE(vde_sxe4c);
	ctx->refrow = READ_ONCE(vde_refrow);
	ctx->fillbase = READ_ONCE(vde_fillbase);
	ctx->fillstep = READ_ONCE(vde_fillstep);
	ctx->nslots = READ_ONCE(vde_nslots);
	if (ctx->nslots != 17 && ctx->nslots != 20) {
		dev_err_ratelimited(dev, "Invalid nslots=%u (expected 17 or 20)\n", ctx->nslots);
		return -EINVAL;
	}
	if (ctx->frameid0_bit31 < -1 || ctx->frameid0_bit31 > 1 ||
	    ctx->ref_bit31 < -1 || ctx->ref_bit31 > 1) {
		dev_err_ratelimited(dev, "Invalid fid31=%d fid31_ref=%d (expected -1, 0 or 1)\n",
				    ctx->frameid0_bit31, ctx->ref_bit31);
		return -EINVAL;
	}
	if (ctx->frameid0_bit31 >= 0 || ctx->ref_bit31 >= 0 || ctx->frameid_log)
		dev_info_ratelimited(dev,
			"research fid31=%d/%d sent=%u log=%u dpb=%u refs=%u "
			"out Y=%pad Cb=%pad Cr=%pad aux=%pad\n",
			ctx->frameid0_bit31, ctx->ref_bit31,
			ctx->frameid_sentinel, ctx->frameid_log,
			ctx->dpb_frames_nb, ctx->dpb_frames_nb - 1,
			&dpb_frames[0].y_addr, &dpb_frames[0].cb_addr,
			&dpb_frames[0].cr_addr, &dpb_frames[0].aux_addr);

	err = pm_runtime_resume_and_get(dev);
	if (err < 0)
		goto unlock;

	if (READ_ONCE(vde_postresume))
		usleep_range(READ_ONCE(vde_postresume),
			     READ_ONCE(vde_postresume) + 100);

	if (READ_ONCE(vde_clk_hz)) {
		long rate = clk_set_rate(vde->clk, READ_ONCE(vde_clk_hz));

		if (rate < 0)
			dev_warn(dev, "clk_set_rate(%u) failed: %ld\n",
				 READ_ONCE(vde_clk_hz), rate);
	}

	if (READ_ONCE(vde_clk_env)) {
		static bool env_logged;
		unsigned int env = READ_ONCE(vde_clk_env);
		const char *pname = env == 1 ? "pll_c2" :
				    env == 2 ? "pll_c3" : "pll_c";
		struct clk *pc = clk_get_sys(NULL, pname);

		if (!IS_ERR_OR_NULL(pc)) {
			int pe = clk_set_parent(vde->clk, pc);

			clk_put(pc);
			if (pe && !env_logged)
				dev_warn(dev, "clk_env: set_parent(%s) = %d\n",
					 pname, pe);
		} else if (!env_logged) {
			dev_warn(dev, "clk_env: parent %s not found\n", pname);
		}
		clk_set_rate(vde->clk, 480000000);
		if (!env_logged) {
			dev_info(dev, "clk_env: rate readback %lu Hz\n",
				 clk_get_rate(vde->clk));
			env_logged = true;
		}
	}

	if (READ_ONCE(vde_la_profile))
		tegra_vde_program_vde_la(READ_ONCE(vde_la_profile));

	/*
	 * We rely on the VDE registers reset value, otherwise VDE
	 * causes bus lockup.
	 */
	err = reset_control_assert(vde->rst_mc);
	if (err) {
		dev_err(dev, "DEC start: Failed to assert MC reset: %d\n",
			err);
		goto put_runtime_pm;
	}

	err = reset_control_reset(vde->rst_bsev);
	if (err) {
		dev_err(dev, "DEC start: Failed to reset BSEV: %d\n", err);
		goto put_runtime_pm;
	}

	err = reset_control_reset(vde->rst);
	if (err) {
		dev_err(dev, "DEC start: Failed to reset HW: %d\n", err);
		goto put_runtime_pm;
	}

	err = reset_control_deassert(vde->rst_mc);
	if (err) {
		dev_err(dev, "DEC start: Failed to deassert MC reset: %d\n",
			err);
		goto put_runtime_pm;
	}

	macroblocks_nb = ctx->pic_width_in_mbs * ctx->pic_height_in_mbs;

	err = tegra_vde_setup_hw_context(vde, ctx, dpb_frames,
					 bitstream_data_addr,
					 bitstream_data_size,
					 macroblocks_nb);
	if (err)
		goto put_runtime_pm;

	if (READ_ONCE(vde_auxpoison) && (dpb_frames[0].flags & FLAG_B_FRAME)) {
		unsigned int col = ctx->dpb_ref_frames_with_earlier_poc_nb + 1;

		if (col < ctx->dpb_frames_nb && dpb_frames[col].aux_vaddr &&
		    (size_t)macroblocks_nb * 64 <= dpb_frames[col].aux_size) {
			memset(dpb_frames[col].aux_vaddr,
			       READ_ONCE(vde_auxpoison) == 2 ? 0xff : 0x00,
			       (size_t)macroblocks_nb * 64);
			wmb();
		}
	}
	vde->dbg_frames_nb = ctx->dpb_frames_nb;
	vde->dbg_mbs = macroblocks_nb;
	tegra_vde_decode_frame(vde, macroblocks_nb);

	return 0;

put_runtime_pm:
	pm_runtime_put_autosuspend(dev);

unlock:
	return err;
}

static void tegra_vde_decode_abort(struct tegra_vde *vde)
{
	struct device *dev = vde->dev;
	int err;

	/*
	 * At first reset memory client to avoid resetting VDE HW in the
	 * middle of DMA which could result into memory corruption or hang
	 * the whole system.
	 */
	err = reset_control_assert(vde->rst_mc);
	if (err)
		dev_err(dev, "DEC end: Failed to assert MC reset: %d\n", err);

	err = reset_control_assert(vde->rst);
	if (err)
		dev_err(dev, "DEC end: Failed to assert HW reset: %d\n", err);

	err = reset_control_assert(vde->rst_bsev);
	if (err)
		dev_err(dev, "DEC end: Failed to assert BSEV reset: %d\n", err);

	pm_runtime_put_autosuspend(dev);
}

static void tegra_vde_vram_readback(struct tegra_vde *vde)
{
	static const u32 regions[] = { 0x3620, 0x0E34 };
	unsigned int r, i;
	u32 *w;
	dma_addr_t h;

	if (!vde_vramdump || !vde->iram_dram)
		return;

	for (r = 0; r < ARRAY_SIZE(regions); r++) {
		u32 dst = 0x20000 + r * 0x400;

		memset(vde->iram_dram + dst, 0xa5, 0x400);
		h = dma_map_single(vde->dev, vde->iram_dram + dst, 0x400, DMA_BIDIRECTIONAL);
		dma_unmap_single(vde->dev, h, 0x400, DMA_BIDIRECTIONAL);
		/* vendor helper with flag=1: VRAM -> memory */
		tegra_vde_push_to_bsev_icmdqueue(vde, 0x8A000000 | (0x100 << 12) |
						 (regions[r] & 0xfff), false);
		tegra_vde_push_to_bsev_icmdqueue(vde, dst | ((regions[r] >> 12) & 3), true);
		h = dma_map_single(vde->dev, vde->iram_dram + dst, 0x400, DMA_FROM_DEVICE);
		dma_unmap_single(vde->dev, h, 0x400, DMA_FROM_DEVICE);
		w = vde->iram_dram + dst;
		for (i = 0; i < 64; i += 8)
			dev_info(vde->dev, "vram %04x+%02x: %08x %08x %08x %08x %08x %08x %08x %08x\n",
				 regions[r], i, w[i], w[i + 1], w[i + 2], w[i + 3],
				 w[i + 4], w[i + 5], w[i + 6], w[i + 7]);
	}
	w = vde->iram_dram;
	for (i = 0; i < 16; i += 8)
		dev_info(vde->dev, "srclist +%02x: %08x %08x %08x %08x %08x %08x %08x %08x\n",
			 i, w[i], w[i + 1], w[i + 2], w[i + 3], w[i + 4], w[i + 5],
			 w[i + 6], w[i + 7]);
}

static unsigned int vde_declog;
module_param_named(declog, vde_declog, uint, 0644);
MODULE_PARM_DESC(declog, "research: log MBs parsed / bytes consumed / status after each decode (read-only)");

static unsigned int vde_mcedump;
module_param_named(mcedump, vde_mcedump, uint, 0644);
MODULE_PARM_DESC(mcedump, "research: dump MCE/MBE status registers after each decode (read-only)");

static unsigned int vde_drainms = 20;
module_param_named(drainms, vde_drainms, uint, 0644);
MODULE_PARM_DESC(drainms, "research: drain delay in ms before the post-decode reset (default 20)");

static unsigned int vde_auxdump;
module_param_named(auxdump, vde_auxdump, uint, 0644);
MODULE_PARM_DESC(auxdump, "research: copy the current aux after decode into debugfs tegra_vde_aux (needs auxmap=1)");

#define AUXRING_SZ (4u << 20)

static void tegra_vde_aux_snapshot(struct tegra_vde *vde)
{
	struct tegra_video_frame *f = vde->frames;
	size_t n = (size_t)vde->dbg_mbs * 64, need;
	unsigned int i;
	u32 *w;

	if (!f[0].aux_vaddr || n > f[0].aux_size)
		return;
	if (!vde->aux_ring) {
		vde->aux_ring = vzalloc(AUXRING_SZ);
		if (!vde->aux_ring)
			return;
		vde->aux_blob.data = vde->aux_ring;
		vde->aux_blob.size = 0;
		vde->aux_dentry = debugfs_create_blob("tegra_vde_aux", 0400, NULL,
						      &vde->aux_blob);
	}
	if (vde->dbg_frames_nb == 1 && !(f[0].flags & FLAG_B_FRAME))
		vde->aux_blob.size = 0;	/* restart on an intra picture */
	need = 4 * (4 + 17 * 6 + 1) + n;
	if (vde->aux_blob.size + need > AUXRING_SZ)
		return;
	w = (u32 *)((u8 *)vde->aux_ring + vde->aux_blob.size);
	*w++ = 0x41555844;
	*w++ = vde->dbg_seq++;
	*w++ = vde->dbg_frames_nb;
	*w++ = vde->dbg_mbs;
	for (i = 0; i < 17; i++) {
		bool v = i < vde->dbg_frames_nb;

		*w++ = v ? f[i].slot : 0xff;
		*w++ = v ? f[i].frame_num : 0;
		*w++ = v ? f[i].top_poc : 0;
		*w++ = v ? f[i].bottom_poc : 0;
		*w++ = v ? (u32)f[i].aux_addr : 0;
		*w++ = v ? f[i].flags : 0;
	}
	*w++ = n;
	rmb();
	memcpy(w, f[0].aux_vaddr, n);
	vde->aux_blob.size += need;
}

static int tegra_vde_decode_end(struct tegra_vde *vde)
{
	unsigned int read_bytes, macroblocks_nb;
	struct device *dev = vde->dev;
	dma_addr_t bsev_ptr;
	long time_left;
	int ret;

	time_left = wait_for_completion_interruptible_timeout(
			&vde->decode_completion, msecs_to_jiffies(1000));
	if (time_left < 0) {
		ret = time_left;
	} else if (time_left == 0) {
		bsev_ptr = tegra_vde_readl(vde, vde->bsev, 0x10);
		macroblocks_nb = tegra_vde_readl(vde, vde->sxe, 0xC8) & 0x1FFF;
		read_bytes = bsev_ptr ? bsev_ptr - vde->bitstream_data_addr : 0;

		dev_err(dev, "Decoding failed: read 0x%X bytes, %u macroblocks parsed\n",
			read_bytes, macroblocks_nb);

		ret = -EIO;
	} else {
		ret = 0;
	}

	/*
	 * RESEARCH-ONLY: the frame write-back may still be in flight when the
	 * sync-token interrupt fires.  Give the VDE time to drain before the
	 * MC/HW reset in tegra_vde_decode_abort().
	 */
	if (!ret)
		usleep_range(vde_drainms * 1000, vde_drainms * 1000 + 1000);

	if (!ret && READ_ONCE(vde_auxdump))
		tegra_vde_aux_snapshot(vde);

	if (READ_ONCE(vde_mcedump)) {
		dev_info(vde->dev,
			 "mcedump %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
			 tegra_vde_readl(vde, vde->mce, 0x00),
			 tegra_vde_readl(vde, vde->mce, 0x04),
			 tegra_vde_readl(vde, vde->mce, 0x08),
			 tegra_vde_readl(vde, vde->mce, 0x0c),
			 tegra_vde_readl(vde, vde->mce, 0x10),
			 tegra_vde_readl(vde, vde->mce, 0x14),
			 tegra_vde_readl(vde, vde->mce, 0x18),
			 tegra_vde_readl(vde, vde->mce, 0x1c),
			 tegra_vde_readl(vde, vde->mce, 0x20),
			 tegra_vde_readl(vde, vde->mce, 0x24),
			 tegra_vde_readl(vde, vde->mce, 0x28),
			 tegra_vde_readl(vde, vde->mce, 0x2c),
			 tegra_vde_readl(vde, vde->mce, 0x30),
			 tegra_vde_readl(vde, vde->mce, 0x34),
			 tegra_vde_readl(vde, vde->mce, 0x38),
			 tegra_vde_readl(vde, vde->mce, 0x3c));
		dev_info(vde->dev, "mbedump %08x %08x %08x %08x\n",
			 tegra_vde_readl(vde, vde->mbe, 0x80),
			 tegra_vde_readl(vde, vde->mbe, 0x84),
			 tegra_vde_readl(vde, vde->mbe, 0x88),
			 tegra_vde_readl(vde, vde->mbe, 0x8c));
	}

	if (vde_declog) {
		u32 cur = tegra_vde_readl(vde, vde->bsev, 0x10);

		dev_info(vde->dev,
			 "declog ret=%d mbs=%u consumed=%u end=%u intr=%08x sxe_c8=%08x\n",
			 ret, tegra_vde_readl(vde, vde->sxe, 0xC8) & 0x1FFF,
			 cur ? cur - (u32)vde->bitstream_data_addr : 0,
			 tegra_vde_readl(vde, vde->bsev, 0x54) - (u32)vde->bitstream_data_addr,
			 tegra_vde_readl(vde, vde->bsev, INTR_STATUS),
			 tegra_vde_readl(vde, vde->sxe, 0xC8));
		if (vde_declog >= 2)
			dev_info(vde->dev,
				 "declog slc 60=%08x 64=%08x 78=%08x 80=%08x 90=%08x\n",
				 tegra_vde_readl(vde, vde->sxe, 0x60),
				 tegra_vde_readl(vde, vde->sxe, 0x64),
				 tegra_vde_readl(vde, vde->sxe, 0x78),
				 tegra_vde_readl(vde, vde->sxe, 0x80),
				 tegra_vde_readl(vde, vde->sxe, 0x90));
	}
	tegra_vde_vram_readback(vde);

	tegra_vde_decode_abort(vde);

	return ret;
}

static struct vb2_buffer *get_ref_buf(struct tegra_ctx *ctx,
				      struct vb2_v4l2_buffer *dst,
				      unsigned int dpb_idx)
{
	const struct v4l2_h264_dpb_entry *dpb = ctx->h264.decode_params->dpb;
	struct vb2_queue *cap_q = &ctx->fh.m2m_ctx->cap_q_ctx.q;
	struct vb2_buffer *vb = NULL;

	if (dpb[dpb_idx].flags & V4L2_H264_DPB_ENTRY_FLAG_ACTIVE)
		vb = vb2_find_buffer(cap_q, dpb[dpb_idx].reference_ts);

	/*
	 * If a DPB entry is unused or invalid, address of current destination
	 * buffer is returned.
	 */
	if (!vb)
		return &dst->vb2_buf;

	return vb;
}

static int tegra_vde_validate_vb_size(struct tegra_ctx *ctx,
				      struct vb2_buffer *vb,
				      unsigned int plane_id,
				      size_t min_size)
{
	u64 offset = vb->planes[plane_id].data_offset;
	struct device *dev = ctx->vde->dev;

	if (offset + min_size > vb2_plane_size(vb, plane_id)) {
		dev_err(dev, "Too small plane[%u] size %lu @0x%llX, should be at least %zu\n",
			plane_id, vb2_plane_size(vb, plane_id), offset, min_size);
		return -EINVAL;
	}

	return 0;
}

static int tegra_vde_h264_setup_frame(struct tegra_ctx *ctx,
				      struct tegra_vde_h264_decoder_ctx *h264,
				      struct v4l2_h264_reflist_builder *b,
				      struct vb2_buffer *vb,
				      unsigned int ref_id,
				      unsigned int id)
{
	struct v4l2_pix_format_mplane *pixfmt = &ctx->decoded_fmt.fmt.pix_mp;
	struct tegra_m2m_buffer *tb = vb_to_tegra_buf(vb);
	struct tegra_ctx_h264 *h = &ctx->h264;
	struct tegra_vde *vde = ctx->vde;
	struct device *dev = vde->dev;
	unsigned int cstride, lstride;
	unsigned int flags = 0;
	size_t lsize, csize;
	int err, frame_num;

	lsize = h264->pic_width_in_mbs * 16 * h264->pic_height_in_mbs * 16;
	csize = h264->pic_width_in_mbs *  8 * h264->pic_height_in_mbs *  8;
	lstride = pixfmt->plane_fmt[0].bytesperline;
	cstride = pixfmt->plane_fmt[1].bytesperline;

	err = tegra_vde_validate_vb_size(ctx, vb, 0, lsize);
	if (err)
		return err;

	if (vb->num_planes < 3) {
		/* NV12/NV12M exist only as a detile output */
		if (!READ_ONCE(vde_detile) || !tb->tiled) {
			dev_err(dev, "semi-planar output needs detile\n");
			return -EINVAL;
		}
	} else {
		err = tegra_vde_validate_vb_size(ctx, vb, 1, csize);
		if (err)
			return err;

		err = tegra_vde_validate_vb_size(ctx, vb, 2, csize);
		if (err)
			return err;
	}

	if (!tb->aux || tb->aux->size < csize) {
		dev_err(dev, "Too small aux size %zd, should be at least %zu\n",
			tb->aux ? tb->aux->size : -1, csize);
		return -EINVAL;
	}

	if (id == 0) {
		frame_num = h->decode_params->frame_num;

		if (h->decode_params->nal_ref_idc)
			flags |= FLAG_REFERENCE;
	} else {
		frame_num = VDE_T124_PARAM(vde, vde_rawfn, 2) == 1 ?
			    (int)h->decode_params->dpb[ref_id].frame_num :
			    VDE_T124_PARAM(vde, vde_rawfn, 2) == 2 ?
			    (b->refs[ref_id].frame_num & 0x3ffff) :
			    b->refs[ref_id].frame_num;
		if (h->decode_params->dpb[ref_id].flags &
		    V4L2_H264_DPB_ENTRY_FLAG_LONG_TERM)
			flags |= FLAG_LONG_TERM;
	}

	if (tb->b_frame)
		flags |= FLAG_B_FRAME;

	vde->frames[id].flags = flags;
	if (READ_ONCE(vde_detile) && tb->tiled) {
		unsigned int aw = ALIGN(h264->pic_width_in_mbs * 16, 128);
		unsigned int ah = h264->pic_height_in_mbs * 16;
		unsigned int ch = h264->pic_height_in_mbs * 8;
		size_t lsz = (size_t)aw * ah;
		size_t csz = (size_t)(aw / 2) * ch;

		lstride = aw;
		cstride = aw / 2;
		vde->frames[id].y_addr = tb->tiled->dma_addr;
		vde->frames[id].cb_addr = tb->tiled->dma_addr + lsz;
		vde->frames[id].cr_addr = tb->tiled->dma_addr + lsz + csz;
	} else {
		vde->frames[id].y_addr = tb->dma_addr[0];
		vde->frames[id].cb_addr = tb->dma_addr[1];
		vde->frames[id].cr_addr = tb->dma_addr[2];
	}
	vde->frames[id].aux_addr = tb->aux->dma_addr;
	vde->frames[id].aux_vaddr = tb->aux->vaddr;
	vde->frames[id].aux_size = tb->aux->size;
	vde->frames[id].slot = (id && READ_ONCE(vde_stableslot)) ?
				(vb->index % 16) + 1 : id;
	vde->frames[id].frame_num = frame_num & 0x7fffff;
	if (b) {
		vde->frames[id].top_poc = b->refs[ref_id].top_field_order_cnt;
		vde->frames[id].bottom_poc = b->refs[ref_id].bottom_field_order_cnt;
	}
	vde->frames[id].luma_atoms_pitch = lstride / VDE_ATOM;
	vde->frames[id].chroma_atoms_pitch = cstride / VDE_ATOM;
	if (vde_catoms_ov >= 0)
		vde->frames[id].chroma_atoms_pitch = (u32)vde_catoms_ov;

	return 0;
}


static unsigned int vde_refmod;
module_param_named(refmod, vde_refmod, uint, 0644);
MODULE_PARM_DESC(refmod, "research: apply ref_pic_list_modification_l0 of P slices (parsed from the slice header)");

struct tegra_vde_bits {
	const u8 *p;
	size_t len, pos, zeros;
	u32 cache;
	int bits;
	bool err;
};

static int tegra_vde_bits_byte(struct tegra_vde_bits *r)
{
	u8 c;

	for (;;) {
		if (r->pos >= r->len)
			return -1;
		c = r->p[r->pos++];
		if (r->zeros >= 2 && c == 3) {
			r->zeros = 0;
			continue;	/* emulation prevention byte */
		}
		r->zeros = c ? 0 : r->zeros + 1;
		return c;
	}
}

static u32 tegra_vde_u(struct tegra_vde_bits *r, unsigned int n)
{
	u32 v = 0;

	while (n--) {
		if (!r->bits) {
			int c = tegra_vde_bits_byte(r);

			if (c < 0) {
				r->err = true;
				return 0;
			}
			r->cache = c;
			r->bits = 8;
		}
		r->bits--;
		v = (v << 1) | ((r->cache >> r->bits) & 1);
	}
	return v;
}

static u32 tegra_vde_ue(struct tegra_vde_bits *r)
{
	unsigned int lz = 0;

	while (!r->err && !tegra_vde_u(r, 1))
		if (++lz > 31) {
			r->err = true;
			return 0;
		}
	return ((1u << lz) - 1) + (lz ? tegra_vde_u(r, lz) : 0);
}

static s32 tegra_vde_se(struct tegra_vde_bits *r)
{
	u32 k = tegra_vde_ue(r);

	return (k & 1) ? (s32)((k + 1) / 2) : -(s32)(k / 2);
}

/*
 * Parse the first slice header up to ref_pic_list_modification_l0.
 * Returns the number of commands (idc, value) stored, 0 when there is no
 * modification, <0 on parse failure or an unsupported slice.
 */
static int tegra_vde_parse_refmod_l0(const u8 *buf, size_t size,
				     const struct v4l2_ctrl_h264_sps *sps,
				     const struct v4l2_ctrl_h264_pps *pps,
				     u32 *idc, u32 *val, unsigned int max)
{
	struct tegra_vde_bits r = { };
	unsigned int i, n = 0, nal = 0, type;
	size_t start = 0;
	bool idr;

	for (i = 0; i + 3 < size; i++) {
		if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1) {
			type = buf[i + 3] & 0x1f;
			if (type == 1 || type == 5) {
				start = i + 3;
				nal = type;
				break;
			}
		}
	}
	if (!nal)
		return -ENOENT;

	idr = nal == 5;
	r.p = buf + start + 1;		/* skip the NAL header byte */
	r.len = size - start - 1;

	tegra_vde_ue(&r);				/* first_mb_in_slice */
	type = tegra_vde_ue(&r) % 5;			/* slice_type */
	tegra_vde_ue(&r);				/* pic_parameter_set_id */
	if (sps->flags & V4L2_H264_SPS_FLAG_SEPARATE_COLOUR_PLANE)
		tegra_vde_u(&r, 2);
	tegra_vde_u(&r, sps->log2_max_frame_num_minus4 + 4);	/* frame_num */
	if (!(sps->flags & V4L2_H264_SPS_FLAG_FRAME_MBS_ONLY))
		if (tegra_vde_u(&r, 1))			/* field_pic_flag */
			return -EOPNOTSUPP;
	if (idr)
		tegra_vde_ue(&r);			/* idr_pic_id */
	if (sps->pic_order_cnt_type == 0) {
		tegra_vde_u(&r, sps->log2_max_pic_order_cnt_lsb_minus4 + 4);
		if (pps->flags & V4L2_H264_PPS_FLAG_BOTTOM_FIELD_PIC_ORDER_IN_FRAME_PRESENT)
			tegra_vde_se(&r);
	} else if (sps->pic_order_cnt_type == 1 &&
		   !(sps->flags & V4L2_H264_SPS_FLAG_DELTA_PIC_ORDER_ALWAYS_ZERO)) {
		tegra_vde_se(&r);
		if (pps->flags & V4L2_H264_PPS_FLAG_BOTTOM_FIELD_PIC_ORDER_IN_FRAME_PRESENT)
			tegra_vde_se(&r);
	}
	if (pps->flags & V4L2_H264_PPS_FLAG_REDUNDANT_PIC_CNT_PRESENT)
		tegra_vde_ue(&r);
	if (type != 0)			/* P only */
		return -EOPNOTSUPP;
	if (tegra_vde_u(&r, 1))		/* num_ref_idx_active_override_flag */
		tegra_vde_ue(&r);
	if (!tegra_vde_u(&r, 1))	/* ref_pic_list_modification_flag_l0 */
		return r.err ? -EINVAL : 0;
	for (;;) {
		u32 c = tegra_vde_ue(&r);

		if (r.err || c > 3)
			return -EINVAL;
		if (c == 3)
			break;
		if (n >= max)
			return -E2BIG;
		idc[n] = c;
		val[n] = tegra_vde_ue(&r);
		n++;
	}
	return r.err ? -EINVAL : n;
}

/* H.264 8.2.4.3 for frame pictures on a list of DPB indices */
static void tegra_vde_apply_refmod(const struct v4l2_h264_reflist_builder *b,
				   struct v4l2_h264_reference *list,
				   unsigned int len, int cur_frame_num,
				   int max_frame_num, const u32 *idc,
				   const u32 *val, unsigned int n)
{
	int pred = cur_frame_num;
	unsigned int k, i, ref_idx = 0;

	for (k = 0; k < n && ref_idx < len; k++) {
		int target = -1, pic;
		bool lt = idc[k] == 2;

		if (!lt) {
			int no_wrap = idc[k] == 0 ? pred - (int)(val[k] + 1) :
						    pred + (int)(val[k] + 1);

			if (no_wrap < 0)
				no_wrap += max_frame_num;
			else if (no_wrap >= max_frame_num)
				no_wrap -= max_frame_num;
			pred = no_wrap;
			pic = no_wrap > cur_frame_num ? no_wrap - max_frame_num : no_wrap;
		} else {
			pic = val[k];
		}
		for (i = 0; i < len; i++) {
			const typeof(b->refs[0]) *rf = &b->refs[list[i].index];

			if (rf->longterm == lt && rf->frame_num == pic) {
				target = i;
				break;
			}
		}
		if (target < 0)
			continue;
		/* move the target to ref_idx, keep the others' order */
		{
			struct v4l2_h264_reference out[V4L2_H264_REF_LIST_LEN];
			unsigned int o = 0;

			for (i = 0; i < ref_idx; i++)
				out[o++] = list[i];
			out[o++] = list[target];
			for (i = ref_idx; i < len; i++)
				if ((int)i != target)
					out[o++] = list[i];
			memcpy(list, out, len * sizeof(*list));
		}
		ref_idx++;
	}
}

static int tegra_vde_h264_setup_frames(struct tegra_ctx *ctx,
				       struct tegra_vde_h264_decoder_ctx *h264)
{
	struct vb2_v4l2_buffer *src = v4l2_m2m_next_src_buf(ctx->fh.m2m_ctx);
	struct vb2_v4l2_buffer *dst = v4l2_m2m_next_dst_buf(ctx->fh.m2m_ctx);
	const struct v4l2_h264_dpb_entry *dpb = ctx->h264.decode_params->dpb;
	struct tegra_m2m_buffer *tb = vb_to_tegra_buf(&dst->vb2_buf);
	struct tegra_ctx_h264 *h = &ctx->h264;
	struct v4l2_h264_reflist_builder b;
	struct v4l2_h264_reference *dpb_id;
	struct h264_reflists reflists;
	struct vb2_buffer *ref;
	unsigned int i;
	int err;

	/*
	 * Tegra hardware requires information about frame's type, assuming
	 * that frame consists of the same type slices. Userspace must tag
	 * frame's type appropriately.
	 *
	 * Decoding of a non-uniform frames isn't supported by hardware and
	 * require software preprocessing that we don't implement. Decoding
	 * is expected to fail in this case. Such video streams are rare in
	 * practice, so not a big deal.
	 *
	 * If userspace doesn't tell us frame's type, then we will try decode
	 * as-is.
	 */
	v4l2_m2m_buf_copy_metadata(src, dst);

	if (h->decode_params->flags & V4L2_H264_DECODE_PARAM_FLAG_BFRAME)
		tb->b_frame = true;
	else
		tb->b_frame = false;

	err = tegra_vde_h264_setup_frame(ctx, h264, NULL, &dst->vb2_buf, 0,
					 h264->dpb_frames_nb++);
	if (err)
		return err;

	if (!(h->decode_params->flags & (V4L2_H264_DECODE_PARAM_FLAG_PFRAME |
					 V4L2_H264_DECODE_PARAM_FLAG_BFRAME)))
		return 0;

	v4l2_h264_init_reflist_builder(&b, h->decode_params, h->sps, dpb);
	ctx->vde->frames[0].top_poc = b.cur_pic_order_count;
	ctx->vde->frames[0].bottom_poc = b.cur_pic_order_count;

	if (h->decode_params->flags & V4L2_H264_DECODE_PARAM_FLAG_BFRAME) {
		v4l2_h264_build_b_ref_lists(&b, reflists.b0, reflists.b1);
		dpb_id = reflists.b0;
	} else {
		v4l2_h264_build_p_ref_list(&b, reflists.p);
		if (READ_ONCE(vde_refmod)) {
			u32 idc[32], val[32];
			void *va = vb2_plane_vaddr(&src->vb2_buf, 0);
			int n = va ? tegra_vde_parse_refmod_l0(va,
				vb2_get_plane_payload(&src->vb2_buf, 0), h->sps, h->pps,
				idc, val, ARRAY_SIZE(idc)) : -EFAULT;

			if (n > 0)
				tegra_vde_apply_refmod(&b, reflists.p, b.num_valid,
					h->decode_params->frame_num,
					1 << (h->sps->log2_max_frame_num_minus4 + 4),
					idc, val, n);
			if (n && READ_ONCE(vde_refmod) >= 2)
				dev_info(ctx->vde->dev, "refmod fn%u n=%d first=%u/%u\n",
					 h->decode_params->frame_num, n, n > 0 ? idc[0] : 0,
					 n > 0 ? val[0] : 0);
		}
		dpb_id = reflists.p;
	}

	for (i = 0; i < b.num_valid; i++) {
		int dpb_idx = dpb_id[i].index;

		ref = get_ref_buf(ctx, dst, dpb_idx);

		err = tegra_vde_h264_setup_frame(ctx, h264, &b, ref, dpb_idx,
						 h264->dpb_frames_nb++);
		if (err)
			return err;

		if (b.refs[dpb_idx].top_field_order_cnt < b.cur_pic_order_count)
			h264->dpb_ref_frames_with_earlier_poc_nb++;
	}

	return 0;
}

static unsigned int to_tegra_vde_h264_level_idc(unsigned int level_idc)
{
	switch (level_idc) {
	case 11:
		return 2;
	case 12:
		return 3;
	case 13:
		return 4;
	case 20:
		return 5;
	case 21:
		return 6;
	case 22:
		return 7;
	case 30:
		return 8;
	case 31:
		return 9;
	case 32:
		return 10;
	case 40:
		return 11;
	case 41:
		return 12;
	case 42:
		return 13;
	case 50:
		return 14;
	default:
		break;
	}

	return 15;
}

static int tegra_vde_h264_setup_context(struct tegra_ctx *ctx,
					struct tegra_vde_h264_decoder_ctx *h264)
{
	struct tegra_ctx_h264 *h = &ctx->h264;
	struct tegra_vde *vde = ctx->vde;
	struct device *dev = vde->dev;
	int err;

	memset(h264, 0, sizeof(*h264));
	memset(vde->frames, 0, sizeof(vde->frames));

	tegra_vde_prepare_control_data(ctx, V4L2_CID_STATELESS_H264_DECODE_PARAMS);
	tegra_vde_prepare_control_data(ctx, V4L2_CID_STATELESS_H264_SPS);
	tegra_vde_prepare_control_data(ctx, V4L2_CID_STATELESS_H264_PPS);
	tegra_vde_prepare_control_data(ctx, V4L2_CID_STATELESS_H264_SCALING_MATRIX);

	/* CABAC is gated behind the research cabac_en parameter (step B). */
	if (h->pps->flags & V4L2_H264_PPS_FLAG_ENTROPY_CODING_MODE) {
		if (!READ_ONCE(vde_cabac_en))
			return -EOPNOTSUPP;
		h264->entropy_coding_mode_flag = 1;
	}

	if (h->decode_params->flags & V4L2_H264_DECODE_PARAM_FLAG_FIELD_PIC)
		return -EOPNOTSUPP;

	h264->slice_type = READ_ONCE(vde_slctype) >= 0 ?
		(unsigned int)READ_ONCE(vde_slctype) :
		(h->decode_params->flags & V4L2_H264_DECODE_PARAM_FLAG_IDR_PIC) ? 2 :
		(h->decode_params->flags & V4L2_H264_DECODE_PARAM_FLAG_BFRAME) ? 1 : 0;

	if (h->sps->profile_idc == 66)
		h264->baseline_profile = 1;

	if (h->pps->flags & V4L2_H264_PPS_FLAG_WEIGHTED_PRED)
		h264->weighted_pred_flag = 1;
	h264->weighted_bipred_idc = h->pps->weighted_bipred_idc;

	if (h->sps->flags & V4L2_H264_SPS_FLAG_DIRECT_8X8_INFERENCE)
		h264->direct_8x8_inference_flag = 1;

	if (h->pps->flags & V4L2_H264_PPS_FLAG_CONSTRAINED_INTRA_PRED)
		h264->constrained_intra_pred_flag = 1;

	if (h->pps->flags & V4L2_H264_PPS_FLAG_DEBLOCKING_FILTER_CONTROL_PRESENT)
		h264->deblocking_filter_control_present_flag = 1;

	if (h->pps->flags & V4L2_H264_PPS_FLAG_BOTTOM_FIELD_PIC_ORDER_IN_FRAME_PRESENT)
		h264->pic_order_present_flag = 1;

	h264->level_idc				= to_tegra_vde_h264_level_idc(h->sps->level_idc);
	h264->log2_max_pic_order_cnt_lsb	= h->sps->log2_max_pic_order_cnt_lsb_minus4 + 4;
	h264->log2_max_frame_num		= h->sps->log2_max_frame_num_minus4 + 4;
	h264->pic_order_cnt_type		= h->sps->pic_order_cnt_type;
	h264->pic_width_in_mbs			= h->sps->pic_width_in_mbs_minus1 + 1;
	h264->pic_height_in_mbs			= h->sps->pic_height_in_map_units_minus1 + 1;

	h264->num_ref_idx_l0_active_minus1	= h->pps->num_ref_idx_l0_default_active_minus1;
	h264->num_ref_idx_l1_active_minus1	= h->pps->num_ref_idx_l1_default_active_minus1;
	h264->chroma_qp_index_offset		= h->pps->chroma_qp_index_offset & 0x1f;
	h264->second_chroma_qp_index_offset	= h->pps->second_chroma_qp_index_offset & 0x1f;
	if (h->pps->flags & V4L2_H264_PPS_FLAG_TRANSFORM_8X8_MODE)
		h264->transform_8x8_mode_flag = 1;
	if (h->sps->profile_idc >= 100)
		h264->high_profile = 1;
	if (h->sps->flags & V4L2_H264_SPS_FLAG_DELTA_PIC_ORDER_ALWAYS_ZERO)
		h264->delta_pic_order_always_zero_flag = 1;
	/* uAPI: set when a non-flat matrix applies to the picture */
	if (h->scaling &&
	    (h->pps->flags & V4L2_H264_PPS_FLAG_SCALING_MATRIX_PRESENT))
		h264->scaling = h->scaling;
	h264->pic_init_qp			= h->pps->pic_init_qp_minus26 + 26;

	err = tegra_vde_h264_setup_frames(ctx, h264);
	if (err)
		return err;

	err = tegra_vde_validate_h264_ctx(dev, h264);
	if (err)
		return err;

	return 0;
}

int tegra_vde_h264_decode_run(struct tegra_ctx *ctx)
{
	struct vb2_v4l2_buffer *src = v4l2_m2m_next_src_buf(ctx->fh.m2m_ctx);
	struct tegra_m2m_buffer *bitstream = vb_to_tegra_buf(&src->vb2_buf);
	size_t bitstream_size = vb2_get_plane_payload(&src->vb2_buf, 0);
	struct tegra_vde_h264_decoder_ctx h264;
	struct tegra_vde *vde = ctx->vde;
	int err;

	err = tegra_vde_h264_setup_context(ctx, &h264);
	if (err)
		return err;

	dev_info(vde->dev,
		 "VDE decode: %ux%u MBs, frame_num %u, %zu bytes, atom pitch %u/%u\n",
		 h264.pic_width_in_mbs, h264.pic_height_in_mbs,
		 ctx->h264.decode_params->frame_num, bitstream_size,
		 vde->frames[0].luma_atoms_pitch,
		 vde->frames[0].chroma_atoms_pitch);

	err = tegra_vde_decode_begin(vde, &h264, vde->frames,
				     bitstream->dma_addr[0],
				     bitstream_size);
	if (err)
		return err;

	return 0;
}

/* verified Tegra124 runtime configuration (EVID-0160..0171) */
void tegra_vde_h264_t124_defaults(void)
{
	vde_listdma = 1;
	/* bit 3: vendor IPCM/NNZ bases 0x1020 (CAVLC with 4+ slices) */
	vde_vram124 = 0x19;
	vde_frameid0_bit31 = 1;
	vde_ref_bit31 = 1;
	vde_cabac_en = 1;
	vde_drainms = 0;
}

int tegra_vde_h264_decode_wait(struct tegra_ctx *ctx)
{
	return tegra_vde_decode_end(ctx->vde);
}
