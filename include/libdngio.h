#ifndef DNGIO_H
#define DNGIO_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Return the linked library's version as a NUL-terminated string.
 * The library owns the string. */
const char *dngio_version(void);

typedef enum dngio_status
{
  DNGIO_OK,
  DNGIO_INVALID_ARGUMENT,
  DNGIO_UNSUPPORTED,
  DNGIO_DECODE_ERROR,
  DNGIO_OUT_OF_MEMORY,
  DNGIO_OPENCL_ERROR,
  DNGIO_ENCODE_ERROR,
  DNGIO_IO_ERROR
} dngio_status;

/* Decode a single monochrome JPEG XL strip or tile into caller-owned storage.
 * Values retain their codestream bit depth and storage order. The caller
 * selects the raw IFD and handles any DNG metadata and opcodes.
 * Output contents are unspecified on error.
 */
dngio_status dngio_decode_jxl_u16(const void *compressed, size_t compressed_bytes,
                                           uint32_t width, uint32_t height,
                                           uint16_t *samples, size_t sample_capacity);

/* Same decode with a maximum thread count. Values below 2 run serially. */
dngio_status dngio_decode_jxl_u16_threaded(const void *compressed, size_t compressed_bytes,
                                            uint32_t width, uint32_t height,
                                            uint16_t *samples, size_t sample_capacity,
                                            unsigned max_threads);

/* Decode an integer JPEG XL strip or tile to the full uint16 range.
 * Supports one channel or three interleaved channels. */
dngio_status dngio_decode_jxl_full_u16(const void *compressed, size_t compressed_bytes,
                                      uint32_t width, uint32_t height, unsigned channels,
                                      uint16_t *samples, size_t sample_capacity,
                                      unsigned max_threads);

/* Restore sensor order after assembling the strips or tiles of the entire
 * raw IFD. Source and destination must be separate, non-overlapping arrays
 * of at least sample_capacity samples. Use 1 for an uninterleaved axis.
 * Sample values are copied unchanged.
 */
dngio_status dngio_restore_sensor_order_u16(const uint16_t *stored, uint16_t *sensor,
                                                      uint32_t width, uint32_t height,
                                                      uint32_t row_fields, uint32_t column_fields,
                                                      size_t sample_capacity);

typedef struct dngio_stage2_plan dngio_stage2_plan;

enum
{
  DNGIO_APPLIED_OPCODE_LIST_1 = 1u,
  DNGIO_APPLIED_OPCODE_LIST_2 = 1u << 1,
  DNGIO_APPLIED_OPCODE_LIST_3 = 1u << 2
};

/* Prepare an OpcodeList2 containing exactly one MapPolynomial for a
 * single-plane Stage 2 image. Dimensions refer to the active area. */
dngio_status dngio_prepare_stage2_u16(const void *opcodes, size_t opcode_bytes,
                                     uint32_t width, uint32_t height, dngio_stage2_plan **plan);
/* Prepare an RGB OpcodeList2 with at most one MapPolynomial per plane.
 * The caller owns each non-null plan returned on success. */
dngio_status dngio_prepare_stage2_rgb_u16(const void *opcodes, size_t opcode_bytes,
                                         uint32_t width, uint32_t height,
                                         dngio_stage2_plan *plans[3]);
void dngio_free_stage2(dngio_stage2_plan *plan);

/* Apply to packed, normalized uint16 samples (0 is black, 65535 is 1.0).
 * Initialize applied to 0 for each fresh buffer. Success sets the list bit
 * and a subsequent call with that bit set rejects duplicate processing. */
dngio_status dngio_apply_stage2_u16(const dngio_stage2_plan *plan, uint16_t *samples,
                                   size_t sample_capacity, uint32_t *applied);
dngio_status dngio_apply_stage2_rgb_u16(const dngio_stage2_plan *const plans[3], uint16_t *samples,
                                       size_t sample_capacity, uint32_t *applied);

typedef struct dngio_opcode_plan dngio_opcode_plan;

/* Prepare an ordered list of table, polynomial, gain, trim, and per-axis
 * corrections. Stage 1 uses raw sample units and supports bad-pixel
 * correction on single-channel Bayer buffers. Stage 3 also
 * supports FixVignetteRadial, WarpRectilinear, WarpRectilinear2, and
 * WarpFisheye. Dimensions refer to the full Stage 1 image, Stage 2 active
 * area, or Stage 3 RGB image. Unsupported entries reject the whole list. */
dngio_status dngio_prepare_opcodes_u16(const void *opcodes, size_t opcode_bytes,
                                      unsigned stage, uint32_t width, uint32_t height,
                                      unsigned channels, double pixel_aspect,
                                      dngio_opcode_plan **plan);
void dngio_free_opcodes(dngio_opcode_plan *plan);

/* Report the final extent and its offset in the input image. TrimBounds
 * packs the output rows at the start of the buffer and rebases subsequent
 * opcodes to the new origin. Each output argument is optional. */
void dngio_opcode_output_bounds(const dngio_opcode_plan *plan, uint32_t *left, uint32_t *top,
                                uint32_t *width, uint32_t *height);

/* Apply to uint16 samples. Stages 2 and 3 use normalized samples.
 * Pixel stride counts uint16 samples
 * and may include padding channels. Applied tracks each stage separately. */
dngio_status dngio_apply_opcodes_u16(const dngio_opcode_plan *plan, uint16_t *samples,
                                    size_t sample_capacity, unsigned pixel_stride,
                                    uint32_t *applied);

/* Apply a Stage 3 plan to a full, demosaiced, interleaved float RGB image.
 * The samples are in normalized raw units. MapTable indexes its uint16
 * lookup table using the nearest sample code in [0, 65535].
 * Pixel stride counts float samples and may include padding channels. */
dngio_status dngio_apply_stage3_f32(const dngio_opcode_plan *plan, float *samples,
                                   size_t sample_capacity, unsigned pixel_stride,
                                   uint32_t *applied);

#ifdef __cplusplus
}
#endif

#endif
