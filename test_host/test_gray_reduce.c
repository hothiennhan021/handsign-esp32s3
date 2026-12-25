/* Host unit tests for gray_reduce: proves bit-for-bit parity with legacy full-frame reduction
 * and validates bounds, coverage, truncation, and overlap rejection. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gray_reduce.h"

/* Exact reference implementation from legacy image_provider_get_gray() */
static void ref_reduce(const uint8_t *rgb, int W, int H, int out_w, int out_h, uint8_t *out) {
  const int S = (W < H) ? W : H;
  const int x0 = (W - S) / 2;
  const int y0 = (H - S) / 2;
  for (int i = 0; i < out_h; i++) {
    int ys = y0 + i * S / out_h, ye = y0 + (i + 1) * S / out_h;
    if (ye <= ys) ye = ys + 1;
    for (int j = 0; j < out_w; j++) {
      int xs = x0 + j * S / out_w, xe = x0 + (j + 1) * S / out_w;
      if (xe <= xs) xe = xs + 1;
      uint32_t sum = 0;
      for (int y = ys; y < ye; y++) {
        const uint8_t *p = rgb + ((size_t)y * (size_t)W + (size_t)xs) * 3u;
        for (int x = xs; x < xe; x++, p += 3) {
          sum += (77u * p[0] + 150u * p[1] + 29u * p[2]) >> 8;
        }
      }
      out[i * out_w + j] = (uint8_t)(sum / (uint32_t)((ye - ys) * (xe - xs)));
    }
  }
}

/* Reference for the RGB output: same bins, each channel box-averaged separately (sum / area, truncated) */
static void ref_reduce_rgb(const uint8_t *rgb, int W, int H, int out_w, int out_h, uint8_t *out) {
  const int S = (W < H) ? W : H;
  const int x0 = (W - S) / 2;
  const int y0 = (H - S) / 2;
  for (int i = 0; i < out_h; i++) {
    int ys = y0 + i * S / out_h, ye = y0 + (i + 1) * S / out_h;
    if (ye <= ys) ye = ys + 1;
    for (int j = 0; j < out_w; j++) {
      int xs = x0 + j * S / out_w, xe = x0 + (j + 1) * S / out_w;
      if (xe <= xs) xe = xs + 1;
      uint32_t sum[3] = {0, 0, 0};
      for (int y = ys; y < ye; y++) {
        const uint8_t *p = rgb + ((size_t)y * (size_t)W + (size_t)xs) * 3u;
        for (int x = xs; x < xe; x++, p += 3) {
          sum[0] += p[0];
          sum[1] += p[1];
          sum[2] += p[2];
        }
      }
      const uint32_t area = (uint32_t)((ye - ys) * (xe - xs));
      for (int c = 0; c < 3; c++) out[(i * out_w + j) * 3 + c] = (uint8_t)(sum[c] / area);
    }
  }
}

static void fill_pattern(uint8_t *rgb, int W, int H, uint32_t seed) {
  uint32_t x = seed;
  for (int i = 0; i < W * H * 3; i++) {
    x = x * 1664525u + 1013904223u;
    rgb[i] = (uint8_t)(x >> 24);
  }
}

static void check_parity_impl(int W, int H, int out_w, int out_h, int tile_w, int tile_h, uint32_t seed, int with_rgb) {
  uint8_t *rgb = (uint8_t *)malloc((size_t)W * (size_t)H * 3u);
  uint8_t *ref = (uint8_t *)malloc((size_t)out_w * (size_t)out_h);
  uint8_t *got = (uint8_t *)malloc((size_t)out_w * (size_t)out_h);
  uint8_t *tile = (uint8_t *)malloc((size_t)tile_w * (size_t)tile_h * 3u);
  uint8_t *ref_rgb = (uint8_t *)malloc((size_t)out_w * (size_t)out_h * 3u);
  uint8_t *got_rgb = (uint8_t *)malloc((size_t)out_w * (size_t)out_h * 3u);
  uint16_t *strip = (uint16_t *)malloc(GRAY_REDUCE_RGB_STRIP_ELEMS * sizeof(uint16_t));
  assert(rgb && ref && got && tile && ref_rgb && got_rgb && strip);

  fill_pattern(rgb, W, H, seed);
  memset(ref, 0xAA, (size_t)out_w * (size_t)out_h);
  memset(got, 0x55, (size_t)out_w * (size_t)out_h);
  memset(got_rgb, 0x5A, (size_t)out_w * (size_t)out_h * 3u);
  memset(strip, 0xEE, GRAY_REDUCE_RGB_STRIP_ELEMS * sizeof(uint16_t));   /* garbage: must be cleared lazily */
  ref_reduce(rgb, W, H, out_w, out_h, ref);
  ref_reduce_rgb(rgb, W, H, out_w, out_h, ref_rgb);

  gray_reduce_ctx_t ctx;
  assert(gray_reduce_init(&ctx, W, H, out_w, out_h, got));
  if (with_rgb) assert(gray_reduce_enable_rgb(&ctx, got_rgb, strip));

  for (int top = 0; top < H; top += tile_h) {
    int bottom = top + tile_h - 1;
    if (bottom >= H) bottom = H - 1;
    for (int left = 0; left < W; left += tile_w) {
      int right = left + tile_w - 1;
      if (right >= W) right = W - 1;
      const int tw = right - left + 1;
      const int th = bottom - top + 1;
      for (int r = 0; r < th; r++) {
        memcpy(tile + (size_t)r * (size_t)tw * 3u,
               rgb + ((size_t)(top + r) * (size_t)W + (size_t)left) * 3u,
               (size_t)tw * 3u);
      }
      assert(gray_reduce_tile_rgb888(&ctx, tile, left, top, right, bottom));
    }
  }
  assert(gray_reduce_finish(&ctx));

  for (int k = 0; k < out_w * out_h; k++) {
    if (ref[k] != got[k]) {
      fprintf(stderr, "MISMATCH at %dx%d -> %dx%d (tile %dx%d, rgb %d) idx=%d: ref=%u got=%u\n",
              W, H, out_w, out_h, tile_w, tile_h, with_rgb, k, ref[k], got[k]);
      abort();
    }
  }
  if (with_rgb) {
    for (int k = 0; k < out_w * out_h * 3; k++) {
      if (ref_rgb[k] != got_rgb[k]) {
        fprintf(stderr, "RGB MISMATCH at %dx%d -> %dx%d (tile %dx%d) idx=%d: ref=%u got=%u\n",
                W, H, out_w, out_h, tile_w, tile_h, k, ref_rgb[k], got_rgb[k]);
        abort();
      }
    }
  }

  free(strip);
  free(got_rgb);
  free(ref_rgb);
  free(tile);
  free(got);
  free(ref);
  free(rgb);
}

static void check_parity(int W, int H, int out_w, int out_h, int tile_w, int tile_h, uint32_t seed) {
  check_parity_impl(W, H, out_w, out_h, tile_w, tile_h, seed, 0);
}

/* Same frame with the RGB output enabled: RGB must match the per-channel reference and gray must stay identical */
static void check_parity_rgb(int W, int H, int out_w, int out_h, int tile_w, int tile_h, uint32_t seed) {
  check_parity_impl(W, H, out_w, out_h, tile_w, tile_h, seed, 1);
}

int main(void) {
  /* a..d: OV3660 QVGA 320x240 -> 96x96 across all common JPEG MCU sizes */
  check_parity(320, 240, 96, 96, 8, 8, 0x12345678u);
  check_parity(320, 240, 96, 96, 16, 8, 0x87654321u);
  check_parity(320, 240, 96, 96, 16, 16, 0xDEADBEEFu);
  check_parity(320, 240, 96, 96, 8, 16, 0xCAFEBABEu);

  /* e..g: Portrait, smaller, and 1:1 edge cases */
  check_parity(240, 320, 96, 96, 16, 16, 0x11112222u);
  check_parity(160, 120, 96, 96, 16, 8, 0x33334444u);
  check_parity(96, 96, 96, 96, 16, 16, 0x55556666u);

  /* h: Truncated stream (missing last tile) must fail finish() */
  {
    uint8_t out[96 * 96];
    uint8_t tile[16 * 16 * 3];
    memset(tile, 128, sizeof(tile));
    gray_reduce_ctx_t ctx;
    assert(gray_reduce_init(&ctx, 320, 240, 96, 96, out));
    assert(gray_reduce_tile_rgb888(&ctx, tile, 0, 0, 15, 15));
    assert(!gray_reduce_finish(&ctx));
  }

  /* i: Out-of-bounds tile must fail immediately */
  {
    uint8_t out[96 * 96];
    uint8_t tile[16 * 16 * 3];
    memset(tile, 0, sizeof(tile));
    gray_reduce_ctx_t ctx;
    assert(gray_reduce_init(&ctx, 320, 240, 96, 96, out));
    assert(!gray_reduce_tile_rgb888(&ctx, tile, 312, 0, 327, 15));
    assert(!gray_reduce_finish(&ctx));
  }

  /* j: Overlapping/duplicate tile inside crop must fail immediately on non-raster tile */
  {
    uint8_t out[96 * 96];
    uint8_t tile[16 * 16 * 3];
    memset(tile, 64, sizeof(tile));
    gray_reduce_ctx_t ctx;
    assert(gray_reduce_init(&ctx, 320, 240, 96, 96, out));
    assert(gray_reduce_tile_rgb888(&ctx, tile, 0, 0, 15, 15));
    /* Repeating (0,0)-(15,15) instead of advancing to (16,0)-(31,15) must fail immediately */
    assert(!gray_reduce_tile_rgb888(&ctx, tile, 0, 0, 15, 15));
    assert(!gray_reduce_finish(&ctx));
  }

  /* k: Ineligible parameters & maximum inputs (signed overflow guard) */
  {
    uint8_t out[96 * 96];
    gray_reduce_ctx_t ctx;
    assert(!gray_reduce_init(&ctx, 64, 64, 96, 96, out));
    assert(!gray_reduce_init(&ctx, 320, 240, 128, 96, out));
    assert(!gray_reduce_init(&ctx, 320, 240, 0, 96, out));
    assert(!gray_reduce_init(&ctx, 65535, 65535, 1, 1, out));
    assert(!gray_reduce_init(&ctx, 65536, 240, 96, 96, out));
  }

  /* l: Overlap balanced by missing coverage (Codex R2 repro) must be rejected */
  {
    uint8_t out[96 * 96];
    uint8_t tile[16 * 16 * 3];
    memset(tile, 191, sizeof(tile));
    gray_reduce_ctx_t ctx;
    assert(gray_reduce_init(&ctx, 320, 240, 96, 96, out));
    assert(gray_reduce_tile_rgb888(&ctx, tile, 0, 0, 15, 15));
    assert(gray_reduce_tile_rgb888(&ctx, tile, 16, 0, 31, 15));
    assert(gray_reduce_tile_rgb888(&ctx, tile, 32, 0, 47, 15));
    /* Duplicate (32,0)-(47,15) instead of (48,0)-(63,15) must fail immediately */
    assert(!gray_reduce_tile_rgb888(&ctx, tile, 32, 0, 47, 15));
    assert(!gray_reduce_finish(&ctx));
  }

  /* m: Odd non-multiple dimensions with clipped right/bottom edge tiles */
  check_parity(325, 243, 96, 96, 16, 16, 0x77778888u);
  check_parity(319, 239, 96, 96, 16, 8, 0x9999AAAAu);

  /* n: Lazy-clear safety after an aborted decode reusing the same context */
  {
    uint8_t *rgb = (uint8_t *)malloc(320u * 240u * 3u);
    uint8_t ref[96 * 96], got[96 * 96], tile[16 * 16 * 3];
    assert(rgb);
    fill_pattern(rgb, 320, 240, 0xABCDEF01u);
    ref_reduce(rgb, 320, 240, 96, 96, ref);

    gray_reduce_ctx_t ctx;
    /* Start and abort a decode partway through with high pixel values */
    memset(tile, 255, sizeof(tile));
    assert(gray_reduce_init(&ctx, 320, 240, 96, 96, got));
    assert(gray_reduce_tile_rgb888(&ctx, tile, 0, 0, 15, 15));
    assert(gray_reduce_tile_rgb888(&ctx, tile, 16, 0, 31, 15));
    assert(gray_reduce_tile_rgb888(&ctx, tile, 32, 0, 47, 15));
    assert(!gray_reduce_finish(&ctx));

    /* Reuse same ctx for a clean full frame -> must match ref byte-for-byte */
    assert(gray_reduce_init(&ctx, 320, 240, 96, 96, got));
    for (int top = 0; top < 240; top += 16) {
      for (int left = 0; left < 320; left += 16) {
        for (int r = 0; r < 16; r++) {
          memcpy(tile + (size_t)r * 16u * 3u,
                 rgb + ((size_t)(top + r) * 320u + (size_t)left) * 3u, 16u * 3u);
        }
        assert(gray_reduce_tile_rgb888(&ctx, tile, left, top, left + 15, top + 15));
      }
    }
    assert(gray_reduce_finish(&ctx));
    assert(memcmp(ref, got, sizeof(ref)) == 0);
    free(rgb);
  }

  /* o: RGB output (color models) for the same shapes, MCU tilings and clipped edges */
  check_parity_rgb(320, 240, 96, 96, 8, 8, 0x0BADF00Du);
  check_parity_rgb(320, 240, 96, 96, 16, 8, 0x1BADF00Du);
  check_parity_rgb(320, 240, 96, 96, 16, 16, 0x2BADF00Du);
  check_parity_rgb(320, 240, 96, 96, 8, 16, 0x3BADF00Du);
  check_parity_rgb(240, 320, 96, 96, 16, 16, 0x4BADF00Du);
  check_parity_rgb(160, 120, 96, 96, 16, 8, 0x5BADF00Du);
  check_parity_rgb(96, 96, 96, 96, 16, 16, 0x6BADF00Du);
  check_parity_rgb(325, 243, 96, 96, 16, 16, 0x7BADF00Du);
  check_parity_rgb(319, 239, 96, 96, 16, 8, 0x8BADF00Du);
  /* extreme values: all-255 frame keeps every bin sum inside the exact division ranges */
  {
    uint8_t *rgb = (uint8_t *)malloc(320u * 240u * 3u);
    uint8_t gray[96 * 96], out_rgb[96 * 96 * 3], tile[16 * 16 * 3];
    uint16_t *strip = (uint16_t *)malloc(GRAY_REDUCE_RGB_STRIP_ELEMS * sizeof(uint16_t));
    assert(rgb && strip);
    memset(rgb, 255, 320u * 240u * 3u);
    gray_reduce_ctx_t ctx;
    assert(gray_reduce_init(&ctx, 320, 240, 96, 96, gray));
    assert(gray_reduce_enable_rgb(&ctx, out_rgb, strip));
    for (int top = 0; top < 240; top += 16) {
      for (int left = 0; left < 320; left += 16) {
        for (int r = 0; r < 16; r++) memcpy(tile + (size_t)r * 48u, rgb + ((size_t)(top + r) * 320u + (size_t)left) * 3u, 48u);
        assert(gray_reduce_tile_rgb888(&ctx, tile, left, top, left + 15, top + 15));
      }
    }
    assert(gray_reduce_finish(&ctx));
    for (int k = 0; k < 96 * 96 * 3; k++) assert(out_rgb[k] == 255);
    for (int k = 0; k < 96 * 96; k++) assert(gray[k] == 255);
    free(strip);
    free(rgb);
  }

  /* p: RGB cannot be enabled once tiles were processed, nor with missing buffers */
  {
    uint8_t out[96 * 96], out_rgb[96 * 96 * 3], tile[16 * 16 * 3];
    uint16_t *strip = (uint16_t *)malloc(GRAY_REDUCE_RGB_STRIP_ELEMS * sizeof(uint16_t));
    assert(strip);
    memset(tile, 10, sizeof(tile));
    gray_reduce_ctx_t ctx;
    assert(gray_reduce_init(&ctx, 320, 240, 96, 96, out));
    assert(!gray_reduce_enable_rgb(&ctx, NULL, strip));
    assert(!gray_reduce_enable_rgb(&ctx, out_rgb, NULL));
    assert(gray_reduce_tile_rgb888(&ctx, tile, 0, 0, 15, 15));
    assert(!gray_reduce_enable_rgb(&ctx, out_rgb, strip));
    /* re-init clears the RGB state: a gray-only decode after an RGB one must not touch out_rgb */
    assert(gray_reduce_init(&ctx, 320, 240, 96, 96, out));
    assert(ctx.out_rgb == NULL && ctx.strip_rgb == NULL);
    free(strip);
  }

  printf("ALL 26 gray_reduce TESTS (a..p, gray + RGB) PASSED!\n");
  return 0;
}
