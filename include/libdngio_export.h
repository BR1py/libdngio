#ifndef LIBDNGIO_EXPORT_H
#define LIBDNGIO_EXPORT_H

#include "libdngio.h"
#include <stdio.h>

#define DNGIO_EXPORT_SAMPLE_DEPTH 1

#ifdef __cplusplus
extern "C" {
#endif

typedef enum dngio_dng_compression
{
  DNGIO_DNG_UNCOMPRESSED,
  DNGIO_DNG_JXL_LOSSLESS,
  DNGIO_DNG_JXL_LOSSY_TILED,
  DNGIO_DNG_JXL_LOSSY_SINGLE,
  DNGIO_DNG_JPEG_LOSSLESS,
  DNGIO_DNG_JPEG_LOSSY_LINEAR,
  DNGIO_DNG_JXL_LOSSY_LINEAR
} dngio_dng_compression;

typedef struct dngio_dng_metadata dngio_dng_metadata;

typedef struct dngio_jpeg_preview
{
  const uint8_t *data;
  size_t size;
  uint32_t width, height;
} dngio_jpeg_preview;

typedef struct dngio_dng_export_options
{
  dngio_dng_compression compression;
  int jxl_effort;
  float jxl_distance; /* Lossy modes use 0 < distance <= 25. */
  const dngio_dng_metadata *source_metadata; /* Optional. The caller retains ownership. */
  int jpeg_quality; /* Baseline JPEG LinearRaw, 1–100 or 0 for default. */
  dngio_jpeg_preview thumbnail, preview; /* Optional sRGB JPEGs using the raw orientation. */
  int preserve_raw_layout; /* Source DNG and output share the sensor geometry and sample levels. */
  unsigned bits_per_sample; /* 0 uses the codec default. Otherwise 10, 12, 14 or 16, or 8 for baseline JPEG. */
} dngio_dng_export_options;

/* Read embedded metadata from a source RAW or DNG. The returned object can
 * be reused across writes. Requires the DNGIO_EXIF build option. */
dngio_status dngio_read_camera_metadata(const char *source, dngio_dng_metadata **metadata);
void dngio_free_camera_metadata(dngio_dng_metadata *metadata);

typedef struct dngio_bayer_metadata
{
  /* CFA and black levels are in row-major order from the sensor origin.
   * CFA values 0, 1, and 2 mean red, green, and blue. */
  uint8_t cfa[4];
  uint16_t black_level[4], white_level;
  uint16_t orientation, illuminant; /* TIFF orientation (0 defaults to 1) and DNG illuminant. */
  /* XYZ to camera RGB under illuminant, followed by the camera neutral. */
  double color_matrix[9], as_shot_neutral[3];
  /* Top, left, bottom, right in sensor pixels. All zeros use the full image. */
  uint32_t active_area[4];
  const char *unique_camera_model; /* Nonempty printable ASCII. */
  const char *camera_make, *camera_model; /* Optional printable ASCII. */
  const uint8_t *xtrans; /* Optional 36 CFA entries. Uses black_level[0]. */
  double baseline_exposure;
  const char *original_raw_filename;
} dngio_bayer_metadata;

/* Write a classic TIFF DNG to an empty, seekable stream opened with "wb"
 * or "w+b". Stride and capacity count uint16 samples. JPEG XL effort is
 * 1 through 9, or 0 for the encoder default. Lossy modes use distance 1
 * by default. The caller owns the stream and must discard it on failure. */
dngio_status dngio_write_bayer_dng(FILE *output, const uint16_t *samples, size_t capacity,
                                  uint32_t width, uint32_t height, size_t row_stride,
                                  const dngio_bayer_metadata *metadata,
                                  dngio_dng_compression compression, int jxl_effort);

/* Same stream contract. CFA values and levels must fit the requested sample depth. */
dngio_status dngio_write_bayer_dng_with_options(FILE *output, const uint16_t *samples, size_t capacity,
                                               uint32_t width, uint32_t height, size_t row_stride,
                                               const dngio_bayer_metadata *metadata,
                                               const dngio_dng_export_options *options);

/* Write normalized, interleaved, 16-bit camera RGB, with sample stride per row.
 * The black and white levels are implicit. Lower output depths round the
 * normalized values. Use non-mosaic compression. */
dngio_status dngio_write_linear_dng(FILE *output, const uint16_t *samples, size_t capacity,
                                   uint32_t width, uint32_t height, size_t row_stride,
                                   const dngio_bayer_metadata *metadata,
                                   const dngio_dng_export_options *options);

float dngio_jxl_distance_from_quality(float quality);

#ifdef __cplusplus
}
#endif
#endif
