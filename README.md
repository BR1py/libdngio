# libdngio

libdngio provides a C API for DNG import through LibRaw, JPEG XL sample
decoding, and DNG corrections. Its writer converts raw sensor samples and
linear camera RGB to DNG, with support for JPEG XL compression in DNG 1.7.1.
The LibRaw adapter lets applications read supported DNGs through the normal
LibRaw open and unpack functions. The adapter has no darktable or Adobe SDK
dependency. LibRaw is its public dependency. JPEG XL, baseline JPEG, and
DEFLATE support use private codec libraries.

Call `dngio_version()` from `libdngio.h` to read the linked library's
version. It returns a library-owned string such as `"1.2.0"`.

## License

libdngio's original code is licensed under the GNU General Public License,
version 3 or any later version (`GPL-3.0-or-later`).
See [LICENSE](LICENSE) for the full text.

The LibRaw patch includes context from upstream LibRaw. That material retains
its upstream licensing. LibRaw itself is available under LGPL 2.1 or CDDL 1.0.
See the [LibRaw copyright and licensing notices](https://github.com/LibRaw/LibRaw/blob/c000f42/COPYRIGHT).

### DNG patent notice

> This product includes DNG technology under license by Adobe.

See [Adobe's DNG Specification patent license](https://helpx.adobe.com/camera-raw/desktop/dng-and-file-formats/digital-negative.html#dng-specification-patent-license).

## Build the LibRaw importer

The tested importer builds use LibRaw `0.23.0-Snapshot202611` at revision
`c000f42` with the [libdngio patch for LibRaw](patches/libraw.patch) applied.
The patch records DNG layout metadata and connects LibRaw's DNG reader to
the adapter.

```sh
git -C /path/to/LibRaw apply "$PWD/patches/libraw.patch"
cmake -S . -B build -DDNGIO_LIBRAW_SOURCE_DIR=/path/to/LibRaw
cmake --build build
ctest --test-dir build --output-on-failure
```

The build requires CMake 3.18, a C++17 compiler, libjxl and libjxl_threads
0.11 or newer, libjpeg, and zlib. OpenMP is used when available. Pass
`-DDNGIO_TEST_DNG=/path/to/a/supported.dng` to enable the standalone
import test for a local fixture.

Applications can build this directory with `add_subdirectory` and link to
`dngio::libraw`. An application that already builds a patched LibRaw target
can call `dngio_attach_libraw(target source_dir)` after adding this directory.
Include `libdngio_libraw.h` to check a file with
`dngio_libraw_supports_dng` after opening it with LibRaw. Call
`libraw_unpack` to decode a supported file.

### Lossy JPEG XL import benchmark

On an Intel Core Ultra 7 265H, libdngio loaded a 25 MiB, 61-megapixel
lossy tiled JPEG XL DNG about 7.4 times as fast as the Adobe DNG SDK.
The benchmark used the same file with its Stage 2 MapPolynomial
correction and alternated between import paths over five timed runs each.

| Import path | Median | Range |
| --- | ---: | ---: |
| libdngio | 0.68 s | 0.66–0.96 s |
| Adobe DNG SDK | 5.07 s | 2.71–5.16 s |

The measured time covers opening and unpacking from a warm file cache
on the CPU. libdngio used up to eight OpenMP threads and the SDK used
the default darktable import host. Demosaicing and display were outside
the measurement. The decoded samples differed by at most one 16-bit
code value.

## DNG corrections

The CPU opcode API applies MapTable, MapPolynomial, GainMap, TrimBounds,
DeltaPerRow, DeltaPerColumn, ScalePerRow, and ScalePerColumn in list order.
Stage 1 uses raw sample units before linearization. It also repairs defects
in Bayer mosaics using FixBadPixelsConstant and FixBadPixelsList.
Stage 3 supports FixVignetteRadial, WarpRectilinear, WarpRectilinear2,
and WarpFisheye on normalized RGB buffers.

TrimBounds packs the trimmed rows at the start of the buffer and rebases
subsequent opcodes to the new origin. Call `dngio_opcode_output_bounds` to
get the resulting dimensions. When the LibRaw adapter applies TrimBounds
at Stage 1, Stage 2 still uses the DNG ActiveArea and sets uncovered
pixels to zero.

The LibRaw adapter applies supported Stage 1 and Stage 2 corrections to
raw samples and supported Stage 3 corrections to LinearRaw RGB. For
mosaics, apply Stage 3 after demosaicing.

1. After opening the file, call `dngio_libraw_prepare_mosaic_stage3` to get
   the Stage 3 plan.
2. Call `libraw_unpack` and demosaic the full Stage 2 active area before
   applying the default crop.
3. Use `dngio_apply_stage3_f32` on the normalized, interleaved RGB buffer.
   Float output preserves values outside the nominal range where the
   opcode permits it. For 16-bit samples, use `dngio_apply_opcodes_u16`.
   To use LibRaw's demosaicer, call `dngio_libraw_render_mosaic_stage3`
   after unpacking. It returns corrected camera RGB in `raw->image`.
   Use `dngio_opcode_output_bounds` to read the dimensions and release
   the plan with `dngio_free_opcodes`.

Call `dngio_libraw_skip_lens_corrections` after opening a DNG and before
preparing a Stage 3 plan or unpacking. This skips Stage 3 optical warps,
radial vignetting, and gain maps. Stage 1 and Stage 2 sensor corrections
still apply. If all Stage 3 operations are skipped, preparing a mosaic
Stage 3 plan succeeds and returns a null plan.

The adapter accepts JPEG XL mosaics with 8 to 16 bits per sample, subject
to the supported storage and calibration layouts. It also accepts
uncompressed and lossless JPEG mosaics in that sample depth range with
supported Stage 1 and Stage 2 corrections and deferred Stage 3 corrections.
The decoder keeps the original integer values for Stage 1. When a file
omits `WhiteLevel`, the default is `2^BitsPerSample - 1`.

## Export a DNG

Use `dngio_write_bayer_dng` from `libdngio_export.h` to write a
16-bit Bayer mosaic as uncompressed or lossless JPEG DNG 1.1, or as
DNG 1.7.1 with lossless tiled, lossy tiled, or lossy single-strip JPEG XL.
Uncompressed, lossless JPEG, and lossless JPEG XL also support X-Trans. The writer
takes the original sensor samples, color matrix, calibration illuminant,
as-shot neutral, black levels, and white level.

Starting with libdngio 1.1.1, tiled JPEG XL export uses fixed 512×512 tiles
for both lossless and lossy output. Lossless and lossy Bayer JPEG XL modes
group samples from the same Bayer phase into four fields. Lossy tiled output
rounds the stored width and height up to multiples of 1024 so each tile stays
within one field. The `ActiveArea` tag retains the requested
visible region. Single-strip output keeps the original stored dimensions
and needs memory for a full-frame encoding buffer. When OpenMP is
available, tiled JPEG XL encoding uses up to eight workers. Set
`OMP_NUM_THREADS` to use fewer workers.

Use `dngio_write_bayer_dng_with_options` to set the lossy JPEG XL
distance. The default is 1.0 and lower values retain more detail.
Set `dngio_dng_export_options.bits_per_sample` to 10, 12, 14, or 16 to
choose the stored sample depth. A zero value selects the default of 16 bits,
or 8 bits for baseline JPEG LinearRaw. Supply samples and levels in the
requested range. The writer packs those values without scaling them to the
chosen depth.

Select a lossy LinearRaw mode to interpolate a mosaic to camera RGB
and encode it with baseline JPEG or JPEG XL. Use `dngio_write_linear_dng`
if you already have normalized camera RGB. Both writers accept optional
sRGB JPEG thumbnail and preview data in the raw image orientation.

Open an empty, seekable stream in binary write mode before calling
the writer. Close the stream after the call and discard the output if
writing fails. The writer requires no LibRaw or Adobe SDK calls.

### Transfer source metadata

Build with `-DDNGIO_EXIF=ON` and Exiv2 0.28 or later to read metadata
from the source RAW or DNG. Call `dngio_read_camera_metadata`, pass the
result in `dngio_dng_export_options.source_metadata`, and write with
`dngio_write_bayer_dng_with_options`. The same metadata object can serve
multiple exports. Release it with `dngio_free_camera_metadata`.

Every compression mode supports the same transfer. The writer copies
capture EXIF, GPS, embedded XMP and IPTC, and supported TIFF MakerNotes.
It rebuilds metadata directory offsets and uses the exported image's
dimensions and orientation. For DNG sources, it carries over embedded
color matrices, calibration illuminants, camera calibration matrices,
and forward matrices. On lossless mosaic exports that preserve the raw
layout, it also carries over the source noise profile. Source camera
make and model fill in when the caller leaves them unset.

The writer preserves Adobe-compatible DNG private blocks and packages
TIFF MakerNotes and supported Sony private metadata in that format.
Some manufacturer data references areas elsewhere in the source file.
Those references can remain unreadable in the exported DNG.

## OpenCL corrections

Build with `-DDNGIO_OPENCL=ON` to enable the optional OpenCL 1.2 backend.
Create a backend with `dngio_opencl_create` using your command queue.
Pass a ready, writable device buffer to
`dngio_opencl_apply_opcodes_u16` for Stages 1–3 or
`dngio_opencl_apply_stage3_f32` for demosaiced float RGB.
You can keep the image on the device between stages and download it
when the pipeline requires host pixels.

Both entry points support GainMap, FixVignetteRadial, MapTable, and
row or column delta and scale corrections. The 16-bit entry point
also supports MapPolynomial. If a list needs another opcode, the
backend returns `DNGIO_UNSUPPORTED` before modifying the image, so
you can run the complete list with the CPU API. Ordinary
`libraw_unpack` uses the CPU path.

For an OpenCL-enabled LibRaw build, call `dngio_libraw_unpack_opencl`
after opening the DNG and pass the backend created with your command
queue. The adapter uploads samples for supported corrections during
unpacking and returns them in LibRaw's usual host buffers. Consecutive
supported Stage 2 and Stage 3 lists share one upload and download.
The adapter offloads batches that include GainMap or radial vignette
correction. It keeps standalone lookup and line adjustments on the
CPU to avoid transfer overhead, and falls back to the CPU when a list
needs an unsupported opcode or the device fails. Pass a pointer to a
stage mask to see which lists ran on the GPU. JPEG XL decoding and
demosaicing remain separate from this correction path.
