/* Licensed under the Apache License, Version 2.0 <LICENSE-APACHE or
 * https://www.apache.org/licenses/LICENSE-2.0> or the MIT license
 * <LICENSE-MIT or https://opensource.org/licenses/MIT>, at your
 * option. This file may not be copied, modified, or distributed
 * except according to those terms.
 */

#include "ultrahdr/jxlencoderhelper.h"

#ifdef UHDR_ENABLE_JXL

#include <jxl/encode.h>
#include <jxl/gain_map.h>
#include <jxl/resizable_parallel_runner.h>
#include <jxl/thread_parallel_runner.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <vector>

#include "ultrahdr/gainmapmetadata.h"

namespace ultrahdr {
namespace {

constexpr size_t kInitialJxlOutputSize = 64 * 1024;
constexpr size_t kMaxJxlFileSize = static_cast<size_t>(512) * 1024 * 1024;
constexpr size_t kMaxJxlBundleSize = static_cast<size_t>(256) * 1024 * 1024;
constexpr size_t kMaxExifSize = static_cast<size_t>(16) * 1024 * 1024;
// Match the decoder's 512 MiB UINT16 RGBA output bound: 8 bytes per base pixel.
constexpr size_t kMaxJxlPixels = static_cast<size_t>(64) * 1024 * 1024;
constexpr uint8_t kEmptyIccProfile = 0;

uhdr_error_info_t makeJxlStatus(uhdr_codec_err_t error_code, const char* detail) {
  uhdr_error_info_t status = g_no_error;
  status.error_code = error_code;
  status.has_detail = 1;
  snprintf(status.detail, sizeof(status.detail), "%s", detail);
  return status;
}

uhdr_error_info_t makeJxlStatus(uhdr_codec_err_t error_code, const char* detail, int value) {
  uhdr_error_info_t status = g_no_error;
  status.error_code = error_code;
  status.has_detail = 1;
  snprintf(status.detail, sizeof(status.detail), detail, value);
  return status;
}

bool mapJxlPrimaries(uhdr_color_gamut_t gamut, JxlPrimaries* primaries) {
  if (primaries == nullptr) return false;
  switch (gamut) {
    case UHDR_CG_BT_709:
      *primaries = JXL_PRIMARIES_SRGB;
      return true;
    case UHDR_CG_DISPLAY_P3:
      *primaries = JXL_PRIMARIES_P3;
      return true;
    case UHDR_CG_BT_2100:
      *primaries = JXL_PRIMARIES_2100;
      return true;
    default:
      return false;
  }
}

bool mapJxlTransfer(uhdr_color_transfer_t transfer, JxlTransferFunction* transfer_function) {
  if (transfer_function == nullptr) return false;
  switch (transfer) {
    case UHDR_CT_LINEAR:
      *transfer_function = JXL_TRANSFER_FUNCTION_LINEAR;
      return true;
    case UHDR_CT_HLG:
      *transfer_function = JXL_TRANSFER_FUNCTION_HLG;
      return true;
    case UHDR_CT_PQ:
      *transfer_function = JXL_TRANSFER_FUNCTION_PQ;
      return true;
    case UHDR_CT_SRGB:
      *transfer_function = JXL_TRANSFER_FUNCTION_SRGB;
      return true;
    default:
      return false;
  }
}

uhdr_error_info_t makeNamedColorEncoding(uhdr_color_gamut_t gamut, uhdr_color_transfer_t transfer,
                                         JxlColorEncoding* encoding) {
  if (encoding == nullptr) {
    return makeJxlStatus(UHDR_CODEC_INVALID_PARAM, "received null JXL color encoding output");
  }

  JxlColorEncodingSetToSRGB(encoding, JXL_FALSE);
  if (!mapJxlPrimaries(gamut, &encoding->primaries)) {
    return makeJxlStatus(UHDR_CODEC_UNSUPPORTED_FEATURE,
                         "no JXL color primaries mapping for color gamut %d", gamut);
  }
  if (!mapJxlTransfer(transfer, &encoding->transfer_function)) {
    return makeJxlStatus(UHDR_CODEC_UNSUPPORTED_FEATURE,
                         "no JXL transfer mapping for color transfer %d", transfer);
  }
  encoding->gamma = 0.0;
  encoding->rendering_intent = JXL_RENDERING_INTENT_RELATIVE;
  return g_no_error;
}

uhdr_error_info_t makeGainMapColorEncoding(bool grayscale, JxlColorEncoding* encoding) {
  if (encoding == nullptr) {
    return makeJxlStatus(UHDR_CODEC_INVALID_PARAM, "received null JXL gain map color encoding");
  }
  JxlColorEncodingSetToSRGB(encoding, grayscale ? JXL_TRUE : JXL_FALSE);
  encoding->rendering_intent = JXL_RENDERING_INTENT_PERCEPTUAL;
  return g_no_error;
}

bool getPackedSize(uint32_t width, uint32_t height, size_t channels, size_t* packed_size,
                   size_t* row_size) {
  if (packed_size == nullptr || row_size == nullptr || channels == 0 ||
      static_cast<size_t>(width) > std::numeric_limits<size_t>::max() / channels) {
    return false;
  }
  *row_size = static_cast<size_t>(width) * channels;
  if (*row_size == 0 ||
      static_cast<size_t>(height) > std::numeric_limits<size_t>::max() / *row_size) {
    return false;
  }
  *packed_size = *row_size * static_cast<size_t>(height);
  return true;
}

struct PackedPixels {
  std::vector<uint8_t> storage;
  const uint8_t* data = nullptr;
  size_t size = 0;
};

uhdr_error_info_t packRows(const uhdr_raw_image_t* image, size_t channels,
                           PackedPixels* packed_pixels) {
  if (image == nullptr || packed_pixels == nullptr || image->planes[UHDR_PLANE_PACKED] == nullptr) {
    return makeJxlStatus(UHDR_CODEC_INVALID_PARAM, "received null packed JXL image pixels");
  }

  size_t packed_size = 0;
  size_t row_size = 0;
  if (!getPackedSize(image->w, image->h, channels, &packed_size, &row_size)) {
    return makeJxlStatus(UHDR_CODEC_INVALID_PARAM, "JXL image dimensions overflow");
  }

  const size_t stride_pixels = image->stride[UHDR_PLANE_PACKED];
  if (stride_pixels < image->w || stride_pixels > std::numeric_limits<size_t>::max() / channels) {
    return makeJxlStatus(UHDR_CODEC_INVALID_PARAM, "JXL packed image stride is invalid");
  }
  const size_t stride_bytes = stride_pixels * channels;
  if (image->h > 1 &&
      stride_bytes > (std::numeric_limits<size_t>::max() - row_size) / (image->h - 1)) {
    return makeJxlStatus(UHDR_CODEC_INVALID_PARAM, "JXL packed image row offset overflows");
  }

  const auto* source = static_cast<const uint8_t*>(image->planes[UHDR_PLANE_PACKED]);
  if (stride_pixels == image->w) {
    packed_pixels->data = source;
    packed_pixels->size = packed_size;
    return g_no_error;
  }

  packed_pixels->storage.resize(packed_size);
  for (size_t row = 0; row < image->h; ++row) {
    memcpy(packed_pixels->storage.data() + row * row_size, source + row * stride_bytes, row_size);
  }
  packed_pixels->data = packed_pixels->storage.data();
  packed_pixels->size = packed_pixels->storage.size();
  return g_no_error;
}

uint16_t readTiffU16(const uint8_t* data, bool little_endian) {
  if (little_endian) {
    return static_cast<uint16_t>(data[0]) | static_cast<uint16_t>(data[1] << 8);
  }
  return static_cast<uint16_t>(static_cast<uint16_t>(data[0] << 8) | data[1]);
}

uint32_t readTiffU32(const uint8_t* data, bool little_endian) {
  if (little_endian) {
    return static_cast<uint32_t>(data[0]) | (static_cast<uint32_t>(data[1]) << 8) |
           (static_cast<uint32_t>(data[2]) << 16) | (static_cast<uint32_t>(data[3]) << 24);
  }
  return (static_cast<uint32_t>(data[0]) << 24) | (static_cast<uint32_t>(data[1]) << 16) |
         (static_cast<uint32_t>(data[2]) << 8) | static_cast<uint32_t>(data[3]);
}

uhdr_error_info_t makeExifBox(const uhdr_mem_block_t* exif, std::vector<uint8_t>* box_contents) {
  if (box_contents == nullptr) {
    return makeJxlStatus(UHDR_CODEC_INVALID_PARAM, "received null JXL EXIF output");
  }
  if (exif == nullptr || exif->data_sz == 0) return g_no_error;
  if (exif->data_sz > kMaxExifSize) {
    return makeJxlStatus(UHDR_CODEC_UNSUPPORTED_FEATURE, "JXL EXIF exceeds the 16 MiB size limit");
  }
  if (exif->data == nullptr) {
    return makeJxlStatus(UHDR_CODEC_INVALID_PARAM, "received null data for non-empty EXIF block");
  }

  static constexpr uint8_t kExifPrefix[] = {'E', 'x', 'i', 'f', 0, 0};
  const auto* bytes = static_cast<const uint8_t*>(exif->data);
  constexpr size_t kTiffHeaderSize = 8;
  if (exif->data_sz < sizeof(kExifPrefix) + kTiffHeaderSize ||
      memcmp(bytes, kExifPrefix, sizeof(kExifPrefix)) != 0) {
    return makeJxlStatus(UHDR_CODEC_INVALID_PARAM,
                         "EXIF must contain an Exif prefix followed by a TIFF header");
  }

  const uint8_t* tiff = bytes + sizeof(kExifPrefix);
  const size_t tiff_size = exif->data_sz - sizeof(kExifPrefix);
  const bool little_endian = tiff[0] == 'I' && tiff[1] == 'I';
  const bool big_endian = tiff[0] == 'M' && tiff[1] == 'M';
  if ((!little_endian && !big_endian) || readTiffU16(tiff + 2, little_endian) != 42) {
    return makeJxlStatus(UHDR_CODEC_INVALID_PARAM,
                         "EXIF contains an invalid TIFF byte-order header");
  }

  const uint32_t first_ifd_offset = readTiffU32(tiff + 4, little_endian);
  if (first_ifd_offset != 0) {
    if (first_ifd_offset < kTiffHeaderSize || first_ifd_offset > tiff_size - 2) {
      return makeJxlStatus(UHDR_CODEC_INVALID_PARAM, "EXIF TIFF directory offset is out of bounds");
    }
    const size_t ifd_offset = first_ifd_offset;
    const size_t entry_count = readTiffU16(tiff + ifd_offset, little_endian);
    const size_t entries_offset = ifd_offset + 2;
    const size_t remaining = tiff_size - entries_offset;
    if (remaining < 4 || entry_count > (remaining - 4) / 12) {
      return makeJxlStatus(UHDR_CODEC_INVALID_PARAM, "EXIF TIFF directory entries are truncated");
    }

    for (size_t index = 0; index < entry_count; ++index) {
      const uint8_t* entry = tiff + entries_offset + index * 12;
      if (readTiffU16(entry, little_endian) != 0x0112) continue;
      if (readTiffU16(entry + 2, little_endian) != 3 ||
          readTiffU32(entry + 4, little_endian) != 1) {
        return makeJxlStatus(UHDR_CODEC_INVALID_PARAM, "EXIF orientation tag has invalid framing");
      }
      const uint16_t exif_orientation = readTiffU16(entry + 8, little_endian);
      if (exif_orientation < 1 || exif_orientation > 8) {
        return makeJxlStatus(UHDR_CODEC_INVALID_PARAM, "EXIF orientation value is out of range");
      }
      if (exif_orientation != 1) {
        return makeJxlStatus(UHDR_CODEC_UNSUPPORTED_FEATURE,
                             "JXL encoding does not support non-identity EXIF orientation");
      }
    }
  }

  if (tiff_size > std::numeric_limits<size_t>::max() - 4) {
    return makeJxlStatus(UHDR_CODEC_INVALID_PARAM, "EXIF box size overflows");
  }
  box_contents->assign(tiff_size + 4, 0);
  memcpy(box_contents->data() + 4, tiff, tiff_size);
  return g_no_error;
}

uhdr_error_info_t drainJxlEncoder(JxlEncoder* encoder, std::vector<uint8_t>* output,
                                  size_t max_output_size) {
  if (encoder == nullptr || output == nullptr) {
    return makeJxlStatus(UHDR_CODEC_INVALID_PARAM, "received null JXL encoder output");
  }

  output->resize(kInitialJxlOutputSize);
  uint8_t* next_output = output->data();
  size_t available_output = output->size();
  while (true) {
    const JxlEncoderStatus encoder_status =
        JxlEncoderProcessOutput(encoder, &next_output, &available_output);
    if (encoder_status == JXL_ENC_SUCCESS) {
      const size_t bytes_written = static_cast<size_t>(next_output - output->data());
      if (bytes_written == 0) {
        return makeJxlStatus(UHDR_CODEC_ERROR, "libjxl produced empty output");
      }
      output->resize(bytes_written);
      return g_no_error;
    }
    if (encoder_status != JXL_ENC_NEED_MORE_OUTPUT) {
      return makeJxlStatus(UHDR_CODEC_ERROR, "libjxl failed while producing output");
    }

    const size_t written = static_cast<size_t>(next_output - output->data());
    if (output->size() >= max_output_size) {
      return makeJxlStatus(UHDR_CODEC_MEM_ERROR, "JXL output exceeds its configured size limit");
    }
    const size_t next_size =
        output->size() > max_output_size / 2 ? max_output_size : output->size() * 2;
    if (next_size <= output->size()) {
      return makeJxlStatus(UHDR_CODEC_MEM_ERROR, "JXL output buffer size overflow");
    }
    output->resize(next_size);
    next_output = output->data() + written;
    available_output = output->size() - written;
  }
}

uhdr_error_info_t encodeGainMapCodestream(const uint8_t* pixels, size_t pixel_data_size,
                                          uint32_t width, uint32_t height, uint32_t color_channels,
                                          const JxlColorEncoding& color_encoding, int quality,
                                          void* parallel_runner, std::vector<uint8_t>* codestream) {
  if (codestream == nullptr || pixels == nullptr || pixel_data_size == 0) {
    return makeJxlStatus(UHDR_CODEC_INVALID_PARAM, "JXL codestream input is empty");
  }

  std::unique_ptr<JxlEncoder, decltype(&JxlEncoderDestroy)> encoder(JxlEncoderCreate(nullptr),
                                                                    JxlEncoderDestroy);
  if (!encoder) {
    return makeJxlStatus(UHDR_CODEC_MEM_ERROR, "failed to allocate JXL encoder");
  }
  if (parallel_runner != nullptr &&
      JxlEncoderSetParallelRunner(encoder.get(), JxlResizableParallelRunner, parallel_runner) !=
          JXL_ENC_SUCCESS) {
    return makeJxlStatus(UHDR_CODEC_ERROR, "failed to set JXL parallel runner");
  }

  JxlBasicInfo basic_info;
  JxlEncoderInitBasicInfo(&basic_info);
  basic_info.xsize = width;
  basic_info.ysize = height;
  basic_info.bits_per_sample = 8;
  basic_info.exponent_bits_per_sample = 0;
  basic_info.num_color_channels = color_channels;
  basic_info.orientation = JXL_ORIENT_IDENTITY;
  basic_info.uses_original_profile = JXL_TRUE;
  if (JxlEncoderSetBasicInfo(encoder.get(), &basic_info) != JXL_ENC_SUCCESS) {
    return makeJxlStatus(UHDR_CODEC_ERROR, "failed to set JXL gain map info");
  }
  if (JxlEncoderSetColorEncoding(encoder.get(), &color_encoding) != JXL_ENC_SUCCESS) {
    return makeJxlStatus(UHDR_CODEC_ERROR, "failed to set JXL color encoding");
  }

  JxlEncoderFrameSettings* frame_settings = JxlEncoderFrameSettingsCreate(encoder.get(), nullptr);
  if (frame_settings == nullptr) {
    return makeJxlStatus(UHDR_CODEC_MEM_ERROR, "failed to allocate JXL frame settings");
  }

  if (quality == 100) {
    if (JxlEncoderSetFrameLossless(frame_settings, JXL_TRUE) != JXL_ENC_SUCCESS) {
      return makeJxlStatus(UHDR_CODEC_ERROR, "failed to set lossless JXL frame mode");
    }
  } else {
    const float distance = JxlEncoderDistanceFromQuality(static_cast<float>(quality));
    if (!std::isfinite(distance) || distance < 0.0f || distance > 25.0f) {
      return makeJxlStatus(UHDR_CODEC_INVALID_PARAM,
                           "JXL gain map quality produced an invalid distance");
    }
    if (JxlEncoderFrameSettingsSetOption(frame_settings, JXL_ENC_FRAME_SETTING_MODULAR, 1) !=
            JXL_ENC_SUCCESS ||
        JxlEncoderFrameSettingsSetOption(frame_settings, JXL_ENC_FRAME_SETTING_MODULAR_COLOR_SPACE,
                                         0) != JXL_ENC_SUCCESS) {
      return makeJxlStatus(UHDR_CODEC_ERROR, "failed to keep JXL map channels independent");
    }
    if (JxlEncoderSetFrameDistance(frame_settings, distance) != JXL_ENC_SUCCESS) {
      return makeJxlStatus(UHDR_CODEC_ERROR, "failed to set JXL gain map frame distance");
    }
  }

  JxlPixelFormat pixel_format{};
  pixel_format.num_channels = color_channels;
  pixel_format.data_type = JXL_TYPE_UINT8;
  pixel_format.endianness = JXL_NATIVE_ENDIAN;
  pixel_format.align = 0;
  if (JxlEncoderAddImageFrame(frame_settings, &pixel_format, pixels, pixel_data_size) !=
      JXL_ENC_SUCCESS) {
    return makeJxlStatus(UHDR_CODEC_ERROR, "failed to add JXL gain map frame");
  }

  JxlEncoderCloseInput(encoder.get());
  return drainJxlEncoder(encoder.get(), codestream, kMaxJxlBundleSize);
}

uhdr_error_info_t serializeGainMapBundle(const uhdr_raw_image_t* gain_map,
                                         const uhdr_gainmap_metadata_ext_t* metadata,
                                         const JxlColorEncoding& alternate_encoding, int quality,
                                         void* parallel_runner, std::vector<uint8_t>* bundle) {
  if (gain_map == nullptr || metadata == nullptr || bundle == nullptr) {
    return makeJxlStatus(UHDR_CODEC_INVALID_PARAM,
                         "received null while serializing JXL gain map bundle");
  }

  uhdr_gainmap_metadata_t validated_metadata = *metadata;
  UHDR_ERR_CHECK(uhdr_validate_gainmap_metadata_descriptor(&validated_metadata));

  const bool grayscale = gain_map->fmt == UHDR_IMG_FMT_8bppYCbCr400;
  const size_t map_channels = grayscale ? 1 : 3;
  PackedPixels packed_gain_map;
  UHDR_ERR_CHECK(packRows(gain_map, map_channels, &packed_gain_map));

  // Gain-map samples are numerical values, so keep them in their original profile.
  JxlColorEncoding gain_map_encoding;
  UHDR_ERR_CHECK(makeGainMapColorEncoding(grayscale, &gain_map_encoding));
  std::vector<uint8_t> gain_map_codestream;
  UHDR_ERR_CHECK(encodeGainMapCodestream(packed_gain_map.data, packed_gain_map.size, gain_map->w,
                                         gain_map->h, static_cast<uint32_t>(map_channels),
                                         gain_map_encoding, quality, parallel_runner,
                                         &gain_map_codestream));
  if (gain_map_codestream.size() > std::numeric_limits<uint32_t>::max()) {
    return makeJxlStatus(UHDR_CODEC_INVALID_PARAM, "JXL gain map codestream is too large");
  }

  uhdr_gainmap_metadata_frac metadata_fraction;
  UHDR_ERR_CHECK(
      uhdr_gainmap_metadata_frac::gainmapMetadataFloatToFraction(metadata, &metadata_fraction));
  std::vector<uint8_t> iso_metadata;
  UHDR_ERR_CHECK(
      uhdr_gainmap_metadata_frac::encodeGainmapMetadata(&metadata_fraction, iso_metadata));
  if (iso_metadata.empty() || iso_metadata.size() > std::numeric_limits<uint16_t>::max()) {
    return makeJxlStatus(UHDR_CODEC_INVALID_PARAM, "ISO gain map metadata size is invalid");
  }

  JxlGainMapBundle gain_map_bundle{};
  gain_map_bundle.jhgm_version = 0;
  gain_map_bundle.gain_map_metadata_size = static_cast<uint16_t>(iso_metadata.size());
  gain_map_bundle.gain_map_metadata = iso_metadata.data();
  // The bundle's structured color encoding describes the alternate HDR rendition.
  gain_map_bundle.has_color_encoding = JXL_TRUE;
  gain_map_bundle.color_encoding = alternate_encoding;
  gain_map_bundle.alt_icc_size = 0;
  gain_map_bundle.alt_icc = &kEmptyIccProfile;
  gain_map_bundle.gain_map_size = static_cast<uint32_t>(gain_map_codestream.size());
  gain_map_bundle.gain_map = gain_map_codestream.data();

  size_t bundle_size = 0;
  if (JxlGainMapGetBundleSize(&gain_map_bundle, &bundle_size) != JXL_TRUE || bundle_size == 0) {
    return makeJxlStatus(UHDR_CODEC_ERROR, "failed to calculate JXL gain map bundle size");
  }
  if (bundle_size > kMaxJxlBundleSize) {
    return makeJxlStatus(UHDR_CODEC_MEM_ERROR,
                         "JXL gain map bundle exceeds the 256 MiB size limit");
  }
  bundle->resize(bundle_size);
  size_t bytes_written = 0;
  if (JxlGainMapWriteBundle(&gain_map_bundle, bundle->data(), bundle->size(), &bytes_written) !=
          JXL_TRUE ||
      bytes_written != bundle->size()) {
    return makeJxlStatus(UHDR_CODEC_ERROR, "failed to write JXL gain map bundle");
  }
  return g_no_error;
}

uhdr_error_info_t encodeJxlContainer(const uhdr_raw_image_t* base_image,
                                     const uhdr_raw_image_t* gain_map,
                                     const uhdr_gainmap_metadata_ext_t* metadata,
                                     uhdr_color_gamut_t alternate_gamut,
                                     uhdr_color_transfer_t alternate_transfer, int base_quality,
                                     int gain_map_quality, const uhdr_mem_block_t* exif,
                                     uhdr_owned_buffer_t* dest) {
  if (base_image == nullptr || gain_map == nullptr || metadata == nullptr) {
    return makeJxlStatus(UHDR_CODEC_INVALID_PARAM, "base image, gain map, or metadata is null");
  }
  if (base_image->fmt != UHDR_IMG_FMT_32bppRGBA8888) {
    return makeJxlStatus(UHDR_CODEC_UNSUPPORTED_FEATURE,
                         "JXL base image must use UHDR_IMG_FMT_32bppRGBA8888");
  }
  if (base_image->ct != UHDR_CT_SRGB) {
    return makeJxlStatus(UHDR_CODEC_UNSUPPORTED_FEATURE,
                         "JXL base image must use the sRGB transfer function");
  }
  if (base_image->range != UHDR_CR_FULL_RANGE) {
    return makeJxlStatus(UHDR_CODEC_INVALID_PARAM, "JXL RGBA base image must use full range");
  }
  if (gain_map->fmt != UHDR_IMG_FMT_8bppYCbCr400 && gain_map->fmt != UHDR_IMG_FMT_24bppRGB888) {
    return makeJxlStatus(UHDR_CODEC_UNSUPPORTED_FEATURE,
                         "JXL gain map must use 8-bit monochrome or RGB pixels");
  }
  if (base_quality < 0 || base_quality > 100 || gain_map_quality < 0 || gain_map_quality > 100) {
    return makeJxlStatus(UHDR_CODEC_INVALID_PARAM, "JXL quality values must be from 0 to 100");
  }

  const auto dimensions_valid = [](uint32_t width, uint32_t height) {
    return width > 0 && height > 0 && width <= static_cast<uint32_t>(kMaxWidth) &&
           height <= static_cast<uint32_t>(kMaxHeight);
  };
  if (!dimensions_valid(base_image->w, base_image->h) ||
      !dimensions_valid(gain_map->w, gain_map->h) || gain_map->w > base_image->w ||
      gain_map->h > base_image->h) {
    return makeJxlStatus(UHDR_CODEC_INVALID_PARAM, "JXL image dimensions are invalid");
  }
  if (static_cast<size_t>(base_image->w) > kMaxJxlPixels / base_image->h ||
      static_cast<size_t>(gain_map->w) > kMaxJxlPixels / gain_map->h) {
    return makeJxlStatus(UHDR_CODEC_UNSUPPORTED_FEATURE,
                         "JXL image exceeds the pixel allocation limit");
  }

  JxlColorEncoding base_encoding;
  UHDR_ERR_CHECK(makeNamedColorEncoding(base_image->cg, UHDR_CT_SRGB, &base_encoding));
  JxlColorEncoding alternate_encoding;
  UHDR_ERR_CHECK(makeNamedColorEncoding(alternate_gamut, alternate_transfer, &alternate_encoding));

  std::vector<uint8_t> exif_box;
  UHDR_ERR_CHECK(makeExifBox(exif, &exif_box));

  std::unique_ptr<void, decltype(&JxlResizableParallelRunnerDestroy)> parallel_runner(
      nullptr, JxlResizableParallelRunnerDestroy);
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS) || defined(_CPPUNWIND)
  parallel_runner.reset(JxlResizableParallelRunnerCreate(nullptr));
  if (!parallel_runner) {
    return makeJxlStatus(UHDR_CODEC_MEM_ERROR, "failed to allocate JXL parallel runner");
  }
  const size_t num_threads =
      (std::max)(static_cast<size_t>(1), JxlThreadParallelRunnerDefaultNumWorkerThreads());
  JxlResizableParallelRunnerSetThreads(parallel_runner.get(), num_threads);
#endif

  std::vector<uint8_t> gain_map_bundle;
  UHDR_ERR_CHECK(serializeGainMapBundle(gain_map, metadata, alternate_encoding, gain_map_quality,
                                        parallel_runner.get(), &gain_map_bundle));

  PackedPixels packed_base;
  UHDR_ERR_CHECK(packRows(base_image, 4, &packed_base));
  std::vector<uint8_t> output;

  std::unique_ptr<JxlEncoder, decltype(&JxlEncoderDestroy)> encoder(JxlEncoderCreate(nullptr),
                                                                    JxlEncoderDestroy);
  if (!encoder) {
    return makeJxlStatus(UHDR_CODEC_MEM_ERROR, "failed to allocate JXL container encoder");
  }
  if (parallel_runner &&
      JxlEncoderSetParallelRunner(encoder.get(), JxlResizableParallelRunner, parallel_runner.get()) !=
          JXL_ENC_SUCCESS) {
    return makeJxlStatus(UHDR_CODEC_ERROR, "failed to set JXL parallel runner");
  }
  if (JxlEncoderUseContainer(encoder.get(), JXL_TRUE) != JXL_ENC_SUCCESS ||
      JxlEncoderUseBoxes(encoder.get()) != JXL_ENC_SUCCESS) {
    return makeJxlStatus(UHDR_CODEC_ERROR, "failed to enable JXL container boxes");
  }

  JxlBasicInfo basic_info;
  JxlEncoderInitBasicInfo(&basic_info);
  basic_info.xsize = base_image->w;
  basic_info.ysize = base_image->h;
  basic_info.bits_per_sample = 8;
  basic_info.exponent_bits_per_sample = 0;
  basic_info.num_color_channels = 3;
  basic_info.num_extra_channels = 1;
  basic_info.alpha_bits = 8;
  basic_info.alpha_exponent_bits = 0;
  basic_info.alpha_premultiplied = JXL_FALSE;
  basic_info.orientation = JXL_ORIENT_IDENTITY;
  // Keep source code values for lossless output; lossy output carries the named source profile.
  basic_info.uses_original_profile = base_quality == 100 ? JXL_TRUE : JXL_FALSE;
  if (JxlEncoderSetBasicInfo(encoder.get(), &basic_info) != JXL_ENC_SUCCESS) {
    return makeJxlStatus(UHDR_CODEC_ERROR, "failed to set JXL base image info");
  }

  JxlExtraChannelInfo alpha_info;
  JxlEncoderInitExtraChannelInfo(JXL_CHANNEL_ALPHA, &alpha_info);
  alpha_info.bits_per_sample = 8;
  alpha_info.exponent_bits_per_sample = 0;
  alpha_info.dim_shift = 0;
  alpha_info.alpha_premultiplied = JXL_FALSE;
  if (JxlEncoderSetExtraChannelInfo(encoder.get(), 0, &alpha_info) != JXL_ENC_SUCCESS) {
    return makeJxlStatus(UHDR_CODEC_ERROR, "failed to set JXL base alpha channel info");
  }
  if (JxlEncoderSetColorEncoding(encoder.get(), &base_encoding) != JXL_ENC_SUCCESS) {
    return makeJxlStatus(UHDR_CODEC_ERROR, "failed to set JXL base color encoding");
  }

  JxlEncoderFrameSettings* frame_settings = JxlEncoderFrameSettingsCreate(encoder.get(), nullptr);
  if (frame_settings == nullptr) {
    return makeJxlStatus(UHDR_CODEC_MEM_ERROR, "failed to allocate JXL base frame settings");
  }
  if (base_quality == 100) {
    if (JxlEncoderSetFrameLossless(frame_settings, JXL_TRUE) != JXL_ENC_SUCCESS) {
      return makeJxlStatus(UHDR_CODEC_ERROR, "failed to set lossless JXL base mode");
    }
  } else {
    const float distance = JxlEncoderDistanceFromQuality(static_cast<float>(base_quality));
    if (!std::isfinite(distance) || distance < 0.0f || distance > 25.0f) {
      return makeJxlStatus(UHDR_CODEC_INVALID_PARAM, "JXL base quality produced invalid distance");
    }
    if (JxlEncoderFrameSettingsSetOption(frame_settings, JXL_ENC_FRAME_SETTING_MODULAR, 0) !=
            JXL_ENC_SUCCESS ||
        JxlEncoderSetFrameDistance(frame_settings, distance) != JXL_ENC_SUCCESS) {
      return makeJxlStatus(UHDR_CODEC_ERROR, "failed to configure lossy JXL base frame");
    }
  }
  // Alpha remains exact independently of RGB quality; KEEP_INVISIBLE retains hidden RGB samples.
  if (JxlEncoderSetExtraChannelDistance(frame_settings, 0, 0.0f) != JXL_ENC_SUCCESS ||
      JxlEncoderFrameSettingsSetOption(frame_settings, JXL_ENC_FRAME_SETTING_KEEP_INVISIBLE, 1) !=
          JXL_ENC_SUCCESS) {
    return makeJxlStatus(UHDR_CODEC_ERROR, "failed to preserve JXL base alpha and hidden RGB");
  }

  JxlPixelFormat base_pixel_format{};
  base_pixel_format.num_channels = 4;
  base_pixel_format.data_type = JXL_TYPE_UINT8;
  base_pixel_format.endianness = JXL_NATIVE_ENDIAN;
  base_pixel_format.align = 0;
  if (JxlEncoderAddImageFrame(frame_settings, &base_pixel_format, packed_base.data,
                              packed_base.size) != JXL_ENC_SUCCESS) {
    return makeJxlStatus(UHDR_CODEC_ERROR, "failed to add JXL base image frame");
  }

  JxlBoxType gain_map_box_type = {'j', 'h', 'g', 'm'};
  if (JxlEncoderAddBox(encoder.get(), gain_map_box_type, gain_map_bundle.data(),
                       gain_map_bundle.size(), JXL_FALSE) != JXL_ENC_SUCCESS) {
    return makeJxlStatus(UHDR_CODEC_ERROR, "failed to add JXL gain map box");
  }
  if (!exif_box.empty()) {
    JxlBoxType exif_box_type = {'E', 'x', 'i', 'f'};
    if (JxlEncoderAddBox(encoder.get(), exif_box_type, exif_box.data(), exif_box.size(),
                         JXL_FALSE) != JXL_ENC_SUCCESS) {
      return makeJxlStatus(UHDR_CODEC_ERROR, "failed to add JXL EXIF box");
    }
  }

  JxlEncoderCloseInput(encoder.get());
  UHDR_ERR_CHECK(drainJxlEncoder(encoder.get(), &output, kMaxJxlFileSize));

  auto* output_buffer = static_cast<uint8_t*>(malloc(output.size()));
  if (output_buffer == nullptr) {
    return makeJxlStatus(UHDR_CODEC_MEM_ERROR, "failed to allocate owned JXL output");
  }
  memcpy(output_buffer, output.data(), output.size());
  dest->reset(output_buffer, output.size());
  return g_no_error;
}

}  // namespace

uhdr_error_info_t encodeJxlUltraHdrToOwnedBuffer(
    const uhdr_raw_image_t* base_image, const uhdr_raw_image_t* gain_map,
    const uhdr_gainmap_metadata_ext_t* metadata, uhdr_color_gamut_t alternate_gamut,
    uhdr_color_transfer_t alternate_transfer, int base_quality, int gain_map_quality,
    const uhdr_mem_block_t* exif, uhdr_owned_buffer_t* dest) {
  if (dest == nullptr) return invalidOutputDestination();
  dest->reset();
  return encodeJxlContainer(base_image, gain_map, metadata, alternate_gamut, alternate_transfer,
                            base_quality, gain_map_quality, exif, dest);
}

}  // namespace ultrahdr

#endif  // UHDR_ENABLE_JXL
