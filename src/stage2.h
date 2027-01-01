#ifndef DNGIO_STAGE2_INTERNAL_H
#define DNGIO_STAGE2_INTERNAL_H

#include "libdngio.h"

#include <array>

struct dngio_stage2_plan
{
  size_t pixel_count;
  uint32_t width, top, left, rows, columns, row_pitch, col_pitch;
  unsigned degree;
  std::array<double, 9> coefficients;
  std::array<uint16_t, 65536> table;
};

dngio_status dngio_prepare_polynomial(const uint8_t *bytes, size_t size, uint32_t width,
                                      uint32_t height, unsigned channels, dngio_stage2_plan **plans,
                                      bool raw_units = false, unsigned *plane_count = nullptr);
void dngio_apply_polynomial(const dngio_stage2_plan &plan, uint16_t *samples, unsigned channels);
bool dngio_can_defer_mosaic_stage3(const dngio_opcode_plan &plan);
dngio_status dngio_prepare_dng_opcodes(const void *opcodes, size_t opcode_bytes,
                                      unsigned stage, uint32_t width, uint32_t height,
                                      unsigned channels, double aspect, bool skip_lens,
                                      dngio_opcode_plan **plan);
bool dngio_opcodes_require_copy(const dngio_opcode_plan &plan);

#endif
