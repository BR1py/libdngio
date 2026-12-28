#include "libdngio_export.h"

#include <exiv2/exiv2.hpp>

#include <array>
#include <cstdio>
#include <memory>
#include <string>

#define CHECK(condition) do { \
  if(!(condition)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #condition); return 1; } \
} while(0)

int main(int argc, char **argv)
{
  CHECK(argc == 2);
  const std::string source_name = std::string(argv[1]) + "/metadata-source.dng";
  const std::string output_name = std::string(argv[1]) + "/metadata-output.dng";
  constexpr unsigned width = 64, height = 48;
  std::array<uint16_t, width * height> pixels{};
  pixels.fill(1200);
  const dngio_bayer_metadata camera = {
    {0, 1, 1, 2}, {100, 100, 100, 100}, 4095, 1, 21,
    {1, 0, 0, 0, 1, 0, 0, 0, 1}, {0.5, 1, 0.6}, {},
    "libdngio metadata fixture", "libdngio", "metadata fixture",
  };
  FILE *file = std::fopen(source_name.c_str(), "wb");
  CHECK(file);
  CHECK(dngio_write_bayer_dng(file, pixels.data(), pixels.size(), width, height, width, &camera,
                              DNGIO_DNG_UNCOMPRESSED, 0) == DNGIO_OK);
  CHECK(!std::fclose(file));
  auto source = Exiv2::ImageFactory::open(source_name);
  source->readMetadata();
  auto &exif = source->exifData();
  exif["Exif.Image.Artist"] = "Metadata fixture";
  exif["Exif.Image.Orientation"] = uint16_t(6);
  exif["Exif.Photo.DateTimeOriginal"] = "2024:02:29 03:04:05";
  exif["Exif.Photo.ExposureTime"] = "1/250";
  exif["Exif.Photo.PixelXDimension"] = uint32_t(900);
  exif["Exif.GPSInfo.GPSLatitudeRef"] = "N";
  exif["Exif.GPSInfo.GPSLatitude"] = "40/1 30/1 0/1";
  exif["Exif.Image.CalibrationIlluminant2"] = uint16_t(17);
  exif["Exif.Image.ColorMatrix2"] = "9/10 0/1 0/1 0/1 1/1 0/1 0/1 0/1 1/1";
  exif["Exif.Image.CameraCalibration2"] = "1/1 0/1 0/1 0/1 1/1 0/1 0/1 0/1 1/1";
  exif["Exif.Image.ForwardMatrix2"] = "1/2 1/4 1/4 1/4 1/2 1/4 1/4 1/4 1/2";
  exif["Exif.Image.NoiseProfile"] = "0.00002 0.000001";
  exif["Exif.Image.BlackLevel"] = "128 128 128 128";
  exif["Exif.Image.WhiteLevel"] = uint32_t(5000);
  source->iptcData()["Iptc.Application2.Caption"] = "Metadata fixture";
  source->xmpData()["Xmp.dc.creator"] = "Metadata fixture";
  source->writeMetadata();
  source->readMetadata();

  dngio_dng_metadata *metadata = nullptr;
  CHECK(dngio_read_camera_metadata(source_name.c_str(), &metadata) == DNGIO_OK);
  std::unique_ptr<dngio_dng_metadata, decltype(&dngio_free_camera_metadata)>
      metadata_owner(metadata, dngio_free_camera_metadata);

  for(auto mode : {DNGIO_DNG_UNCOMPRESSED, DNGIO_DNG_JXL_LOSSLESS,
                   DNGIO_DNG_JXL_LOSSY_TILED, DNGIO_DNG_JXL_LOSSY_SINGLE})
  {
    file = std::fopen(output_name.c_str(), "wb");
    CHECK(file);
    dngio_dng_export_options options{mode, 3, 1.0f, metadata};
    const bool keep_noise = mode == DNGIO_DNG_UNCOMPRESSED || mode == DNGIO_DNG_JXL_LOSSLESS;
    options.preserve_raw_layout = 1;
    CHECK(dngio_write_bayer_dng_with_options(file, pixels.data(), pixels.size(),
                                             width, height, width, &camera, &options) == DNGIO_OK);
    CHECK(!std::fclose(file));
    auto output = Exiv2::ImageFactory::open(output_name);
    output->readMetadata();
    const auto &data = output->exifData();
    const auto value = [&data](const char *key)
    {
      const auto item = data.findKey(Exiv2::ExifKey(key));
      return item == data.end() ? std::string() : item->toString();
    };
    CHECK(value("Exif.Image.Artist") == "Metadata fixture");
    CHECK(value("Exif.Image.Orientation") == "1");
    CHECK(value("Exif.Photo.DateTimeOriginal") == "2024:02:29 03:04:05");
    CHECK(value("Exif.Photo.ExposureTime") == "1/250");
    CHECK(value("Exif.Photo.PixelXDimension") == "64");
    CHECK(value("Exif.GPSInfo.GPSLatitude") == "40/1 30/1 0/1");
    for(const auto *key : {"Exif.Image.CalibrationIlluminant2", "Exif.Image.ColorMatrix2",
                           "Exif.Image.CameraCalibration2", "Exif.Image.ForwardMatrix2"})
      CHECK(!value(key).empty() && value(key) == source->exifData()[key].toString());
    CHECK(value("Exif.Image.NoiseProfile") ==
          (keep_noise ? source->exifData()["Exif.Image.NoiseProfile"].toString() : ""));
    CHECK(value("Exif.Image.BlackLevel") == source->exifData()["Exif.Image.BlackLevel"].toString());
    CHECK(value("Exif.Image.WhiteLevel") == "5000");
    if(mode == DNGIO_DNG_UNCOMPRESSED)
    {
      CHECK(value("Exif.Image.DNGVersion") == "1 3 0 0");
      CHECK(value("Exif.Image.DNGBackwardVersion") == "1 1 0 0");
    }
    CHECK(output->iptcData()["Iptc.Application2.Caption"].toString() == "Metadata fixture");
    CHECK(!source->xmpPacket().empty() && output->xmpPacket() == source->xmpPacket());
  }
}
