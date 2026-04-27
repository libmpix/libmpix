/* SPDX-License-Identifier: Apache-2.0 */

#include <assert.h>
#include <stdint.h>
#include <string.h>

#include <mpix/formats.h>
#include <mpix/image.h>

static uint16_t jpeg_read_be16(const uint8_t *buf)
{
	return ((uint16_t)buf[0] << 8) | buf[1];
}

static void jpeg_find_size(const uint8_t *buf, size_t size, uint16_t *width, uint16_t *height)
{
	size_t i = 2;

	*width = 0;
	*height = 0;

	assert(size >= 4);
	assert(buf[0] == 0xff && buf[1] == 0xd8);

	while (i + 4 <= size) {
		uint16_t marker;
		uint16_t seglen;

		while (i < size && buf[i] == 0xff) {
			i++;
		}
		assert(i < size);

		marker = (uint16_t)(0xff00 | buf[i++]);
		if (marker == 0xffd9 || marker == 0xffda) {
			break;
		}
		assert(i + 2 <= size);
		seglen = jpeg_read_be16(&buf[i]);
		assert(seglen >= 2);
		i += 2;

		if (marker == 0xffc0) {
			assert(i + 5 <= size);
			*height = jpeg_read_be16(&buf[i + 1]);
			*width = jpeg_read_be16(&buf[i + 3]);
			return;
		}

		assert(i + seglen - 2 <= size);
		i += seglen - 2;
	}

	assert(!"JPEG SOF0 marker not found");
}

static void fill_rgb24(uint8_t *buf, uint16_t width, uint16_t height)
{
	for (uint16_t y = 0; y < height; y++) {
		for (uint16_t x = 0; x < width; x++) {
			size_t i = ((size_t)y * width + x) * 3;

			buf[i + 0] = (uint8_t)(x * 9 + y * 3);
			buf[i + 1] = (uint8_t)(x * 5 + y * 7);
			buf[i + 2] = (uint8_t)(x * 11 + y * 13);
		}
	}
}

static void fill_bayer(uint8_t *buf, uint16_t width, uint16_t height, uint32_t fourcc)
{
	enum { R, G, B };
	uint8_t rgb[3];

	for (uint16_t cell_y = 0; cell_y < height / 2; cell_y++) {
		for (uint16_t cell_x = 0; cell_x < width / 2; cell_x++) {
			uint16_t x = cell_x * 2;
			uint16_t y = cell_y * 2;

			rgb[R] = (uint8_t)(20 + cell_x * 11 + cell_y * 7);
			rgb[G] = (uint8_t)(40 + cell_x * 5 + cell_y * 9);
			rgb[B] = (uint8_t)(60 + cell_x * 13 + cell_y * 3);

			switch (fourcc) {
			case MPIX_FMT_SRGGB8:
				buf[(size_t)y * width + x + 0] = rgb[R];
				buf[(size_t)y * width + x + 1] = rgb[G];
				buf[(size_t)(y + 1) * width + x + 0] = rgb[G];
				buf[(size_t)(y + 1) * width + x + 1] = rgb[B];
				break;
			case MPIX_FMT_SBGGR8:
				buf[(size_t)y * width + x + 0] = rgb[B];
				buf[(size_t)y * width + x + 1] = rgb[G];
				buf[(size_t)(y + 1) * width + x + 0] = rgb[G];
				buf[(size_t)(y + 1) * width + x + 1] = rgb[R];
				break;
			case MPIX_FMT_SGBRG8:
				buf[(size_t)y * width + x + 0] = rgb[G];
				buf[(size_t)y * width + x + 1] = rgb[B];
				buf[(size_t)(y + 1) * width + x + 0] = rgb[R];
				buf[(size_t)(y + 1) * width + x + 1] = rgb[G];
				break;
			case MPIX_FMT_SGRBG8:
				buf[(size_t)y * width + x + 0] = rgb[G];
				buf[(size_t)y * width + x + 1] = rgb[R];
				buf[(size_t)(y + 1) * width + x + 0] = rgb[B];
				buf[(size_t)(y + 1) * width + x + 1] = rgb[G];
				break;
			default:
				assert(!"Unsupported Bayer format");
			}
		}
	}
}

static void test_rgb24_jpeg(void)
{
	enum { WIDTH = 18, HEIGHT = 18 };
	struct mpix_image img = {};
	struct mpix_format fmt = { .width = WIDTH, .height = HEIGHT, .fourcc = MPIX_FMT_RGB24 };
	uint8_t src[WIDTH * HEIGHT * 3];
	uint8_t dst[16384];
	uint16_t jpeg_w, jpeg_h;
	int err;

	fill_rgb24(src, WIDTH, HEIGHT);
	mpix_image_from_buf(&img, src, sizeof(src), &fmt);

	err = mpix_image_jpeg_encode(&img);
	assert(err == 0);
	err = mpix_image_to_buf(&img, dst, sizeof(dst));
	assert(err == 0);
	jpeg_find_size(dst, sizeof(dst), &jpeg_w, &jpeg_h);
	assert(jpeg_w == WIDTH);
	assert(jpeg_h == HEIGHT);
	mpix_image_free(&img);
}

static void test_bayer_jpeg(uint32_t fourcc)
{
	enum { WIDTH = 18, HEIGHT = 18 };
	struct mpix_image img = {};
	struct mpix_format fmt = { .width = WIDTH, .height = HEIGHT, .fourcc = fourcc };
	uint8_t src[WIDTH * HEIGHT];
	uint8_t dst[16384];
	uint16_t jpeg_w, jpeg_h;
	int err;

	fill_bayer(src, WIDTH, HEIGHT, fourcc);
	mpix_image_from_buf(&img, src, sizeof(src), &fmt);

	err = mpix_image_jpeg_encode(&img);
	assert(err == 0);
	err = mpix_image_to_buf(&img, dst, sizeof(dst));
	assert(err == 0);
	jpeg_find_size(dst, sizeof(dst), &jpeg_w, &jpeg_h);
	assert(jpeg_w == WIDTH);
	assert(jpeg_h == HEIGHT);
	mpix_image_free(&img);
}

static void test_small_bayer_rejected(void)
{
	enum { WIDTH = 8, HEIGHT = 8 };
	struct mpix_image img = {};
	struct mpix_format fmt = { .width = WIDTH, .height = HEIGHT, .fourcc = MPIX_FMT_SRGGB8 };
	uint8_t src[WIDTH * HEIGHT];
	int err;

	memset(src, 0x55, sizeof(src));
	mpix_image_from_buf(&img, src, sizeof(src), &fmt);
	err = mpix_image_jpeg_encode(&img);
	assert(err == -ERANGE);
}

int main(void)
{
	test_rgb24_jpeg();
	test_bayer_jpeg(MPIX_FMT_SRGGB8);
	test_bayer_jpeg(MPIX_FMT_SBGGR8);
	test_bayer_jpeg(MPIX_FMT_SGBRG8);
	test_bayer_jpeg(MPIX_FMT_SGRBG8);
	test_small_bayer_rejected();
	return 0;
}
