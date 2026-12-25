/* Camera frame provider.
 *
 * A capture task takes JPEG frames from the camera as fast as the sensor delivers them and keeps
 * the newest one. Two consumers read it independently, so neither slows the other down:
 *   - the model: image_provider_get_gray() decodes the JPEG to grayscale, center-crops a square
 *     and box-averages it to the model input size (the training notebook did cv2 grayscale,
 *     square_crop and INTER_AREA on the same kind of JPEG); image_provider_get_frame() also gives
 *     the RGB version of the same crop for color models
 *   - the web video: image_provider_get_jpeg() hands out the JPEG as it is (MJPEG stream)
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Initializes the camera and starts the capture task. Can be called again after a failure.
esp_err_t image_provider_init(void);
// Releases the camera before a new image_provider_init(); does nothing once capturing runs
// (the capture task then supervises the camera itself).
void image_provider_deinit(void);

// Waits for a frame newer than the last one returned here (up to 1 s) and writes an
// out_w x out_h grayscale image (values 0..255) to out.
esp_err_t image_provider_get_gray(int out_w, int out_h, uint8_t *out);

// Same as image_provider_get_gray(), and when rgb is not NULL also writes the RGB version of the same
// frame (out_w x out_h x 3, R G B interleaved, each channel box-averaged over the same bins as the gray
// image) for color models (MODEL_CHANNELS 3). One JPEG decode produces both images.
esp_err_t image_provider_get_frame(int out_w, int out_h, uint8_t *gray, uint8_t *rgb);

// The camera JPEG that the last successful image_provider_get_gray() was decoded from. Only for the task
// that calls image_provider_get_gray(), valid until its next call. Returns false if there is none.
bool image_provider_last_jpeg(const uint8_t **buf, size_t *len);

// Copies the newest JPEG frame that is newer than *seq into *buf, growing it (PSRAM) when needed.
// Waits up to wait_ms. On success *len is the JPEG size and *seq the frame number.
// ESP_ERR_TIMEOUT: no new frame in time; ESP_ERR_NO_MEM: buffer could not grow.
esp_err_t image_provider_get_jpeg(uint8_t **buf, size_t *cap, size_t *len, uint32_t *seq, uint32_t wait_ms);

// Publishes a 96x96 grayscale frame to the /snap_model snapshot buffer and periodic INPUT stats.
// Called by app_core only for frames actually handed to inference.
void image_provider_publish_gray(const uint8_t *gray, int w, int h);

// Copies the most recent 96x96 grayscale model input (9216 bytes) into dst.
// Returns false if dst is NULL, len < 9216, or no frame has been published yet.
bool image_provider_copy_last_gray(uint8_t *dst, size_t len, uint32_t *seq_out);

// Frames per second delivered by the camera (measured over the last ~2 s).
float image_provider_fps(void);

#ifdef __cplusplus
}
#endif
