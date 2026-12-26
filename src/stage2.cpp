#include "stage2.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <new>

static uint32_t be32(const uint8_t *bytes)
{
  return (uint32_t(bytes[0]) << 24) | (uint32_t(bytes[1]) << 16)
         | (uint32_t(bytes[2]) << 8) | uint32_t(bytes[3]);
}

dngio_status dngio_prepare_polynomial(const uint8_t *bytes, size_t size, uint32_t width, uint32_t height,
                                      unsigned channels, dngio_stage2_plan **plans,
                                      bool raw_units, unsigned *plane_count)
{
  if(be32(bytes) != 8 || be32(bytes + 4) != 0x01030000 || (be32(bytes + 8) & ~3U))
    return DNGIO_UNSUPPORTED;
  if(size < 52) return DNGIO_INVALID_ARGUMENT;

  const auto top = be32(bytes + 16), left = be32(bytes + 20);
  const auto bottom = be32(bytes + 24), right = be32(bytes + 28);
  const auto plane = be32(bytes + 32);
  const auto planes = be32(bytes + 36);
  const auto row_pitch = be32(bytes + 40), col_pitch = be32(bytes + 44);
  const auto degree = be32(bytes + 48);
  if(plane >= channels || !planes || planes > channels - plane || (!plane_count && planes != 1)
     || plans[plane])
    return DNGIO_UNSUPPORTED;
  if(top >= bottom || left >= right || bottom > height || right > width
     || !row_pitch || !col_pitch || degree > 8 || size != 52 + 8 * (degree + 1))
    return DNGIO_INVALID_ARGUMENT;

  static_assert(sizeof(double) == 8 && std::numeric_limits<double>::is_iec559);
  double coefficients[9];
  double bound = 0;
  for(unsigned i = 0; i <= degree; ++i)
  {
    const auto coefficient = bytes + 52 + 8 * i;
    const uint64_t bits = (uint64_t(be32(coefficient)) << 32) | be32(coefficient + 4);
    std::memcpy(&coefficients[i], &bits, sizeof(bits));
    bound += std::abs(coefficients[i]) * (raw_units ? std::pow(65535.0, i) : 1.0);
  }
  if(!std::isfinite(bound)) return DNGIO_INVALID_ARGUMENT;

  auto result = new (std::nothrow) dngio_stage2_plan;
  if(!result) return DNGIO_OUT_OF_MEMORY;
  result->pixel_count = size_t(width) * height;
  result->width = width;
  result->top = top;
  result->left = left;
  result->rows = 1 + (bottom - 1 - top) / row_pitch;
  result->columns = 1 + (right - 1 - left) / col_pitch;
  result->row_pitch = row_pitch;
  result->col_pitch = col_pitch;
  result->degree = degree;
  std::copy_n(coefficients, degree + 1, result->coefficients.begin());
  for(size_t i = 0; i < result->table.size(); ++i)
  {
    const double x = raw_units ? double(i) : i / 65535.0;
    double y = coefficients[degree];
    for(unsigned n = degree; n > 0; --n)
      y = y * x + coefficients[n - 1];
    result->table[i] = static_cast<uint16_t>(
        std::clamp(raw_units ? y : y * 65535.0, 0.0, 65535.0) + 0.5);
  }
  plans[plane] = result;
  if(plane_count) *plane_count = planes;
  return DNGIO_OK;
}

static dngio_status prepare_stage2(const void *opcodes, size_t opcode_bytes, uint32_t width,
                                   uint32_t height, unsigned channels, dngio_stage2_plan **plans)
{
  if(!plans) return DNGIO_INVALID_ARGUMENT;
  std::fill_n(plans, channels, nullptr);
  if(!opcodes || opcode_bytes < 4 || !width || !height
     || height > (SIZE_MAX / sizeof(uint16_t) / channels) / width)
    return DNGIO_INVALID_ARGUMENT;

  const auto bytes = static_cast<const uint8_t *>(opcodes);
  const auto count = be32(bytes);
  if(!count || count > channels) return DNGIO_UNSUPPORTED;
  const uint8_t *entry = bytes + 4;
  size_t remaining = opcode_bytes - 4;
  dngio_status status = DNGIO_OK;
  for(unsigned i = 0; i < count; ++i)
  {
    if(remaining < 16 || be32(entry + 12) > remaining - 16)
    {
      status = DNGIO_INVALID_ARGUMENT;
      break;
    }
    const size_t size = 16 + size_t(be32(entry + 12));
    status = dngio_prepare_polynomial(entry, size, width, height, channels, plans);
    if(status != DNGIO_OK) break;
    entry += size;
    remaining -= size;
  }
  if(status == DNGIO_OK && remaining) status = DNGIO_INVALID_ARGUMENT;
  if(status != DNGIO_OK)
    for(unsigned plane = 0; plane < channels; ++plane)
    {
      delete plans[plane];
      plans[plane] = nullptr;
    }
  return status;
}

dngio_status dngio_prepare_stage2_u16(const void *opcodes, size_t opcode_bytes, uint32_t width,
                                     uint32_t height, dngio_stage2_plan **plan)
{
  return prepare_stage2(opcodes, opcode_bytes, width, height, 1, plan);
}

dngio_status dngio_prepare_stage2_rgb_u16(const void *opcodes, size_t opcode_bytes, uint32_t width,
                                         uint32_t height, dngio_stage2_plan *plans[3])
{
  return prepare_stage2(opcodes, opcode_bytes, width, height, 3, plans);
}

void dngio_free_stage2(dngio_stage2_plan *plan)
{
  delete plan;
}

void dngio_apply_polynomial(const dngio_stage2_plan &plan, uint16_t *samples, unsigned channels)
{
  for(uint32_t y = 0; y < plan.rows; ++y)
  {
    auto *row = samples + (size_t(plan.top + y * plan.row_pitch) * plan.width + plan.left) * channels;
    for(uint32_t x = 0; x < plan.columns; ++x)
    {
      auto &sample = row[size_t(x) * plan.col_pitch * channels];
      sample = plan.table[sample];
    }
  }
}

dngio_status dngio_apply_stage2_u16(const dngio_stage2_plan *plan, uint16_t *samples,
                                   size_t sample_capacity, uint32_t *applied)
{
  if(!plan || !samples || sample_capacity < plan->pixel_count || !applied
     || (*applied & DNGIO_APPLIED_OPCODE_LIST_2))
    return DNGIO_INVALID_ARGUMENT;
  dngio_apply_polynomial(*plan, samples, 1);
  *applied |= DNGIO_APPLIED_OPCODE_LIST_2;
  return DNGIO_OK;
}

dngio_status dngio_apply_stage2_rgb_u16(const dngio_stage2_plan *const plans[3], uint16_t *samples,
                                       size_t sample_capacity, uint32_t *applied)
{
  if(!plans || !samples || !applied || (*applied & DNGIO_APPLIED_OPCODE_LIST_2)
     || !(plans[0] || plans[1] || plans[2]))
    return DNGIO_INVALID_ARGUMENT;
  for(unsigned plane = 0; plane < 3; ++plane)
    if(plans[plane] && sample_capacity / 3 < plans[plane]->pixel_count) return DNGIO_INVALID_ARGUMENT;
  for(unsigned plane = 0; plane < 3; ++plane)
    if(plans[plane]) dngio_apply_polynomial(*plans[plane], samples + plane, 3);
  *applied |= DNGIO_APPLIED_OPCODE_LIST_2;
  return DNGIO_OK;
}
