#ifndef DNGIO_EXPORT_METADATA_INTERNAL_H
#define DNGIO_EXPORT_METADATA_INTERNAL_H

#include "libdngio_export.h"

#include <vector>

namespace dngio
{
using Bytes = std::vector<uint8_t>;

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
};

#endif
