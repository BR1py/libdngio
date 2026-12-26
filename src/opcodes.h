#ifndef DNGIO_OPCODES_INTERNAL_H
#define DNGIO_OPCODES_INTERNAL_H

#include "stage2.h"

#include <algorithm>
#include <memory>
#include <variant>
#include <vector>

namespace dngio
{
struct Area
{
  uint32_t top, left, bottom, right, plane, planes, row_pitch, col_pitch;
};

struct GainMap : Area
{
  uint32_t rows, cols, map_planes;
  double spacing_y, spacing_x, origin_y, origin_x;
  std::vector<float> gains;
};

struct Vignette
{
  double center_x, center_y, radius, aspect;
  unsigned gain_bits;
  std::vector<uint16_t> gains;
};

struct Polynomial
{
  unsigned plane, planes;
  std::unique_ptr<dngio_stage2_plan, decltype(&dngio_free_stage2)> values;
};

struct Warp
{
  struct Plane
  {
    std::array<double, 15> radial{};
    double tangent_y = 0, tangent_x = 0, min_radius = 0, max_radius = 1;
    bool identity = false;
  };
  unsigned planes;
  bool fisheye, reciprocal;
  double center_x, center_y, radius, aspect;
  std::array<Plane, 3> coefficients{};
};

struct Trim
{
  uint32_t top, left, width, height;
};

struct MapTable
{
  Area area;
  std::vector<uint16_t> values;
};

struct LineAdjustment
{
  Area area;
  bool rows, scale;
  std::vector<float> values;
};

struct BadPixels
{
  unsigned phase, constant;
  bool use_constant;
  std::vector<Trim> regions;
};

using Opcode = std::variant<Polynomial, GainMap, Vignette, Warp, Trim, MapTable, LineAdjustment, BadPixels>;

struct GridPoint
{
  unsigned low, high;
  float fraction;
};

inline GridPoint map_point(uint32_t coord, uint32_t extent, unsigned points, double origin, double spacing)
{
  const auto position = std::clamp(((coord + 0.5) / extent - origin) / spacing,
                                   0.0, double(points - 1));
  const auto low = unsigned(position);
  return {low, std::min(low + 1, points - 1), float(position - low)};
}

}

struct dngio_opcode_plan
{
  unsigned stage, width, height, channels;
  unsigned output_width, output_height, top = 0, left = 0;
  std::vector<dngio::Opcode> ops;
};

#endif
