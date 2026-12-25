/* Streaming center-square crop + BT.601 grayscale + box-average reducer (see gray_reduce.h). */
#include "gray_reduce.h"

#include <string.h>

bool gray_reduce_init(gray_reduce_ctx_t *ctx, int src_w, int src_h, int out_w, int out_h, uint8_t *out) {
  if (!ctx || !out || src_w <= 0 || src_h <= 0 || out_w <= 0 || out_h <= 0) return false;
  if (src_w > 65535 || src_h > 65535) return false;
  if (out_w > GRAY_REDUCE_MAX_OUT_W || out_h > GRAY_REDUCE_MAX_OUT_H) return false;

  const int s = (src_w < src_h) ? src_w : src_h;
  /* Require S >= out_w and S >= out_h so integer bins partition [0, S) with no overlap/gaps. */
  if (s < out_w || s < out_h) return false;
  /* Max bin area must fit safely in uint16_t sum (max_bin_area * 255 <= 65535 -> <= 256).
   * Check individual bounds BEFORE multiplying to prevent signed int overflow. */
  const int max_bw = (s + out_w - 1) / out_w;
  const int max_bh = (s + out_h - 1) / out_h;
  if (max_bw > 255 || max_bh > 255 || max_bw * max_bh > 256) return false;
  /* Row pixel counter uint16_t holds S * bin_h. */
  if ((uint32_t)s * (uint32_t)max_bh > 65535u) return false;

  ctx->src_w = src_w;
  ctx->src_h = src_h;
  ctx->out_w = out_w;
  ctx->out_h = out_h;
  ctx->crop_s = s;
  ctx->crop_x0 = (src_w - s) / 2;
  ctx->crop_y0 = (src_h - s) / 2;
  ctx->out = out;

  for (int j = 0; j < out_w; j++) {
    const int xs = ctx->crop_x0 + j * s / out_w;
    int xe = ctx->crop_x0 + (j + 1) * s / out_w;
    if (xe <= xs) xe = xs + 1;
    ctx->bin_xe[j] = (uint16_t)xe;
    ctx->bin_w[j] = (uint8_t)(xe - xs);
  }
  for (int i = 0; i < out_h; i++) {
    const int ys = ctx->crop_y0 + i * s / out_h;
    int ye = ctx->crop_y0 + (i + 1) * s / out_h;
    if (ye <= ys) ye = ys + 1;
    ctx->bin_ye[i] = (uint16_t)ye;
    ctx->bin_h[i] = (uint8_t)(ye - ys);
  }

  /* Strip accumulators are cleared lazily on slot claim; only clear small metadata here. */
  memset(ctx->row_flushed_mask, 0, sizeof(ctx->row_flushed_mask));
  for (int k = 0; k < GRAY_REDUCE_STRIP_ROWS; k++) ctx->slot_row[k] = -1;

  ctx->out_rgb = NULL;
  ctx->strip_rgb = NULL;
  ctx->covered_crop_px = 0;
  ctx->rows_flushed = 0;
  ctx->expected_x = 0;
  ctx->expected_y = 0;
  ctx->mcu_w = 0;
  ctx->mcu_h = 0;
  ctx->error = false;
  return true;
}

bool gray_reduce_enable_rgb(gray_reduce_ctx_t *ctx, uint8_t *out_rgb, uint16_t *strip) {
  if (!ctx || !out_rgb || !strip || ctx->error || ctx->mcu_w != 0) return false;  /* only before the first tile */
  ctx->out_rgb = out_rgb;
  ctx->strip_rgb = strip;
  return true;
}

static int find_bin(const uint16_t *bin_end, int n, int coord) {
  int lo = 0, hi = n - 1;
  while (lo < hi) {
    const int mid = (lo + hi) >> 1;
    if (coord < (int)bin_end[mid]) hi = mid;
    else lo = mid + 1;
  }
  return lo;
}

/* Exact integer division for the 3 QVGA->96x96 bin areas (4, 6, 9) without hardware divider:
 *  - area 4: sum in [0, 1020] -> sum >> 2
 *  - area 6: sum in [0, 1530] -> (sum * 43691) >> 18  (exact for all 0..1530)
 *  - area 9: sum in [0, 2295] -> (sum * 29128) >> 18  (exact for all 0..2295)
 */
static inline uint8_t div_bin_sum(uint32_t sum, uint32_t area) {
  if (area == 4u) return (uint8_t)(sum >> 2);
  if (area == 6u) return (uint8_t)((sum * 43691u) >> 18);
  if (area == 9u) return (uint8_t)((sum * 29128u) >> 18);
  return (uint8_t)(sum / area);
}

static void flush_row(gray_reduce_ctx_t *ctx, int slot, int out_row) {
  uint8_t *dst = ctx->out + (size_t)out_row * (size_t)ctx->out_w;
  const uint16_t *sums = ctx->strip_sum[slot];
  const uint32_t bh = ctx->bin_h[out_row];
  const uint8_t *bw = ctx->bin_w;
  const int ow = ctx->out_w;
  if (bh == 2u) {
    for (int j = 0; j < ow; j++) {
      const uint32_t s = sums[j];
      dst[j] = (bw[j] == 2u) ? (uint8_t)(s >> 2)
                             : (bw[j] == 3u ? (uint8_t)((s * 43691u) >> 18) : (uint8_t)(s / (2u * bw[j])));
    }
  } else if (bh == 3u) {
    for (int j = 0; j < ow; j++) {
      const uint32_t s = sums[j];
      dst[j] = (bw[j] == 2u) ? (uint8_t)((s * 43691u) >> 18)
                             : (bw[j] == 3u ? (uint8_t)((s * 29128u) >> 18) : (uint8_t)(s / (3u * bw[j])));
    }
  } else {
    for (int j = 0; j < ow; j++) {
      dst[j] = div_bin_sum(sums[j], bh * (uint32_t)bw[j]);
    }
  }
  if (ctx->out_rgb) {
    uint8_t *drgb = ctx->out_rgb + (size_t)out_row * (size_t)ow * 3u;
    const uint16_t *srgb = ctx->strip_rgb + (size_t)slot * GRAY_REDUCE_MAX_OUT_W * 3u;
    for (int j = 0; j < ow; j++) {
      const uint32_t area = bh * (uint32_t)bw[j];
      drgb[3 * j + 0] = div_bin_sum(srgb[3 * j + 0], area);
      drgb[3 * j + 1] = div_bin_sum(srgb[3 * j + 1], area);
      drgb[3 * j + 2] = div_bin_sum(srgb[3 * j + 2], area);
    }
  }
  ctx->slot_row[slot] = -1;
  ctx->row_flushed_mask[out_row >> 5] |= (1u << (out_row & 31));
  ctx->rows_flushed++;
}

bool gray_reduce_tile_rgb888(gray_reduce_ctx_t *ctx, const uint8_t *rgb,
                             int left, int top, int right, int bottom) {
  if (!ctx || !rgb || ctx->error) return false;
  if (left < 0 || top < 0 || right < left || bottom < top || right >= ctx->src_w || bottom >= ctx->src_h) {
    ctx->error = true;
    return false;
  }

  /* Enforce strict raster MCU tiling coverage before touching accumulators. */
  if (ctx->mcu_w == 0) {
    if (left != 0 || top != 0) {
      ctx->error = true;
      return false;
    }
    ctx->mcu_w = right - left + 1;
    ctx->mcu_h = bottom - top + 1;
  }
  if (ctx->expected_y >= ctx->src_h || left != ctx->expected_x || top != ctx->expected_y) {
    ctx->error = true;
    return false;
  }
  const int exp_right = (ctx->expected_x + ctx->mcu_w < ctx->src_w)
                            ? (ctx->expected_x + ctx->mcu_w - 1)
                            : (ctx->src_w - 1);
  const int exp_bottom = (ctx->expected_y + ctx->mcu_h < ctx->src_h)
                             ? (ctx->expected_y + ctx->mcu_h - 1)
                             : (ctx->src_h - 1);
  if (right != exp_right || bottom != exp_bottom) {
    ctx->error = true;
    return false;
  }
  if (right + 1 < ctx->src_w) {
    ctx->expected_x = right + 1;
  } else {
    ctx->expected_x = 0;
    ctx->expected_y = bottom + 1;
  }

  const int cx0 = ctx->crop_x0;
  const int cy0 = ctx->crop_y0;
  const int cx1 = cx0 + ctx->crop_s - 1;
  const int cy1 = cy0 + ctx->crop_s - 1;

  /* Tile completely outside center crop: valid no-op */
  if (right < cx0 || left > cx1 || bottom < cy0 || top > cy1) return true;

  const int x_start = (left > cx0) ? left : cx0;
  const int x_end = (right < cx1) ? right : cx1;
  const int y_start = (top > cy0) ? top : cy0;
  const int y_end = (bottom < cy1) ? bottom : cy1;

  const int tile_w = right - left + 1;
  const int span_x = x_end - x_start + 1;
  const int j_start = find_bin(ctx->bin_xe, ctx->out_w, x_start);
  int out_row = find_bin(ctx->bin_ye, ctx->out_h, y_start);

  for (int y = y_start; y <= y_end; y++) {
    while (out_row + 1 < ctx->out_h && y >= (int)ctx->bin_ye[out_row]) out_row++;
    const int slot = out_row & (GRAY_REDUCE_STRIP_ROWS - 1);
    if (ctx->row_flushed_mask[out_row >> 5] & (1u << (out_row & 31))) {
      ctx->error = true;
      return false;
    }
    if (ctx->slot_row[slot] != out_row) {
      if (ctx->slot_row[slot] != -1) {
        /* Active strip slot still occupied by an unflushed row: cannot safely continue */
        ctx->error = true;
        return false;
      }
      memset(ctx->strip_sum[slot], 0, (size_t)ctx->out_w * sizeof(uint16_t));
      if (ctx->strip_rgb) {
        memset(ctx->strip_rgb + (size_t)slot * GRAY_REDUCE_MAX_OUT_W * 3u, 0, (size_t)ctx->out_w * 3u * sizeof(uint16_t));
      }
      ctx->row_px_done[slot] = 0;
      ctx->slot_row[slot] = (int16_t)out_row;
    }

    uint16_t *sums = ctx->strip_sum[slot];
    const uint8_t *p = rgb + ((size_t)(y - top) * (size_t)tile_w + (size_t)(x_start - left)) * 3u;
    int j = j_start;
    int next_xe = (int)ctx->bin_xe[j];
    if (ctx->strip_rgb) {
      uint16_t *srgb = ctx->strip_rgb + (size_t)slot * GRAY_REDUCE_MAX_OUT_W * 3u;
      for (int x = x_start; x <= x_end; x++, p += 3) {
        if (x >= next_xe) {
          j++;
          next_xe = (int)ctx->bin_xe[j];
        }
        sums[j] = (uint16_t)(sums[j] + ((77u * p[0] + 150u * p[1] + 29u * p[2]) >> 8));
        srgb[3 * j + 0] = (uint16_t)(srgb[3 * j + 0] + p[0]);
        srgb[3 * j + 1] = (uint16_t)(srgb[3 * j + 1] + p[1]);
        srgb[3 * j + 2] = (uint16_t)(srgb[3 * j + 2] + p[2]);
      }
    } else {
      for (int x = x_start; x <= x_end; x++, p += 3) {
        if (x >= next_xe) {
          j++;
          next_xe = (int)ctx->bin_xe[j];
        }
        sums[j] = (uint16_t)(sums[j] + ((77u * p[0] + 150u * p[1] + 29u * p[2]) >> 8));
      }
    }

    ctx->row_px_done[slot] = (uint16_t)(ctx->row_px_done[slot] + (uint16_t)span_x);
    ctx->covered_crop_px += (uint32_t)span_x;

    const uint16_t row_total_px = (uint16_t)((uint32_t)ctx->crop_s * (uint32_t)ctx->bin_h[out_row]);
    if (ctx->row_px_done[slot] == row_total_px) {
      flush_row(ctx, slot, out_row);
    } else if (ctx->row_px_done[slot] > row_total_px) {
      ctx->error = true;
      return false;
    }
  }
  return true;
}

bool gray_reduce_finish(const gray_reduce_ctx_t *ctx) {
  if (!ctx || ctx->error) return false;
  const uint32_t expected_px = (uint32_t)ctx->crop_s * (uint32_t)ctx->crop_s;
  return (ctx->expected_x == 0) && (ctx->expected_y == ctx->src_h) &&
         (ctx->covered_crop_px == expected_px) && (ctx->rows_flushed == ctx->out_h);
}
