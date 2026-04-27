/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright (c) 2025 Brilliant Labs Ltd. */
/* Copyright (c) 2025 tinyVision.ai Inc. */

#include <mpix/low_level.h>
#include <mpix/operation.h>

MPIX_REGISTER_OP(jpeg_encode);

#include "JPEGENC.h"

struct mpix_operation {
	/** Fields common to all operations. */
	struct mpix_base_op base;
	/** Controls */
	int32_t quality;
	/** Number of source lines needed per encoder step */
	uint8_t input_lines;
	/** True when the source is raw Bayer and bypasses intermediate RGB/YUV buffers */
	uint8_t bayer_direct;
	/** Image context from the JPEGENC library */
	JPEGE_IMAGE image;
	/** Image encoder context from the JPEGENC library */
	JPEGENCODE encoder;
};

int mpix_add_jpeg_encode(struct mpix_image *img, const int32_t *params)
{
	struct mpix_operation *op;
	size_t pitch = mpix_format_pitch(&img->fmt);
	size_t align;
	bool bayer_direct;

	(void)params;

	bayer_direct = img->fmt.fourcc == MPIX_FMT_SRGGB8 ||
		       img->fmt.fourcc == MPIX_FMT_SBGGR8 ||
		       img->fmt.fourcc == MPIX_FMT_SGBRG8 ||
		       img->fmt.fourcc == MPIX_FMT_SGRBG8;
	align = bayer_direct ? 16 : 8;
	if (img->fmt.width < align || img->fmt.height < align) {
		return -ERANGE;
	}

	/* Add an operation */
	op = mpix_op_append(img, MPIX_OP_JPEG_ENCODE, sizeof(*op), pitch * align);
	if (op == NULL) {
		return -ENOMEM;
	}
	op->input_lines = align;
	op->bayer_direct = bayer_direct;

	/* Register controls */
	img->ctrls[MPIX_CID_JPEG_QUALITY] = &op->quality;

	/* Update the image format */
	img->fmt.fourcc = MPIX_FMT_JPEG;

	return 0;
}

#define JPEGENC_HIGHWATER_MARGIN 4096

static int _err(int err)
{
	return	err == JPEGE_SUCCESS ? 0 :
		err == JPEGE_INVALID_PARAMETER ? -EINVAL :
		err == JPEGE_ENCODE_ERROR ? -EBADMSG :
		err == JPEGE_MEM_ERROR ? -ENOMEM :
		err == JPEGE_NO_BUFFER ? -ENOBUFS :
		err == JPEGE_UNSUPPORTED_FEATURE ? -ENOTSUP :
		err == JPEGE_INVALID_FILE ? -EBADF :
		-EIO;
}

static int _init(struct mpix_operation *op, uint8_t *dst, size_t size)
{
	uint8_t subsample = op->bayer_direct ? JPEGE_SUBSAMPLE_420 : JPEGE_SUBSAMPLE_444;

	switch (op->base.fmt.fourcc) {
	case MPIX_FMT_RGB565:
		op->image.ucPixelType = JPEGE_PIXEL_RGB565;
		break;
	case MPIX_FMT_RGB24:
		op->image.ucPixelType = JPEGE_PIXEL_RGB24;
		break;
	case MPIX_FMT_YUYV:
		op->image.ucPixelType = JPEGE_PIXEL_YUYV;
		break;
	case MPIX_FMT_SRGGB8:
	case MPIX_FMT_SBGGR8:
	case MPIX_FMT_SGBRG8:
	case MPIX_FMT_SGRBG8:
		/* Bayer input is sampled directly into MCUc, so only the color mode matters. */
		op->image.ucPixelType = JPEGE_PIXEL_RGB24;
		break;
	default:
		return -ENOTSUP;
	}

	struct mpix_format *fmt = &op->base.next->fmt;
	op->image.pOutput = dst;
	op->image.iBufferSize = size;
	op->image.pHighWater = &dst[size] - JPEGENC_HIGHWATER_MARGIN;

	return _err(JPEGEncodeBegin(&op->image, &op->encoder, fmt->width, fmt->height,
				    op->image.ucPixelType, subsample, op->quality));
}

static inline int mpix_jpeg_luma_from_rgb(uint8_t r, uint8_t g, uint8_t b)
{
	return ((r * 1225) + (g * 2404) + (b * 467) + 2048) >> 12;
}

static inline int mpix_jpeg_cb_from_rgb(uint8_t r, uint8_t g, uint8_t b)
{
	return ((b << 11) + (r * -691) + (g * -1357) + 2048) >> 12;
}

static inline int mpix_jpeg_cr_from_rgb(uint8_t r, uint8_t g, uint8_t b)
{
	return ((r << 11) + (g * -1715) + (b * -333) + 2048) >> 12;
}

static inline void mpix_bayer_cell_to_yuv420(uint32_t fourcc, const uint8_t *src0, const uint8_t *src1,
					     uint16_t x, int *y, int *cb, int *cr)
{
	uint8_t r;
	uint8_t g;
	uint8_t b;

	switch (fourcc) {
	case MPIX_FMT_SRGGB8:
		r = src0[x + 0];
		g = ((uint16_t)src0[x + 1] + src1[x + 0]) / 2;
		b = src1[x + 1];
		break;
	case MPIX_FMT_SBGGR8:
		b = src0[x + 0];
		g = ((uint16_t)src0[x + 1] + src1[x + 0]) / 2;
		r = src1[x + 1];
		break;
	case MPIX_FMT_SGBRG8:
		g = ((uint16_t)src0[x + 0] + src1[x + 1]) / 2;
		b = src0[x + 1];
		r = src1[x + 0];
		break;
	case MPIX_FMT_SGRBG8:
		g = ((uint16_t)src0[x + 0] + src1[x + 1]) / 2;
		r = src0[x + 1];
		b = src1[x + 0];
		break;
	default:
		r = g = b = 0;
		break;
	}

	*y = mpix_jpeg_luma_from_rgb(r, g, b) - 0x80;
	*cb = mpix_jpeg_cb_from_rgb(r, g, b);
	*cr = mpix_jpeg_cr_from_rgb(r, g, b);
}

static void mpix_jpeg_load_bayer_mcu420(struct mpix_operation *op, const uint8_t *src, size_t pitch,
					uint16_t x0)
{
	int8_t *mcu = op->image.MCUc;
	int8_t *y0 = &mcu[0 * DCTSIZE];
	int8_t *y1 = &mcu[1 * DCTSIZE];
	int8_t *y2 = &mcu[2 * DCTSIZE];
	int8_t *y3 = &mcu[3 * DCTSIZE];
	int8_t *cb = &mcu[4 * DCTSIZE];
	int8_t *cr = &mcu[5 * DCTSIZE];

	memset(mcu, 0x00, sizeof(op->image.MCUc));

	for (uint16_t cell_y = 0; cell_y < 8; cell_y++) {
		const uint8_t *src0 = src + (size_t)(cell_y * 2 + 0) * pitch;
		const uint8_t *src1 = src + (size_t)(cell_y * 2 + 1) * pitch;

		for (uint16_t cell_x = 0; cell_x < 8; cell_x++) {
			uint16_t raw_x = x0 + cell_x * 2;
			int y;
			int u;
			int v;
			int8_t *yl;
			uint16_t block_x = cell_x;
			uint16_t block_y = cell_y;

			mpix_bayer_cell_to_yuv420(op->base.fmt.fourcc, src0, src1, raw_x, &y, &u, &v);

			if (block_x >= 4) {
				block_x -= 4;
				if (block_y >= 4) {
					block_y -= 4;
					yl = y3;
				} else {
					yl = y1;
				}
			} else if (block_y >= 4) {
				block_y -= 4;
				yl = y2;
			} else {
				yl = y0;
			}

			yl[(block_y * 2 + 0) * 8 + block_x * 2 + 0] = (int8_t)y;
			yl[(block_y * 2 + 0) * 8 + block_x * 2 + 1] = (int8_t)y;
			yl[(block_y * 2 + 1) * 8 + block_x * 2 + 0] = (int8_t)y;
			yl[(block_y * 2 + 1) * 8 + block_x * 2 + 1] = (int8_t)y;

			cb[cell_y * 8 + cell_x] = (int8_t)u;
			cr[cell_y * 8 + cell_x] = (int8_t)v;
		}
	}
}

static void mpix_jpeg_load_bayer_mcu420_edge(struct mpix_operation *op, const uint8_t *src, size_t pitch,
					     uint16_t x0, uint16_t width, uint16_t valid_height)
{
	int8_t *mcu = op->image.MCUc;
	int8_t *y0 = &mcu[0 * DCTSIZE];
	int8_t *y1 = &mcu[1 * DCTSIZE];
	int8_t *y2 = &mcu[2 * DCTSIZE];
	int8_t *y3 = &mcu[3 * DCTSIZE];
	int8_t *cb = &mcu[4 * DCTSIZE];
	int8_t *cr = &mcu[5 * DCTSIZE];
	uint16_t last_x = width > 1 ? (uint16_t)((width - 2) & ~1u) : 0;
	uint16_t last_y = valid_height > 0 ? valid_height - 1 : 0;

	memset(mcu, 0x00, sizeof(op->image.MCUc));

	for (uint16_t cell_y = 0; cell_y < 8; cell_y++) {
		uint16_t src_y0 = cell_y * 2;
		uint16_t src_y1 = src_y0 + 1;
		const uint8_t *src0;
		const uint8_t *src1;

		if (src_y0 > last_y) {
			src_y0 = last_y;
		}
		if (src_y1 > last_y) {
			src_y1 = last_y;
		}

		src0 = src + (size_t)src_y0 * pitch;
		src1 = src + (size_t)src_y1 * pitch;

		for (uint16_t cell_x = 0; cell_x < 8; cell_x++) {
			uint16_t raw_x = x0 + cell_x * 2;
			int y;
			int u;
			int v;
			int8_t *yl;
			uint16_t block_x = cell_x;
			uint16_t block_y = cell_y;

			if (raw_x > last_x) {
				raw_x = last_x;
			}

			mpix_bayer_cell_to_yuv420(op->base.fmt.fourcc, src0, src1, raw_x, &y, &u, &v);

			if (block_x >= 4) {
				block_x -= 4;
				if (block_y >= 4) {
					block_y -= 4;
					yl = y3;
				} else {
					yl = y1;
				}
			} else if (block_y >= 4) {
				block_y -= 4;
				yl = y2;
			} else {
				yl = y0;
			}

			yl[(block_y * 2 + 0) * 8 + block_x * 2 + 0] = (int8_t)y;
			yl[(block_y * 2 + 0) * 8 + block_x * 2 + 1] = (int8_t)y;
			yl[(block_y * 2 + 1) * 8 + block_x * 2 + 0] = (int8_t)y;
			yl[(block_y * 2 + 1) * 8 + block_x * 2 + 1] = (int8_t)y;

			cb[cell_y * 8 + cell_x] = (int8_t)u;
			cr[cell_y * 8 + cell_x] = (int8_t)v;
		}
	}
}

int mpix_run_jpeg_encode(struct mpix_base_op *base)
{
	struct mpix_operation *op = (void *)base;
	const uint8_t *src;
	uint8_t *dst;
	size_t bytespp = mpix_bits_per_pixel(base->fmt.fourcc) / BITS_PER_BYTE;
	size_t pitch = mpix_format_pitch(&base->fmt);
	size_t src_size;
	size_t dst_size;
	uint16_t width = base->next->fmt.width;
	uint16_t height = base->next->fmt.height;
	size_t rows_to_consume;
	int err;

	MPIX_OP_INPUT_PEEK(base, &src, &src_size);
	MPIX_OP_OUTPUT_PEEK(base, &dst, &dst_size);

	rows_to_consume = src_size / pitch;
	if (rows_to_consume == 0) {
		return -EAGAIN;
	}
	if (rows_to_consume < op->input_lines &&
	    base->line_offset + rows_to_consume < height) {
		return -EAGAIN;
	}
	if (rows_to_consume > (size_t)(height - base->line_offset)) {
		rows_to_consume = height - base->line_offset;
	}
	if (rows_to_consume > op->input_lines) {
		rows_to_consume = op->input_lines;
	}

	if (base->line_offset == 0) {
		err = _init(op, dst, dst_size);
		if (err != JPEGE_SUCCESS) {
			return _err(err);
		}
	}

	/* Process a line full of MCUs */
	for (uint16_t i = 0; i < width; i += op->encoder.cx) {
		if (op->bayer_direct) {
			if (rows_to_consume == op->input_lines && i + op->encoder.cx <= width) {
				mpix_jpeg_load_bayer_mcu420(op, src, pitch, i);
			} else {
				mpix_jpeg_load_bayer_mcu420_edge(op, src, pitch, i, width, rows_to_consume);
			}
			err = JPEGAddMCUFromBuffer(&op->image, &op->encoder);
		} else {
			/* Discards const, JPEGENC doesnt actually write to it */
			err = JPEGAddMCU(&op->image, &op->encoder, (uint8_t *)&(src[i * bytespp]), pitch);
		}
		if (err != JPEGE_SUCCESS) {
			MPIX_ERR("Failed to add an image block at column %u", i);
			return _err(err);
		}
	}

	if (base->line_offset + rows_to_consume >= height) {
		JPEGEncodeEnd(&op->image);

		MPIX_OP_OUTPUT_FLUSH(base, op->image.iDataSize);
		MPIX_OP_OUTPUT_DONE(base);
	}

	MPIX_OP_INPUT_DONE(base, rows_to_consume);

	return 0;
}
