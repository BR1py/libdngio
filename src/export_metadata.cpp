#include "export_metadata.h"

#ifdef DNGIO_EXIF
#include <exiv2/exiv2.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <new>

namespace
{
using dngio::Bytes;
using dngio::Tag;
constexpr uint32_t metadata_limit = 32 * 1024 * 1024;

struct IfdEntry
{
  uint16_t type = 0;
  uint32_t count = 0, value = 0;
};

class TiffSource
{
  std::ifstream input;
  uint64_t size = 0;

public:
  bool little = false;
  uint32_t root = 0;

  explicit TiffSource(const char *file)
    : input(std::filesystem::u8path(file), std::ios::binary | std::ios::ate)
  {
    const auto length = input.tellg();
    if(length < 8) return;
    size = uint64_t(length);
    uint8_t header[8];
    if(!read(0, header, sizeof(header))) return;
    little = header[0] == 'I' && header[1] == 'I';
    const bool big = header[0] == 'M' && header[1] == 'M';
    if((little || big) && number(header + 2, 2) == 42) root = number(header + 4, 4);
  }

  bool read(uint64_t offset, void *data, size_t count)
  {
    if(offset > size || count > size - offset) return false;
    input.clear();
    input.seekg(offset);
    return bool(input.read(static_cast<char *>(data), count));
  }

  uint32_t number(const uint8_t *bytes, unsigned count) const
  {
    uint32_t value = 0;
    for(unsigned i = 0; i < count; ++i)
      value = (value << 8) | bytes[little ? count - 1 - i : i];
    return value;
  }

  IfdEntry find(uint32_t ifd, uint16_t tag)
  {
    uint8_t header[2];
    if(!ifd || !read(ifd, header, sizeof(header))) return {};
    const auto count = number(header, 2);
    Bytes entries(size_t(count) * 12);
    if(!read(uint64_t(ifd) + 2, entries.data(), entries.size())) return {};
    for(unsigned i = 0; i < count; ++i)
    {
      const auto *entry = entries.data() + 12 * i;
      if(number(entry, 2) == tag)
        return {uint16_t(number(entry + 2, 2)), number(entry + 4, 4), number(entry + 8, 4)};
    }
    return {};
  }

  uint32_t directory_size(uint32_t ifd)
  {
    uint8_t count[2];
    return ifd && read(ifd, count, sizeof(count)) ? 6 + 12 * number(count, 2) : 0;
  }

  Bytes block(uint32_t offset, uint32_t count)
  {
    if(!offset || !count || count > metadata_limit || offset > size || count > size - offset) return {};
    Bytes bytes(count);
    if(!read(offset, bytes.data(), bytes.size())) return {};
    return bytes;
  }

  Bytes xmp_packet()
  {
    const auto packet = [&](uint32_t ifd)
    {
      const auto entry = find(ifd, 700);
      return (entry.type == 1 || entry.type == 7) && entry.count > 4
          ? block(entry.value, entry.count) : Bytes{};
    };
    auto root_packet = packet(root);
    if(!root_packet.empty()) return root_packet;
    const auto sub = find(root, 330);
    if(sub.type != 4 && sub.type != 13) return {};
    if(sub.count == 1) return packet(sub.value);
    if(sub.count > 64) return {};
    const auto offsets = block(sub.value, sub.count * 4);
    for(size_t i = 0; i < offsets.size(); i += 4)
    {
      auto sub_packet = packet(number(offsets.data() + i, 4));
      if(!sub_packet.empty()) return sub_packet;
    }
    return {};
  }
};

void append_be(Bytes &bytes, uint32_t value)
{
  for(int shift = 24; shift >= 0; shift -= 8) bytes.push_back(uint8_t(value >> shift));
}

bool adobe_private_data(const Bytes &bytes)
{
  if(bytes.size() < 14 || std::memcmp(bytes.data(), "Adobe\0", 6)) return false;
  size_t offset = 6;
  while(bytes.size() - offset >= 8)
  {
    const auto *p = bytes.data() + offset + 4;
    const auto length = uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
    if(length > bytes.size() - offset - 8) return false;
    offset += 8 + length;
    if((length & 1) && offset < bytes.size() && bytes[offset] == 0) ++offset;
  }
  return offset == bytes.size();
}

void private_record(Bytes &private_data, const char (&record)[5], bool little, uint32_t offset,
                     const Bytes &block)
{
  if(private_data.empty()) private_data = {'A', 'd', 'o', 'b', 'e', 0};
  private_data.insert(private_data.end(), record, record + 4);
  append_be(private_data, uint32_t(6 + block.size()));
  private_data.insert(private_data.end(), 2, little ? 'I' : 'M');
  append_be(private_data, offset);
  private_data.insert(private_data.end(), block.begin(), block.end());
  if(block.size() & 1) private_data.push_back(0);
}

Bytes read_private_data(TiffSource &tiff, bool sony)
{
  const auto private_entry = tiff.find(tiff.root, 50740);
  if(private_entry.count > 4 && (private_entry.type == 1 || private_entry.type == 7))
  {
    auto private_data = tiff.block(private_entry.value, private_entry.count);
    if(adobe_private_data(private_data)) return private_data;
  }

  Bytes private_data;
  const auto exif = tiff.find(tiff.root, 34665);
  if(exif.count == 1 && (exif.type == 4 || exif.type == 13))
  {
    const auto maker = tiff.find(exif.value, 37500);
    if((maker.type == 7 || maker.type == 1) && maker.count > 4)
    {
      const auto block = tiff.block(maker.value, maker.count);
      if(!block.empty()) private_record(private_data, "MakN", tiff.little, maker.value, block);
    }
  }
  // Sony TIFF RAWs can reference an additional opaque block after the private IFD.
  if(sony && private_entry.type == 1 && private_entry.count == 4)
  {
    const auto start = private_entry.value;
    const auto offset = tiff.find(start, 0x7200);
    const auto length = tiff.find(start, 0x7201);
    if(offset.type == 4 && length.type == 4 && offset.count == 1 && length.count == 1
       && offset.value > start && length.value && uint64_t(offset.value) + length.value - start <= metadata_limit)
    {
      uint64_t end = uint64_t(offset.value) + length.value;
      const auto mrw = tiff.find(start, 0x7250);
      if(mrw.type == 3 && mrw.count > 2 && mrw.value >= start)
        end = std::max(end, uint64_t(mrw.value) + uint64_t(mrw.count) * 2);
      for(uint16_t tag : {0x7240, 0x7241})
      {
        const auto idc = tiff.find(start, tag);
        if(idc.type == 4 && idc.count == 1 && idc.value >= start)
          end = std::max(end, uint64_t(idc.value) + tiff.directory_size(idc.value));
      }
      auto block = end - start < metadata_limit ? tiff.block(start, uint32_t(end - start + 1)) : Bytes{};
      if(!block.empty()) private_record(private_data, "SR2 ", tiff.little, start, block);
    }
  }
  return private_data;
}

bool keep_image_tag(uint16_t tag)
{
  constexpr uint16_t capture[] = {
    11, 269, 270, 271, 272, 282, 283, 296, 305, 306, 315, 316, 33432,
    40091, 40092, 40093, 40094, 40095, 18246, 18249, 50708, 50827, 50936
  };
  return std::find(std::begin(capture), std::end(capture), tag) != std::end(capture);
}

void copy_exif(const Exiv2::ExifData &exif, dngio_dng_metadata &metadata)
{
  const bool dng = exif.findKey(Exiv2::ExifKey("Exif.Image.DNGVersion")) != exif.end();
  for(const auto &item : exif)
  {
    const auto group = item.groupName();
    const auto id = item.tag();
    const bool root = group == "Image";
    const bool raw = root || group == "SubImage1";
    const bool noise = raw && id == dngio::noise_profile_tag;
    const bool layout = id == 50829 || id == 50719 || id == 50720 || id == 51022
                        || (dng && id >= 50713 && id <= 50717);
    auto *target = root && dngio::is_calibration_tag(id) ? &metadata.calibration
                   : raw && layout ? &metadata.raw_layout
                   : group == "Image" && keep_image_tag(id) ? &metadata.image
                   : group == "Photo" ? &metadata.photo
                   : group == "GPSInfo" ? &metadata.gps
                   : group == "Iop" && id <= 2 ? &metadata.interoperability : nullptr;
    if(!target && !noise) continue;
    if(noise && (item.typeId() != Exiv2::tiffDouble || (item.count() != 2 && item.count() != 6)
                 || (root && metadata.noise_profile.id)))
      continue;
    if(group == "Photo" && item.tagName().compare(0, 2, "0x") == 0) continue;
    if(group == "GPSInfo" && id > 31) continue;
    // These are pointers or properties of the source image layout.
    if(group == "Photo" && (id == 37500 || id == 40961 || id == 40962 || id == 40963
                             || id == 40965 || id == 41730 || id == 37122))
      continue;
    const auto size = item.size();
    const bool comment = item.typeId() == Exiv2::comment;
    const auto type = comment ? Exiv2::undefined : item.typeId();
    const auto count = comment ? size : item.count();
    const auto unit = comment ? 1 : item.typeSize();
    if(type < 1 || type > 12 || !count || !size || size > metadata_limit || !unit
       || count > size / unit || count * unit != size || item.sizeDataArea())
      continue;
    Bytes bytes(size);
    if(item.copy(bytes.data(), Exiv2::littleEndian) == size)
    {
      Tag tag{id, uint16_t(type), uint32_t(count), std::move(bytes)};
      if(noise) metadata.noise_profile = std::move(tag);
      else
      {
        const auto existing = std::find_if(target->begin(), target->end(),
                                           [id](const Tag &entry) { return entry.id == id; });
        if(existing == target->end()) target->push_back(std::move(tag));
        else if(target == &metadata.raw_layout && !root) *existing = std::move(tag);
      }
    }
  }
}

void append_blob(std::vector<Tag> &image, uint16_t id, Bytes bytes)
{
  if(!bytes.empty() && bytes.size() <= metadata_limit)
    image.push_back({id, 1, uint32_t(bytes.size()), std::move(bytes)});
}
}
#endif

dngio_status dngio_read_camera_metadata(const char *source, dngio_dng_metadata **metadata)
{
  if(!metadata) return DNGIO_INVALID_ARGUMENT;
  *metadata = nullptr;
  if(!source || !*source) return DNGIO_INVALID_ARGUMENT;
#ifdef DNGIO_EXIF
  try
  {
    static std::mutex exiv2_mutex;
    const std::lock_guard<std::mutex> lock(exiv2_mutex);
    auto image = Exiv2::ImageFactory::open(std::string(source));
    if(!image) return DNGIO_UNSUPPORTED;
    image->readMetadata();
    auto data = std::make_unique<dngio_dng_metadata>();
    const auto &exif = image->exifData();
    copy_exif(exif, *data);
    TiffSource tiff(source);
    auto packet = tiff.xmp_packet();
    if(packet.empty())
    {
      auto xmp = image->xmpPacket();
      if(xmp.empty() && !image->xmpData().empty()) Exiv2::XmpParser::encode(xmp, image->xmpData());
      packet = Bytes(xmp.begin(), xmp.end());
    }
    if(!packet.empty())
    {
      constexpr char marker[] = "<?xpacket";
      if(std::search(packet.begin(), packet.end(), marker, marker + sizeof(marker) - 1) == packet.end())
      {
        constexpr char begin[] = "<?xpacket begin=\"\xef\xbb\xbf\" id=\"W5M0MpCehiHzreSzNTczkc9d\"?>\n";
        constexpr char end[] = "\n<?xpacket end=\"w\"?>";
        packet.insert(packet.begin(), begin, begin + sizeof(begin) - 1);
        packet.insert(packet.end(), end, end + sizeof(end) - 1);
      }
    }
    append_blob(data->image, 700, std::move(packet));
    const auto iptc = Exiv2::IptcParser::encode(image->iptcData());
    if(!iptc.empty())
      append_blob(data->image, 33723, Bytes(iptc.c_data(), iptc.c_data() + iptc.size()));
    const auto make = exif.findKey(Exiv2::ExifKey("Exif.Image.Make"));
    const auto manufacturer = make == exif.end() ? std::string() : make->toString();
    append_blob(data->image, 50740, read_private_data(tiff, manufacturer == "SONY" || manufacturer == "Sony"));
    *metadata = data.release();
    return DNGIO_OK;
  }
  catch(const std::bad_alloc &)
  {
    return DNGIO_OUT_OF_MEMORY;
  }
  catch(const Exiv2::Error &)
  {
    return DNGIO_DECODE_ERROR;
  }
  catch(const std::exception &)
  {
    return DNGIO_IO_ERROR;
  }
#else
  return DNGIO_UNSUPPORTED;
#endif
}

void dngio_free_camera_metadata(dngio_dng_metadata *metadata)
{
  delete metadata;
}
