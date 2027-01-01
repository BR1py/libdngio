#include "libdngio_export.h"
#include "libdngio_libraw.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { \
  if(!(condition)) { fprintf(stderr, "line %d: %s\n", __LINE__, #condition); return 1; } \
} while(0)

int main(int argc, char **argv)
{
  const int reduced = argc > 1 && !strcmp(argv[1], "--14-bit");
  if(reduced) { --argc; ++argv; }
  enum { WIDTH = 291, HEIGHT = 303, STRIDE = 299 };
  static uint16_t source[HEIGHT][STRIDE];
  for(unsigned y = 0; y < HEIGHT; ++y)
    for(unsigned x = 0; x < STRIDE; ++x)
      source[y][x] = (uint16_t)((4000 + 8500 * (2 * (y & 1) + (x & 1)) + y * 31 + x * 37 + (x ^ y) % 17)
                               >> (reduced ? 2 : 0));
  dngio_bayer_metadata metadata = {
    .cfa = {0, 1, 1, 2},
    .black_level = {512, 520, 530, 540},
    .white_level = 65000,
    .orientation = 1,
    .illuminant = 21,
    .color_matrix = {0.7, -0.1, -0.1, -0.3, 1.5, 0.1, -0.1, 0.2, 0.8},
    .as_shot_neutral = {0.5, 1, 0.65},
    .active_area = {1, 3, HEIGHT - 1, WIDTH - 1},
    .unique_camera_model = "libdngio Bayer export test",
    .camera_make = "libdngio",
    .camera_model = "Bayer export test",
  };
  if(reduced)
  {
    metadata.white_level >>= 2;
    for(unsigned i = 0; i < 4; ++i) metadata.black_level[i] >>= 2;
  }
  CHECK(argc == 1 || argc == 3 || argc == 5 || argc == 6);
  dngio_dng_metadata *source_metadata = NULL;
  if(argc == 6)
  {
    CHECK(dngio_read_camera_metadata(argv[5], &source_metadata) == DNGIO_OK);
    metadata.camera_make = metadata.camera_model = NULL;
  }
  for(int mode = DNGIO_DNG_UNCOMPRESSED; mode <= DNGIO_DNG_JXL_LOSSY_SINGLE; ++mode)
  {
    const int lossy = mode >= DNGIO_DNG_JXL_LOSSY_TILED;
    const unsigned stored_width = mode == DNGIO_DNG_JXL_LOSSY_TILED ? 1024 : WIDTH;
    const unsigned stored_height = mode == DNGIO_DNG_JXL_LOSSY_TILED ? 1024 : HEIGHT;
    FILE *file = argc > 1 + mode ? fopen(argv[1 + mode], "w+b") : tmpfile();
    CHECK(file);
    CHECK(dngio_write_bayer_dng(file, &source[0][0], WIDTH * HEIGHT, WIDTH, HEIGHT, STRIDE, &metadata, mode, 3)
          == DNGIO_INVALID_ARGUMENT);
    CHECK(ftell(file) == 0);
    dngio_dng_export_options options = {mode, 3, 0, source_metadata};
    options.bits_per_sample = reduced ? 14 : 0;
    if(lossy)
    {
      CHECK(dngio_write_bayer_dng_with_options(file, &source[0][0], sizeof(source) / sizeof(uint16_t),
                                               WIDTH, HEIGHT, STRIDE, &metadata, &options) == DNGIO_INVALID_ARGUMENT);
      CHECK(ftell(file) == 0);
    }
    options.jxl_distance = 1.3f;
    CHECK(dngio_write_bayer_dng_with_options(file, &source[0][0], sizeof(source) / sizeof(uint16_t),
                                             WIDTH, HEIGHT, STRIDE, &metadata, &options) == DNGIO_OK);
    const long length = ftell(file);
    CHECK(length > 0 && fseek(file, 0, SEEK_SET) == 0);
    void *bytes = malloc((size_t)length);
    CHECK(bytes && fread(bytes, 1, (size_t)length, file) == (size_t)length);
    fclose(file);
    libraw_data_t *raw = libraw_init(0);
    CHECK(raw && libraw_open_buffer(raw, bytes, (size_t)length) == 0);
    CHECK(raw->color.raw_bps == (reduced ? 14U : 16U));
    CHECK(raw->idata.dng_version == (mode == DNGIO_DNG_UNCOMPRESSED ? 0x01010000 : 0x01070100));
    if(mode != DNGIO_DNG_UNCOMPRESSED) CHECK(dngio_libraw_supports_dng(raw));
    CHECK(libraw_unpack(raw) == 0);
    CHECK(raw->rawdata.raw_image && raw->sizes.raw_width == stored_width && raw->sizes.raw_height == stored_height);
    unsigned largest = 0, changed = 0;
    for(unsigned y = 0; y < HEIGHT; ++y)
      for(unsigned x = 0; x < WIDTH; ++x)
      {
        const unsigned delta = abs((int)raw->rawdata.raw_image[y * stored_width + x] - source[y][x]);
        if(delta > largest) largest = delta;
        changed += delta != 0;
      }
    if(lossy)
    {
      printf("lossy mode %d maximum raw sample error %u\n", mode, largest);
      CHECK(changed > 0 && largest < 2000);
    }
    else CHECK(changed == 0);
    CHECK(raw->color.maximum == metadata.white_level);
    libraw_close(raw);
    free(bytes);
  }
  dngio_free_camera_metadata(source_metadata);
  return 0;
}
