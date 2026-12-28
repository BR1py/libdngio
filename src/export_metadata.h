#ifndef DNGIO_EXPORT_METADATA_INTERNAL_H
#define DNGIO_EXPORT_METADATA_INTERNAL_H

#include "libdngio_export.h"

#include <vector>

namespace dngio
{
using Bytes = std::vector<uint8_t>;

constexpr uint16_t noise_profile_tag = 51041;

constexpr bool is_dng12_calibration_tag(uint16_t id)
{
  return id == 50931 || id == 50932 || id == 50964 || id == 50965;
}

constexpr bool is_calibration_tag(uint16_t id)
{
  return (id >= 50721 && id <= 50729) || id == 50778 || id == 50779 || is_dng12_calibration_tag(id);
}

struct Tag
{
  uint16_t id, type;
  uint32_t count;
  Bytes data;
};
}

struct dngio_dng_metadata
{
  std::vector<dngio::Tag> image, photo, gps, interoperability, calibration, raw_layout;
  dngio::Tag noise_profile{};
};

#endif
