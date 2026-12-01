/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * /dev/t545-isp: one Bayer frame in, one NV12 frame out, processed by the Titan 170 BPS (demosaic, white balance,
 * colour matrix to YCbCr). Default: the chroma comes out at HALF scale around 64 (Cb'' = Cb / 2), the consumer doubles
 * it and applies the gamma. T545_ISP_F_GAMMA: colour matrix in RGB, gamma curves in the BPS GLUT, BT.601 full range
 * YCbCr from the colour transform (CST): plain NV12, nothing left for the consumer.
 * Buffers are dma-buf fds (zero copy) or user pointers (copied through the driver's own buffer).
 */
#ifndef _UAPI_T545_ISP_H
#define _UAPI_T545_ISP_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define T545_ISP_FMT_MIPI10	2	/* firmware ImageFormat: CSI-2 packed RAW10 */
#define T545_ISP_FMT_RAW8	5	/* one byte per pixel */

#define T545_ISP_BAYER_RGGB	0	/* colour of the first pixel */
#define T545_ISP_BAYER_GRBG	1
#define T545_ISP_BAYER_BGGR	2
#define T545_ISP_BAYER_GBRG	3

struct t545_isp_frame {
	__u32 width, height;		/* pixels, input size = output size, even */
	__u32 in_format;		/* T545_ISP_FMT_* */
	__u32 bayer;			/* T545_ISP_BAYER_* */
	__u32 in_stride;		/* bytes per input line */
	__s32 in_fd;			/* dma-buf with the Bayer frame, or -1: copy in_len bytes from in_ptr */
	__u32 in_offset;		/* frame start inside in_fd */
	__u32 in_len;
	__u64 in_ptr;
	__s32 out_fd;			/* dma-buf for the NV12 frame, or -1: copy out_len bytes to out_ptr */
	__u32 out_y_offset;		/* plane offsets inside out_fd / out_ptr */
	__u32 out_uv_offset;
	__u32 out_stride;		/* bytes per line, Y and UV plane */
	__u32 out_len;
	__u32 flags;
	__u64 out_ptr;
	__u16 wb[3];			/* white balance gains R, G, B, Q10 (0x400 = 1.0; 0 = 1.0) */
	__u16 reserved0;
	__s16 cc[9];			/* rows Y, Cb/2, Cr/2 x columns R, G, B, Q7; T545_ISP_F_CC unset: BT.601 full range */
	__s16 cc_off[3];		/* output offsets of the three rows, 1/16384 of full scale (Cb/Cr rows: 4095 = mid) */
	__u32 fw_status;		/* out: firmware result of FRAME_PROCESS, 0 = ok */
	__u32 hw_us;			/* out: FRAME_PROCESS round trip in microseconds */
	__s16 wb_off[3];		/* white balance input offsets R, G, B (1/16384 of full scale, added before the gain,
					 * the result clips at full scale): -black level */
	__u16 caps;			/* out: T545_ISP_CAP_* of the driver (0 from drivers before T545_ISP_F_GAMMA) */
	__u64 gamma_ptr;		/* T545_ISP_F_GAMMA: __u16 [3][65], curves R, G, B: output (0..1023) at input k / 64
					 * of full scale, k = 0..64 (the GLUT interpolates linearly in between) */
};

#define T545_ISP_F_CC		(1 << 0)	/* use cc[] / cc_off[] */
#define T545_ISP_F_WB_OFF	(1 << 1)	/* use wb_off[] (else 0) */
#define T545_ISP_F_GAMMA	(1 << 2)	/* cc[] / cc_off[] = rows R, G, B (camera RGB -> RGB, Q7, offsets as above),
						 * then the gamma_ptr curves, then BT.601 full range: plain NV12 */

#define T545_ISP_GAMMA_POINTS	65

#define T545_ISP_CAP_GAMMA	(1 << 0)	/* T545_ISP_F_GAMMA is supported */

#define T545_ISP_IOC_PROCESS	_IOWR('I', 0x45, struct t545_isp_frame)

/*
 * Lens shading correction, kept by the driver until changed (one device user at a time): gains per Bayer channel R, Gr,
 * Gb, B (Gr = green on the red rows) in readout orientation, Q10 (0x400 = 1.0, max 0x1fff), on a 17 x 13 grid whose
 * node (i, j) sits at (i / 16, j / 12) of the frame (the driver resamples it onto the BPS mesh of every frame size).
 * With the correction on, the black level (wb_off[] of the frames) is subtracted before it, in the BPS linearization.
 */
#define T545_ISP_LSC_COLS	17
#define T545_ISP_LSC_ROWS	13

struct t545_isp_lsc {
	__u32 flags;			/* T545_ISP_LSC_F_* */
	__u32 reserved;
	__u16 gain[4][T545_ISP_LSC_ROWS][T545_ISP_LSC_COLS];
};

#define T545_ISP_LSC_F_ON	(1 << 0)

#define T545_ISP_IOC_SET_LSC	_IOW('I', 0x46, struct t545_isp_lsc)
#define T545_ISP_CAP_LSC	(1 << 1)	/* T545_ISP_IOC_SET_LSC is supported */

#endif
