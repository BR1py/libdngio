#include "opcodes.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <new>
#include <type_traits>

using namespace dngio;

namespace
{
uint32_t be32(const uint8_t *p)
{
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}

double be_double(const uint8_t *p)
{
  const uint64_t bits = (uint64_t(be32(p)) << 32) | be32(p + 4);
  double value;
  std::memcpy(&value, &bits, sizeof(value));
  return value;
}

float be_float(const uint8_t *p)
{
  const auto bits = be32(p);
  float value;
  std::memcpy(&value, &bits, sizeof(value));
  return value;
}


Area read_area(const uint8_t *p)
{
  return {be32(p), be32(p + 4), be32(p + 8), be32(p + 12), be32(p + 16), be32(p + 20),
          be32(p + 24), be32(p + 28)};
}

bool valid_area(const Area &area, unsigned width, unsigned height, unsigned channels)
{
  return area.top < area.bottom && area.bottom <= height && area.left < area.right
         && area.right <= width && area.plane < channels && area.planes
         && area.planes <= channels - area.plane && area.row_pitch && area.col_pitch;
}

dngio_status read_adjustment(const uint8_t *p, size_t size, unsigned width, unsigned height,
                             unsigned channels, unsigned opcode, std::vector<Opcode> &ops)
{
  if(size < 36) return DNGIO_INVALID_ARGUMENT;
  auto area = read_area(p);
  const auto count = be32(p + 32);
  if(opcode == 7)
  {
    if(!area.top && !area.left && !area.bottom && !area.right
       && area.row_pitch == 1 && area.col_pitch == 1)
    {
      area.bottom = height;
      area.right = width;
    }
    if(!valid_area(area, width, height, channels) || !count || count > 65536
       || size - 36 != size_t(count) * 2)
      return DNGIO_INVALID_ARGUMENT;
    MapTable table{area, std::vector<uint16_t>(count)};
    for(size_t i = 0; i < count; ++i)
      table.values[i] = (uint16_t(p[36 + i * 2]) << 8) | p[37 + i * 2];
    ops.emplace_back(std::move(table));
  }
  else
  {
    if(!valid_area(area, width, height, channels)) return DNGIO_INVALID_ARGUMENT;
    const bool rows = (opcode % 2) == 0;
    const auto expected = rows ? 1 + (area.bottom - 1 - area.top) / area.row_pitch
                               : 1 + (area.right - 1 - area.left) / area.col_pitch;
    if(count != expected || uint64_t(count) * 4 != size - 36) return DNGIO_INVALID_ARGUMENT;
    LineAdjustment line{area, rows, opcode >= 12, std::vector<float>(count)};
    for(size_t i = 0; i < count; ++i)
    {
      const auto value = be_float(p + 36 + i * 4);
      if(!std::isfinite(value)) return DNGIO_INVALID_ARGUMENT;
      line.values[i] = value;
    }
    ops.emplace_back(std::move(line));
  }
  return DNGIO_OK;
}

dngio_status read_bad_pixels(const uint8_t *p, size_t size, unsigned width, unsigned height,
                             bool constant, std::vector<Opcode> &ops)
{
  if(size < (constant ? 8 : 12)) return DNGIO_INVALID_ARGUMENT;
  BadPixels bad{be32(p + (constant ? 4 : 0)), constant ? be32(p) : 0, constant, {}};
  if(bad.phase > 3) return DNGIO_INVALID_ARGUMENT;
  if(constant)
  {
    if(size != 8 || bad.constant > UINT16_MAX) return DNGIO_INVALID_ARGUMENT;
  }
  else
  {
    const auto points = be32(p + 4), rects = be32(p + 8);
    if(uint64_t(points) * 8 + uint64_t(rects) * 16 != size - 12) return DNGIO_INVALID_ARGUMENT;
    p += 12;
    for(unsigned i = 0; i < points; ++i, p += 8)
    {
      const auto top = be32(p), left = be32(p + 4);
      if(top >= height || left >= width) return DNGIO_INVALID_ARGUMENT;
      bad.regions.push_back({top, left, 1, 1});
    }
    uint64_t remaining_area = std::min(uint64_t(width) * height, UINT64_MAX / 8) * 8;
    if(points > remaining_area) return DNGIO_UNSUPPORTED;
    remaining_area -= points;
    for(unsigned i = 0; i < rects; ++i, p += 16)
    {
      const auto top = be32(p), left = be32(p + 4), bottom = be32(p + 8), right = be32(p + 12);
      if(top >= bottom || left >= right || bottom > height || right > width) return DNGIO_INVALID_ARGUMENT;
      const auto area = uint64_t(bottom - top) * (right - left);
      // Limit repeated work from overlapping defect regions.
      if(area > remaining_area) return DNGIO_UNSUPPORTED;
      remaining_area -= area;
      bad.regions.push_back({top, left, right - left, bottom - top});
    }
  }
  ops.emplace_back(std::move(bad));
  return DNGIO_OK;
}

template<typename Sample>
void apply_trim(const Trim &trim, uint32_t width, Sample *samples, size_t stride)
{
  for(uint32_t y = 0; y < trim.height; ++y)
    std::memmove(samples + size_t(y) * trim.width * stride,
                 samples + (size_t(y + trim.top) * width + trim.left) * stride,
                 size_t(trim.width) * stride * sizeof(Sample));
}

dngio_status read_warp(const uint8_t *p, size_t size, uint32_t width, uint32_t height,
                       double aspect, unsigned opcode, std::vector<Opcode> &ops)
{
  if(size < 20) return DNGIO_INVALID_ARGUMENT;
  if(width < 5 || height < 5) return DNGIO_UNSUPPORTED;
  const auto planes = be32(p);
  const bool fisheye = opcode == 2, version2 = opcode == 14;
  const unsigned terms = fisheye ? 4 : version2 ? 19 : 6;
  const unsigned trailer = version2 ? 4 : 0;
  if((planes != 1 && planes != 3) || size != 20 + 8 * planes * terms + trailer)
    return DNGIO_INVALID_ARGUMENT;
  const auto cx = be_double(p + size - trailer - 16), cy = be_double(p + size - trailer - 8);
  if(!std::isfinite(cx) || !std::isfinite(cy) || cx < 0 || cx > 1 || cy < 0 || cy > 1)
    return DNGIO_INVALID_ARGUMENT;
  const auto square_height = std::round(height / aspect);
  const auto radius = std::hypot(width * std::max(cx, 1 - cx), square_height * std::max(cy, 1 - cy));
  if(!std::isfinite(radius) || square_height < 1) return DNGIO_INVALID_ARGUMENT;
  const auto reciprocal = version2 ? be32(p + size - 4) : 0;
  if(reciprocal > 1) return DNGIO_INVALID_ARGUMENT;
  Warp warp{planes, fisheye, reciprocal != 0, cx * width, cy * height, radius, aspect};
  for(unsigned plane = 0; plane < planes; ++plane)
  {
    std::array<double, 19> values{};
    for(unsigned i = 0; i < terms; ++i)
    {
      const auto k = be_double(p + 4 + 8 * (plane * terms + i));
      if(!std::isfinite(k) || std::abs(k) > 1024) return DNGIO_INVALID_ARGUMENT;
      values[i] = k;
    }
    auto &params = warp.coefficients[plane];
    if(version2)
    {
      std::copy_n(values.begin(), params.radial.size(), params.radial.begin());
      params.tangent_y = values[15];
      params.tangent_x = values[16];
      params.min_radius = values[17];
      params.max_radius = values[18];
      if(params.min_radius < 0 || params.min_radius >= params.max_radius || params.max_radius > 1)
        return DNGIO_INVALID_ARGUMENT;
      if(reciprocal)
      {
        double lower_bound = params.radial[0];
        for(unsigned i = 1; i < params.radial.size(); ++i)
          lower_bound += std::min(params.radial[i], 0.0) * std::pow(params.max_radius, i);
        if(lower_bound <= 1e-8) return DNGIO_UNSUPPORTED;
      }
    }
    else if(fisheye)
      std::copy_n(values.begin(), 4, params.radial.begin());
    else
    {
      for(unsigned i = 0; i < 4; ++i) params.radial[2 * i] = values[i];
      params.tangent_y = values[4];
      params.tangent_x = values[5];
    }
    params.identity = !fisheye && params.radial[0] == 1 && !params.tangent_x && !params.tangent_y
        && std::all_of(params.radial.begin() + 1, params.radial.end(), [](double k) { return k == 0; });
  }
  ops.emplace_back(std::move(warp));
  return DNGIO_OK;
}

dngio_status read_gain_map(const uint8_t *p, size_t size, uint32_t width,
                           uint32_t height, unsigned channels, std::vector<Opcode> &ops)
{
  if(size < 76) return DNGIO_INVALID_ARGUMENT;
  GainMap map{read_area(p),
              be32(p + 32), be32(p + 36), be32(p + 72),
              be_double(p + 40), be_double(p + 48), be_double(p + 56), be_double(p + 64), {}};
  if(map.rows == 1)
  {
    map.spacing_y = 1;
    map.origin_y = 0;
  }
  if(map.cols == 1)
  {
    map.spacing_x = 1;
    map.origin_x = 0;
  }
  if(!map.top && !map.left && !map.bottom && !map.right)
  {
    map.bottom = height;
    map.right = width;
  }
  if(!valid_area(map, width, height, channels) || !map.rows || !map.cols || !map.map_planes
     || map.map_planes > channels
     || !std::isfinite(map.spacing_y) || map.spacing_y <= 0
     || !std::isfinite(map.spacing_x) || map.spacing_x <= 0
     || !std::isfinite(map.origin_y) || !std::isfinite(map.origin_x)
     || map.rows > (size - 76) / 4 / map.cols / map.map_planes)
    return DNGIO_INVALID_ARGUMENT;

  const size_t count = size_t(map.rows) * map.cols * map.map_planes;
  if(count * 4 != size - 76) return DNGIO_INVALID_ARGUMENT;
  map.gains.resize(count);
  for(size_t i = 0; i < count; ++i)
  {
    const auto gain = be_float(p + 76 + i * 4);
    if(!std::isfinite(gain) || gain < 0) return DNGIO_INVALID_ARGUMENT;
    map.gains[i] = gain;
  }
  ops.emplace_back(std::move(map));
  return DNGIO_OK;
}

dngio_status read_vignette(const uint8_t *p, size_t size, uint32_t width,
                           uint32_t height, double aspect, std::vector<Opcode> &ops)
{
  if(size != 56) return DNGIO_INVALID_ARGUMENT;
  std::array<double, 5> coefficients;
  for(unsigned i = 0; i < coefficients.size(); ++i)
  {
    coefficients[i] = be_double(p + i * 8);
    if(!std::isfinite(coefficients[i])) return DNGIO_INVALID_ARGUMENT;
  }
  const auto cx = be_double(p + 40), cy = be_double(p + 48);
  if(!std::isfinite(cx) || !std::isfinite(cy) || cx < 0 || cx > 1 || cy < 0 || cy > 1)
    return DNGIO_INVALID_ARGUMENT;

  const auto radius = std::hypot(width * std::max(cx, 1 - cx), height * std::max(cy, 1 - cy) / aspect);
  if(!std::isfinite(radius) || radius <= 0) return DNGIO_INVALID_ARGUMENT;
  Vignette vignette{cx * width, cy * height, radius, aspect, 15, {}};
  const auto evaluate = [&coefficients](double x)
  {
    double sum = 0;
    for(auto i = coefficients.rbegin(); i != coefficients.rend(); ++i)
      sum = x * (sum + *i);
    return 1 + sum;
  };
  constexpr unsigned table_max = 65536;
  std::vector<double> factors(table_max + 1);
  double max_factor = 1;
  for(unsigned i = 0; i <= table_max; ++i)
  {
    const auto factor = evaluate(double(i) / table_max);
    if(!std::isfinite(factor) || factor < 0 || factor > UINT16_MAX) return DNGIO_INVALID_ARGUMENT;
    factors[i] = factor;
    max_factor = std::max(max_factor, factor);
  }
  while(std::ldexp(max_factor, vignette.gain_bits) > UINT16_MAX) --vignette.gain_bits;
  vignette.gains.resize(table_max + 1);
  for(unsigned i = 0; i <= table_max; ++i)
    vignette.gains[i] = uint16_t(std::lround(std::ldexp(factors[i], vignette.gain_bits)));
  ops.emplace_back(std::move(vignette));
  return DNGIO_OK;
}


template<typename Sample>
Sample corrected_sample(double value)
{
  if constexpr(std::is_same_v<Sample, float>)
    return float(value);
  else
    return uint16_t(std::clamp(value, 0.0, double(UINT16_MAX)) + 0.5);
}

template<typename Sample, typename Transform>
void apply_area(const Area &area, unsigned width, Sample *samples, size_t stride, Transform transform)
{
  for(uint64_t y = area.top; y < area.bottom; y += area.row_pitch)
    for(uint64_t x = area.left; x < area.right; x += area.col_pitch)
    {
      auto *pixel = samples + (size_t(y) * width + x) * stride;
      for(unsigned p = area.plane; p < area.plane + area.planes; ++p)
        pixel[p] = transform(pixel[p], x, y);
    }
}

template<typename Sample>
void apply_table(const MapTable &table, unsigned width, Sample *samples, size_t stride)
{
  apply_area(table.area, width, samples, stride, [&](Sample value, unsigned, unsigned) -> Sample
  {
    if constexpr(std::is_same_v<Sample, float>)
    {
      if(std::isnan(value)) return value;
      const auto index = size_t(std::clamp(double(value), 0.0, 1.0) * UINT16_MAX + 0.5);
      return table.values[std::min(index, table.values.size() - 1)] / float(UINT16_MAX);
    }
    else
      return table.values[std::min(size_t(value), table.values.size() - 1)];
  });
}

template<typename Sample>
void apply_line_adjustment(const LineAdjustment &line, unsigned width, Sample *samples, size_t stride)
{
  const auto &area = line.area;
  constexpr double delta_unit = std::is_same_v<Sample, float> ? 1.0 / UINT16_MAX : 1.0;
  apply_area(area, width, samples, stride, [&](Sample value, unsigned x, unsigned y)
  {
    const auto index = line.rows ? (y - area.top) / area.row_pitch : (x - area.left) / area.col_pitch;
    const double factor = line.values[index];
    return corrected_sample<Sample>(line.scale ? value * factor : value + factor * delta_unit);
  });
}

void repair_runs(uint16_t *samples, uint16_t *mask, unsigned length, size_t step, unsigned stride)
{
  for(unsigned phase = 0; phase < 2; ++phase)
  {
    uint64_t previous = length;
    for(uint64_t pos = phase; pos < length;)
    {
      if(!mask[pos * step])
      {
        previous = pos;
        pos += 2;
        continue;
      }
      const auto first = pos;
      do pos += 2;
      while(pos < length && mask[pos * step]);
      if(previous >= length && pos >= length) break;
      const auto from = samples[(previous < length ? previous : pos) * step * stride];
      const auto to = samples[(pos < length ? pos : previous) * step * stride];
      for(auto i = first; i < pos; i += 2)
      {
        const auto weight = double(i - first + 2) / (pos - first + 2);
        samples[i * step * stride] = corrected_sample<uint16_t>(from + (to - from) * weight);
        mask[i * step] = 0;
      }
    }
  }
}

void repair_bad_pixels(const BadPixels &bad, unsigned width, unsigned height, uint16_t *samples,
                       unsigned stride, uint16_t *mask)
{
  const size_t pixels = size_t(width) * height;
  if(bad.use_constant)
  {
    for(size_t i = 0; i < pixels; ++i) mask[i] = samples[i * stride] == bad.constant;
  }
  else
  {
    std::fill_n(mask, pixels, 0);
    for(const auto &rect : bad.regions)
      for(unsigned y = rect.top; y < rect.top + rect.height; ++y)
        std::fill_n(mask + size_t(y) * width + rect.left, rect.width, 1);
  }

  const auto repeat = [](int64_t coord, unsigned extent)
  {
    if(coord < 0) return uint32_t(coord) & 1;
    if(coord >= extent) return extent - 2 + ((uint32_t(coord) - extent) & 1);
    return uint32_t(coord);
  };
  constexpr int green[][2] = {{-1, -1}, {-1, 1}, {1, -1}, {1, 1}};
  constexpr int red_blue[][2] = {{-2, 0}, {2, 0}, {0, -2}, {0, 2}};
  for(unsigned y = 0; y < height; ++y)
    for(unsigned x = 0; x < width; ++x)
    {
      const auto pixel = size_t(y) * width + x;
      if(!mask[pixel]) continue;
      const bool is_green = ((y ^ x ^ bad.phase ^ (bad.phase >> 1)) & 1) == 0;
      const auto &neighbors = is_green ? green : red_blue;
      unsigned count = 0, sum = 0;
      for(const auto &offset : neighbors)
      {
        const auto row = int64_t(y) + offset[0], col = int64_t(x) + offset[1];
        if(!bad.use_constant && (row < 0 || row >= height || col < 0 || col >= width)) continue;
        const auto neighbor = size_t(repeat(row, height)) * width + repeat(col, width);
        if(mask[neighbor]) continue;
        sum += samples[neighbor * stride];
        ++count;
      }
      if(count)
      {
        samples[pixel * stride] = uint16_t((sum + count / 2) / count);
        mask[pixel] = 2;
      }
    }

  if(bad.use_constant) return;
  // Use same-phase interpolation for regions wider than the local stencil.
  for(size_t i = 0; i < pixels; ++i) mask[i] &= 1;
  for(unsigned y = 0; y < height; ++y)
    repair_runs(samples + size_t(y) * width * stride, mask + size_t(y) * width, width, 1, stride);
  for(unsigned x = 0; x < width; ++x)
    repair_runs(samples + size_t(x) * stride, mask + x, height, width, stride);
}

template<typename Sample>
void apply_gain_map(const GainMap &map, uint32_t width, uint32_t height,
                     Sample *samples, size_t stride)
{
  const auto gain_at = [&map](unsigned x, unsigned y, unsigned plane)
  {
    return map.gains[(size_t(y) * map.cols + x) * map.map_planes + plane];
  };
  for(uint64_t row = map.top; row < map.bottom; row += map.row_pitch)
  {
    const auto y = map_point(row, height, map.rows, map.origin_y, map.spacing_y);
    for(uint64_t col = map.left; col < map.right; col += map.col_pitch)
    {
      const auto x = map_point(col, width, map.cols, map.origin_x, map.spacing_x);
      auto *pixel = samples + (size_t(row) * width + col) * stride;
      for(unsigned plane = map.plane; plane < map.plane + map.planes; ++plane)
      {
        const auto p = std::min(plane, map.map_planes - 1);
        const auto left = gain_at(x.low, y.low, p) * (1.0 - y.fraction)
                          + double(gain_at(x.low, y.high, p)) * y.fraction;
        const auto right = gain_at(x.high, y.low, p) * (1.0 - y.fraction)
                           + double(gain_at(x.high, y.high, p)) * y.fraction;
        const auto gain = left * (1.0 - x.fraction) + right * x.fraction;
        pixel[plane] = corrected_sample<Sample>(pixel[plane] * gain);
      }
    }
  }
}

template<typename Sample>
void apply_vignette(const Vignette &vignette, uint32_t width, uint32_t height,
                     unsigned channels, Sample *samples, size_t stride)
{
  const auto norm = std::ldexp(1.0, -int(vignette.gain_bits));
  for(uint32_t y = 0; y < height; ++y)
  {
    const auto dy = std::llround(65536 * ((y + 0.5 - vignette.center_y) / vignette.aspect)
                                  / vignette.radius);
    for(uint32_t x = 0; x < width; ++x)
    {
      const auto dx = std::llround(65536 * (x + 0.5 - vignette.center_x) / vignette.radius);
      const auto index = std::min<int64_t>(65536, (dx * dx + dy * dy + 32768) / 65536);
      const auto gain = vignette.gains[index] * norm;
      auto *pixel = samples + (size_t(y) * width + x) * stride;
      for(unsigned plane = 0; plane < channels; ++plane)
        pixel[plane] = corrected_sample<Sample>(pixel[plane] * gain);
    }
  }
}

constexpr unsigned warp_subpixels = 32;

float cubic(double distance)
{
  const auto x = std::abs(distance);
  if(x >= 2.0) return 0;
  if(x >= 1.0) return float(-0.75 * (x - 1) * (x - 2) * (x - 2));
  return float(1 + x * x * (1.25 * x - 2.25));
}

const auto &warp_weights()
{
  static const auto weights = []
  {
    std::array<std::array<float, 16>, warp_subpixels * warp_subpixels> table{};
    for(unsigned v = 0; v < warp_subpixels; ++v)
      for(unsigned u = 0; u < warp_subpixels; ++u)
      {
        auto &kernel = table[v * warp_subpixels + u];
        double sum = 0;
        for(int y = 0; y < 4; ++y)
          for(int x = 0; x < 4; ++x)
          {
            auto &w = kernel[y * 4 + x];
            w = cubic(y - 1 - double(v) / warp_subpixels) * cubic(x - 1 - double(u) / warp_subpixels);
            sum += w;
          }
        for(auto &w : kernel) w *= float(1 / sum);
      }
    return table;
  }();
  return weights;
}

template<typename Sample>
void apply_warp(const Warp &warp, uint32_t width, uint32_t height,
                 Sample *samples, size_t stride, Sample *source)
{
  std::copy_n(samples, size_t(width) * height * stride, source);
  const auto &weights = warp_weights();
  for(unsigned y = 0; y < height; ++y)
    for(unsigned x = 0; x < width; ++x)
    {
      auto *pixel = samples + (size_t(y) * width + x) * stride;
      const auto dx = (x - warp.center_x) / warp.radius;
      const auto dy = (y - warp.center_y) / warp.radius / warp.aspect;
      const auto r2 = std::min(dx * dx + dy * dy, 1.0);
      for(unsigned plane = 0; plane < 3; ++plane)
      {
        const auto &params = warp.coefficients[warp.planes == 1 ? 0 : plane];
        if(params.identity) continue;
        const auto &k = params.radial;
        double ratio, tx = 0, ty = 0;
        if(warp.fisheye)
        {
          const auto r = std::sqrt(r2);
          const auto t = std::atan(r);
          const auto t2 = t * t;
          ratio = r2 < 1e-12 ? 1 : (t / r) * (k[0] + t2 * (k[1] + t2 * (k[2] + t2 * k[3])));
        }
        else
        {
          const auto r = std::clamp(std::sqrt(r2), params.min_radius, params.max_radius);
          ratio = 0;
          for(auto i = k.rbegin(); i != k.rend(); ++i) ratio = ratio * r + *i;
          if(warp.reciprocal) ratio = 1 / ratio;
          tx = params.tangent_x * (r2 + 2 * dx * dx) + 2 * params.tangent_y * dx * dy;
          ty = params.tangent_y * (r2 + 2 * dy * dy) + 2 * params.tangent_x * dx * dy;
        }

        const auto sx = std::clamp(warp.center_x + warp.radius * (dx * ratio + tx), 0.0, double(width - 1));
        const auto sy = std::clamp(warp.center_y + warp.radius * (dy * ratio + ty) * warp.aspect,
                                   0.0, double(height - 1));
        // Keep the entire bicubic window inside the image. Use an integer
        // source position when the window has to move at an image boundary.
        const auto bx = int64_t(sx), by = int64_t(sy);
        const auto ix = std::clamp<int64_t>(bx, 1, width - 4);
        const auto iy = std::clamp<int64_t>(by, 1, height - 4);
        const auto u = ix == bx ? unsigned((sx - ix) * warp_subpixels) : 0;
        const auto v = iy == by ? unsigned((sy - iy) * warp_subpixels) : 0;
        const auto &kernel = weights[v * warp_subpixels + u];
        float value = 0;
        for(int j = 0; j < 4; ++j)
        {
          const auto row = iy + j - 1;
          for(int i = 0; i < 4; ++i)
          {
            const auto col = ix + i - 1;
            value += kernel[j * 4 + i] * source[(size_t(row) * width + col) * stride + plane];
          }
        }
        pixel[plane] = corrected_sample<Sample>(value);
      }
    }
}
}


dngio_status dngio_prepare_dng_opcodes(const void *opcodes, size_t opcode_bytes,
                                      unsigned stage, uint32_t width, uint32_t height,
                                      unsigned channels, double aspect, bool skip_lens,
                                      dngio_opcode_plan **plan)
{
  if(!plan) return DNGIO_INVALID_ARGUMENT;
  *plan = nullptr;
  if(!opcodes || opcode_bytes < 4 || stage < 1 || stage > 3
     || (channels != 1 && channels != 3) || !width || !height
     || height > (SIZE_MAX / sizeof(uint16_t) / channels) / width
     || !std::isfinite(aspect) || aspect <= 0)
    return DNGIO_INVALID_ARGUMENT;
  const auto *entry = static_cast<const uint8_t *>(opcodes);
  const auto count = be32(entry);
  entry += 4;
  size_t remaining = opcode_bytes - 4;
  if(count > remaining / 16) return DNGIO_INVALID_ARGUMENT;
  // Bound memory use for files with many lookup tables.
  if(count > 64) return DNGIO_UNSUPPORTED;
  try
  {
    auto output = std::make_unique<dngio_opcode_plan>();
    output->stage = stage;
    output->width = width;
    output->height = height;
    output->channels = channels;

    for(uint32_t i = 0; i < count; ++i)
    {
      if(remaining < 16 || be32(entry + 12) > remaining - 16) return DNGIO_INVALID_ARGUMENT;
      const size_t payload = be32(entry + 12);
      if(be32(entry + 4) > 0x01070100 || (be32(entry + 8) & ~3U)) return DNGIO_UNSUPPORTED;

      const auto opcode = be32(entry);
      // Earlier gain maps can be sensor calibration. Skip only post-demosaic shading maps.
      if(skip_lens && stage == 3 && (opcode == 1 || opcode == 2 || opcode == 3 || opcode == 9 || opcode == 14))
      {
        entry += 16 + payload;
        remaining -= 16 + payload;
        continue;
      }
      dngio_status status = DNGIO_UNSUPPORTED;
      switch(opcode)
      {
        case 4:
        case 5:
          if(stage == 1 && channels == 1 && width >= 2 && height >= 2)
            status = read_bad_pixels(entry + 16, payload, width, height, be32(entry) == 4, output->ops);
          break;
        case 7:
        case 10:
        case 11:
        case 12:
        case 13:
          status = read_adjustment(entry + 16, payload, width, height, channels, be32(entry), output->ops);
          break;
        case 6:
        {
          if(payload != 16) return DNGIO_INVALID_ARGUMENT;
          const auto top = be32(entry + 16), left = be32(entry + 20);
          const auto bottom = be32(entry + 24), right = be32(entry + 28);
          if(top >= bottom || left >= right || bottom > height || right > width)
            return DNGIO_INVALID_ARGUMENT;
          width = right - left;
          height = bottom - top;
          output->top += top;
          output->left += left;
          output->ops.emplace_back(Trim{top, left, width, height});
          status = DNGIO_OK;
          break;
        }
        case 1:
        case 2:
        case 14:
          if(stage == 3 && channels == 3)
            status = read_warp(entry + 16, payload, width, height, aspect, be32(entry), output->ops);
          break;
        case 8:
        {
          dngio_stage2_plan *polynomials[3] = {};
          unsigned planes = 0;
          status = dngio_prepare_polynomial(entry, 16 + payload, width, height, channels,
                                             polynomials, stage == 1, &planes);
          for(unsigned plane = 0; plane < channels; ++plane)
            if(polynomials[plane])
            {
              Polynomial polynomial{plane, planes, {polynomials[plane], dngio_free_stage2}};
              output->ops.emplace_back(std::move(polynomial));
            }
          break;
        }
        case 9:
          status = read_gain_map(entry + 16, payload, width, height, channels, output->ops);
          break;
        case 3:
          if(stage == 3) status = read_vignette(entry + 16, payload, width, height, aspect, output->ops);
          break;
      }
      if(status != DNGIO_OK) return status;
      entry += 16 + payload;
      remaining -= 16 + payload;
    }
    if(remaining) return DNGIO_INVALID_ARGUMENT;
    output->output_width = width;
    output->output_height = height;
    *plan = output.release();
    return DNGIO_OK;
  }
  catch(const std::bad_alloc &)
  {
    return DNGIO_OUT_OF_MEMORY;
  }
}

dngio_status dngio_prepare_opcodes_u16(const void *opcodes, size_t opcode_bytes,
                                      unsigned stage, uint32_t width, uint32_t height,
                                      unsigned channels, double aspect, dngio_opcode_plan **plan)
{
  return dngio_prepare_dng_opcodes(opcodes, opcode_bytes, stage, width, height, channels, aspect, false, plan);
}

void dngio_free_opcodes(dngio_opcode_plan *plan)
{
  delete plan;
}

void dngio_opcode_output_bounds(const dngio_opcode_plan *plan, uint32_t *left, uint32_t *top,
                                uint32_t *width, uint32_t *height)
{
  if(!plan) return;
  if(left) *left = plan->left;
  if(top) *top = plan->top;
  if(width) *width = plan->output_width;
  if(height) *height = plan->output_height;
}

bool dngio_opcodes_require_copy(const dngio_opcode_plan &plan)
{
  return std::any_of(plan.ops.begin(), plan.ops.end(),
                     [](const Opcode &opcode) {
                       return std::holds_alternative<Warp>(opcode) || std::holds_alternative<BadPixels>(opcode);
                     });
}

static void apply_polynomial(const dngio_stage2_plan &poly, float *samples, unsigned stride)
{
  for(uint32_t y = 0; y < poly.rows; ++y)
    for(uint32_t x = 0; x < poly.columns; ++x)
    {
      auto &sample = samples[(size_t(poly.top + y * poly.row_pitch) * poly.width
                              + poly.left + x * poly.col_pitch) * stride];
      double value = poly.coefficients[poly.degree];
      for(unsigned i = poly.degree; i > 0; --i) value = value * sample + poly.coefficients[i - 1];
      sample = float(value);
    }
}

template<typename Sample>
static dngio_status apply_opcodes(const dngio_opcode_plan *plan, Sample *samples,
                                  size_t capacity, unsigned stride, uint32_t *applied)
{
  if(!plan || !samples || !applied || stride < plan->channels
     || capacity / stride / plan->width < plan->height)
    return DNGIO_INVALID_ARGUMENT;
  const auto bit = uint32_t(1) << (plan->stage - 1);
  if(*applied & bit) return DNGIO_INVALID_ARGUMENT;
  if(size_t(plan->width) * plan->height > SIZE_MAX / sizeof(Sample) / stride)
    return DNGIO_INVALID_ARGUMENT;
  std::unique_ptr<Sample[]> source;
  if(dngio_opcodes_require_copy(*plan))
  {
    source.reset(new (std::nothrow) Sample[size_t(plan->width) * plan->height * stride]);
    if(!source) return DNGIO_OUT_OF_MEMORY;
  }
  auto width = plan->width, height = plan->height;
  for(const auto &opcode : plan->ops)
  {
    if(const auto *poly = std::get_if<Polynomial>(&opcode))
    {
      for(unsigned p = poly->plane; p < poly->plane + poly->planes; ++p)
      {
        if constexpr(std::is_same_v<Sample, float>)
          apply_polynomial(*poly->values, samples + p, stride);
        else
          dngio_apply_polynomial(*poly->values, samples + p, stride);
      }
    }
    else if(const auto *map = std::get_if<GainMap>(&opcode))
      apply_gain_map(*map, width, height, samples, stride);
    else if(const auto *vignette = std::get_if<Vignette>(&opcode))
      apply_vignette(*vignette, width, height, plan->channels, samples, stride);
    else if(const auto *table = std::get_if<MapTable>(&opcode))
      apply_table(*table, width, samples, stride);
    else if(const auto *line = std::get_if<LineAdjustment>(&opcode))
      apply_line_adjustment(*line, width, samples, stride);
    else if(const auto *trim = std::get_if<Trim>(&opcode))
    {
      apply_trim(*trim, width, samples, stride);
      width = trim->width;
      height = trim->height;
    }
    else if(const auto *warp = std::get_if<Warp>(&opcode))
      apply_warp(*warp, width, height, samples, stride, source.get());
    else if constexpr(std::is_same_v<Sample, uint16_t>)
      repair_bad_pixels(std::get<BadPixels>(opcode), width, height, samples, stride, source.get());
  }
  *applied |= bit;
  return DNGIO_OK;
}

dngio_status dngio_apply_opcodes_u16(const dngio_opcode_plan *plan, uint16_t *samples,
                                    size_t capacity, unsigned stride, uint32_t *applied)
{
  return apply_opcodes(plan, samples, capacity, stride, applied);
}

dngio_status dngio_apply_stage3_f32(const dngio_opcode_plan *plan, float *samples,
                                   size_t capacity, unsigned stride, uint32_t *applied)
{
  if(!plan || plan->stage != 3 || plan->channels != 3) return DNGIO_INVALID_ARGUMENT;
  return apply_opcodes(plan, samples, capacity, stride, applied);
}

// The existing mosaic renderer can defer a single full-frame RGB gain map.
bool dngio_can_defer_mosaic_stage3(const dngio_opcode_plan &plan)
{
  if(plan.stage != 3 || plan.ops.size() != 1) return false;
  const auto *map = std::get_if<GainMap>(&plan.ops.front());
  return map && !map->top && !map->left && map->bottom == plan.height && map->right == plan.width
         && !map->plane && map->planes == 3 && (map->map_planes == 1 || map->map_planes == 3)
         && map->row_pitch == 1 && map->col_pitch == 1 && map->rows >= 2 && map->cols >= 2
         && std::isfinite(float(map->spacing_y)) && std::isfinite(float(map->spacing_x))
         && std::isfinite(float(1 / map->spacing_y)) && std::isfinite(float(1 / map->spacing_x))
         && std::isfinite(float(map->origin_y)) && std::isfinite(float(map->origin_x));
}
