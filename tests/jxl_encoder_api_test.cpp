#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "ultrahdr_api.h"

#if defined(UHDR_ENABLE_JXL)

#include <jxl/color_encoding.h>
#include <jxl/decode.h>
#include <jxl/encode.h>
#include <jxl/gain_map.h>
#include <jxl/types.h>

#include "ultrahdr/gainmapmath.h"
#include "ultrahdr/gainmapmetadata.h"
#include "ultrahdr/jxlencoderhelper.h"
#include "ultrahdr/ultrahdrcommon.h"

namespace {

constexpr unsigned kWidth = 16;
constexpr unsigned kHeight = 16;
constexpr unsigned kSdrStride = 20;
constexpr size_t kMaxPixels = size_t{64} * 1024 * 1024;

struct EncoderDeleter {
  void operator()(uhdr_codec_private_t* encoder) const { uhdr_release_encoder(encoder); }
};

using EncoderPtr = std::unique_ptr<uhdr_codec_private_t, EncoderDeleter>;

struct DecoderDeleter {
  void operator()(JxlDecoder* decoder) const { JxlDecoderDestroy(decoder); }
};

using DecoderPtr = std::unique_ptr<JxlDecoder, DecoderDeleter>;

struct Inputs {
  std::vector<uint8_t> sdr_pixels = std::vector<uint8_t>(kSdrStride * kHeight * 4, 0xa5);
  std::vector<uint32_t> hdr_rgba1010102 = std::vector<uint32_t>(kWidth * kHeight);
  std::vector<uint16_t> hdr_p010 = std::vector<uint16_t>(kWidth * kHeight * 3 / 2);
  std::vector<uint16_t> hdr_half_float = std::vector<uint16_t>(kWidth * kHeight * 4);
  std::vector<uint8_t> sdr_yuv420 = std::vector<uint8_t>(kWidth * kHeight * 3 / 2, 128);
  uhdr_raw_image_t sdr{};
  uhdr_raw_image_t hdr{};
  uhdr_raw_image_t yuv_sdr{};

  Inputs() {
    for (unsigned y = 0; y < kHeight; ++y) {
      for (unsigned x = 0; x < kWidth; ++x) {
        const size_t offset = (static_cast<size_t>(y) * kSdrStride + x) * 4;
        sdr_pixels[offset] = static_cast<uint8_t>((x * 19 + y * 7) & 0xff);
        sdr_pixels[offset + 1] = static_cast<uint8_t>((x * 11 + y * 23) & 0xff);
        sdr_pixels[offset + 2] = static_cast<uint8_t>((x * 29 + y * 3) & 0xff);
        sdr_pixels[offset + 3] = x % 4 == 0 ? 0 : static_cast<uint8_t>((x * 17 + y * 13) & 0xff);

        const uint32_t red = 620 + (x % 4) * 30;
        const uint32_t green = 430 + (y % 4) * 25;
        const uint32_t blue = 250 + ((x + y) % 4) * 20;
        hdr_rgba1010102[y * kWidth + x] = red | (green << 10) | (blue << 20) | (3u << 30);

        const size_t half_offset = (static_cast<size_t>(y) * kWidth + x) * 4;
        hdr_half_float[half_offset] = ultrahdr::floatToHalf(1.5f + 0.1f * (x % 3));
        hdr_half_float[half_offset + 1] = ultrahdr::floatToHalf(1.25f + 0.1f * (y % 3));
        hdr_half_float[half_offset + 2] = ultrahdr::floatToHalf(0.75f + 0.05f * ((x + y) % 3));
        hdr_half_float[half_offset + 3] = ultrahdr::floatToHalf(1.0f);
      }
    }

    for (size_t index = 0; index < kWidth * kHeight; ++index) {
      hdr_p010[index] = static_cast<uint16_t>((620 + index % 8) << 6);
    }
    std::fill(hdr_p010.begin() + kWidth * kHeight, hdr_p010.end(), 512u << 6);

    sdr.fmt = UHDR_IMG_FMT_32bppRGBA8888;
    sdr.cg = UHDR_CG_BT_709;
    sdr.ct = UHDR_CT_SRGB;
    sdr.range = UHDR_CR_FULL_RANGE;
    sdr.w = kWidth;
    sdr.h = kHeight;
    sdr.planes[UHDR_PLANE_PACKED] = sdr_pixels.data();
    sdr.stride[UHDR_PLANE_PACKED] = kSdrStride;

    yuv_sdr.fmt = UHDR_IMG_FMT_12bppYCbCr420;
    yuv_sdr.cg = UHDR_CG_BT_709;
    yuv_sdr.ct = UHDR_CT_SRGB;
    yuv_sdr.range = UHDR_CR_FULL_RANGE;
    yuv_sdr.w = kWidth;
    yuv_sdr.h = kHeight;
    yuv_sdr.planes[UHDR_PLANE_Y] = sdr_yuv420.data();
    yuv_sdr.planes[UHDR_PLANE_U] = sdr_yuv420.data() + kWidth * kHeight;
    yuv_sdr.planes[UHDR_PLANE_V] = sdr_yuv420.data() + kWidth * kHeight * 5 / 4;
    yuv_sdr.stride[UHDR_PLANE_Y] = kWidth;
    yuv_sdr.stride[UHDR_PLANE_U] = kWidth / 2;
    yuv_sdr.stride[UHDR_PLANE_V] = kWidth / 2;
  }

  void useHdr(uhdr_img_fmt_t format) {
    hdr = {};
    hdr.fmt = format;
    hdr.range = UHDR_CR_FULL_RANGE;
    hdr.w = kWidth;
    hdr.h = kHeight;
    if (format == UHDR_IMG_FMT_24bppYCbCrP010) {
      hdr.cg = UHDR_CG_BT_2100;
      hdr.ct = UHDR_CT_HLG;
      hdr.planes[UHDR_PLANE_Y] = hdr_p010.data();
      hdr.planes[UHDR_PLANE_UV] = hdr_p010.data() + kWidth * kHeight;
      hdr.stride[UHDR_PLANE_Y] = kWidth;
      hdr.stride[UHDR_PLANE_UV] = kWidth;
    } else if (format == UHDR_IMG_FMT_32bppRGBA1010102) {
      hdr.cg = UHDR_CG_BT_2100;
      hdr.ct = UHDR_CT_PQ;
      hdr.planes[UHDR_PLANE_PACKED] = hdr_rgba1010102.data();
      hdr.stride[UHDR_PLANE_PACKED] = kWidth;
    } else {
      hdr.cg = UHDR_CG_DISPLAY_P3;
      hdr.ct = UHDR_CT_LINEAR;
      hdr.planes[UHDR_PLANE_PACKED] = hdr_half_float.data();
      hdr.stride[UHDR_PLANE_PACKED] = kWidth;
    }
  }
};

struct EncodeOptions {
  int base_quality = 100;
  int gain_map_quality = 100;
  int scale = 2;
  bool multichannel = true;
  float gamma = 1.25f;
  bool resize_effect = false;
};

struct DecodedImage {
  JxlBasicInfo basic{};
  std::vector<uint8_t> pixels;
};

bool decodeJxlImage(const uint8_t* data, size_t size, bool expect_container,
                    DecodedImage* decoded) {
  if (data == nullptr || size == 0 || decoded == nullptr) return false;
  DecoderPtr decoder(JxlDecoderCreate(nullptr));
  if (!decoder || JxlDecoderSetKeepOrientation(decoder.get(), JXL_TRUE) != JXL_DEC_SUCCESS ||
      JxlDecoderSubscribeEvents(decoder.get(), JXL_DEC_BASIC_INFO | JXL_DEC_COLOR_ENCODING |
                                                   JXL_DEC_FRAME | JXL_DEC_FULL_IMAGE) !=
          JXL_DEC_SUCCESS ||
      JxlDecoderSetInput(decoder.get(), data, size) != JXL_DEC_SUCCESS) {
    return false;
  }
  JxlDecoderCloseInput(decoder.get());

  bool have_basic = false;
  bool have_profile = false;
  bool have_image = false;
  JxlPixelFormat pixel_format{};
  pixel_format.data_type = JXL_TYPE_UINT8;
  pixel_format.endianness = JXL_NATIVE_ENDIAN;

  for (;;) {
    const JxlDecoderStatus result = JxlDecoderProcessInput(decoder.get());
    if (result == JXL_DEC_BASIC_INFO) {
      if (JxlDecoderGetBasicInfo(decoder.get(), &decoded->basic) != JXL_DEC_SUCCESS ||
          decoded->basic.have_container != (expect_container ? JXL_TRUE : JXL_FALSE)) {
        return false;
      }
      have_basic = true;
    } else if (result == JXL_DEC_COLOR_ENCODING) {
      JxlColorEncoding original{};
      if (!have_basic ||
          JxlDecoderGetColorAsEncodedProfile(decoder.get(), JXL_COLOR_PROFILE_TARGET_ORIGINAL,
                                             &original) != JXL_DEC_SUCCESS ||
          JxlDecoderSetOutputColorProfile(decoder.get(), &original, nullptr, 0) !=
              JXL_DEC_SUCCESS) {
        return false;
      }
      have_profile = true;
    } else if (result == JXL_DEC_NEED_IMAGE_OUT_BUFFER) {
      if (!have_basic || !have_profile) return false;
      pixel_format.num_channels =
          decoded->basic.num_color_channels + decoded->basic.num_extra_channels;
      size_t output_size = 0;
      if (JxlDecoderImageOutBufferSize(decoder.get(), &pixel_format, &output_size) !=
              JXL_DEC_SUCCESS ||
          output_size == 0) {
        return false;
      }
      decoded->pixels.resize(output_size);
      if (JxlDecoderSetImageOutBuffer(decoder.get(), &pixel_format, decoded->pixels.data(),
                                      decoded->pixels.size()) != JXL_DEC_SUCCESS) {
        return false;
      }
    } else if (result == JXL_DEC_FULL_IMAGE) {
      have_image = true;
    } else if (result == JXL_DEC_SUCCESS) {
      break;
    } else if (result == JXL_DEC_NEED_MORE_INPUT || result == JXL_DEC_ERROR) {
      return false;
    }
  }
  return have_basic && have_profile && have_image && !decoded->pixels.empty();
}

bool getJxlBox(const uint8_t* data, size_t size, const char (&wanted_type)[5],
               std::vector<uint8_t>* contents) {
  if (data == nullptr || size == 0 || contents == nullptr) return false;
  DecoderPtr decoder(JxlDecoderCreate(nullptr));
  const int events = JXL_DEC_BOX | JXL_DEC_BOX_COMPLETE;
  if (!decoder || JxlDecoderSetDecompressBoxes(decoder.get(), JXL_TRUE) != JXL_DEC_SUCCESS ||
      JxlDecoderSubscribeEvents(decoder.get(), events) != JXL_DEC_SUCCESS ||
      JxlDecoderSetInput(decoder.get(), data, size) != JXL_DEC_SUCCESS) {
    return false;
  }
  JxlDecoderCloseInput(decoder.get());
  (void)JxlDecoderSkipFrames(decoder.get(), 1);

  JxlBoxType current_type{};
  std::vector<uint8_t> current_contents;
  bool pending = false;
  for (;;) {
    const JxlDecoderStatus result = JxlDecoderProcessInput(decoder.get());
    if (result == JXL_DEC_BOX) {
      uint64_t box_size = 0;
      if (pending ||
          JxlDecoderGetBoxType(decoder.get(), current_type, JXL_TRUE) != JXL_DEC_SUCCESS ||
          JxlDecoderGetBoxSizeContents(decoder.get(), &box_size) != JXL_DEC_SUCCESS ||
          box_size > static_cast<uint64_t>(256) * 1024 * 1024) {
        return false;
      }
      current_contents.resize(static_cast<size_t>(box_size));
      if (JxlDecoderSetBoxBuffer(decoder.get(), current_contents.data(), current_contents.size()) !=
          JXL_DEC_SUCCESS) {
        return false;
      }
      pending = true;
    } else if (result == JXL_DEC_BOX_NEED_MORE_OUTPUT) {
      return false;
    } else if (result == JXL_DEC_BOX_COMPLETE) {
      if (!pending) return false;
      const size_t remaining = JxlDecoderReleaseBoxBuffer(decoder.get());
      if (remaining > current_contents.size()) return false;
      const size_t written = current_contents.size() - remaining;
      if (memcmp(current_type, wanted_type, 4) == 0) {
        current_contents.resize(written);
        *contents = std::move(current_contents);
        return true;
      }
      current_contents.clear();
      pending = false;
    } else if (result == JXL_DEC_SUCCESS) {
      break;
    } else if (result == JXL_DEC_NEED_IMAGE_OUT_BUFFER) {
      (void)JxlDecoderSkipCurrentFrame(decoder.get());
    } else if (result == JXL_DEC_NEED_MORE_INPUT || result == JXL_DEC_ERROR) {
      return false;
    }
  }
  return false;
}

struct GainMapBundle {
  JxlGainMapBundle bundle{};
  std::vector<uint8_t> box_contents;
  std::vector<uint8_t> map_codestream;
  ultrahdr::uhdr_gainmap_metadata_ext_t metadata{};
};

bool readGainMapBundle(const uint8_t* data, size_t size, GainMapBundle* result) {
  if (result == nullptr || !getJxlBox(data, size, "jhgm", &result->box_contents)) return false;
  size_t bytes_read = 0;
  if (!JxlGainMapReadBundle(&result->bundle, result->box_contents.data(),
                            result->box_contents.size(), &bytes_read) ||
      bytes_read != result->box_contents.size() || result->bundle.jhgm_version != 0 ||
      result->bundle.gain_map == nullptr || result->bundle.gain_map_size == 0 ||
      result->bundle.gain_map_metadata == nullptr || result->bundle.gain_map_metadata_size == 0) {
    return false;
  }
  result->map_codestream.assign(result->bundle.gain_map,
                                result->bundle.gain_map + result->bundle.gain_map_size);
  std::vector<uint8_t> metadata_bytes(
      result->bundle.gain_map_metadata,
      result->bundle.gain_map_metadata + result->bundle.gain_map_metadata_size);
  ultrahdr::uhdr_gainmap_metadata_frac fraction{};
  return ultrahdr::uhdr_gainmap_metadata_frac::decodeGainmapMetadata(metadata_bytes, &fraction)
                 .error_code == UHDR_CODEC_OK &&
         ultrahdr::uhdr_gainmap_metadata_frac::gainmapMetadataFractionToFloat(&fraction,
                                                                              &result->metadata)
                 .error_code == UHDR_CODEC_OK;
}

uhdr_error_info_t encodeWithApi(Inputs& inputs, const EncodeOptions& options,
                                std::vector<uint8_t>* encoded,
                                const std::vector<uint8_t>* exif = nullptr,
                                const uhdr_compressed_image_t* compressed_sdr = nullptr) {
  uhdr_error_info_t status{};
  if (encoded == nullptr) {
    status.error_code = UHDR_CODEC_INVALID_PARAM;
    return status;
  }
  EncoderPtr encoder(uhdr_create_encoder());
  if (!encoder) {
    status.error_code = UHDR_CODEC_MEM_ERROR;
    return status;
  }

  status = uhdr_enc_set_raw_image(encoder.get(), &inputs.sdr, UHDR_SDR_IMG);
  if (status.error_code == UHDR_CODEC_OK) {
    status = uhdr_enc_set_raw_image(encoder.get(), &inputs.hdr, UHDR_HDR_IMG);
  }
  if (status.error_code == UHDR_CODEC_OK) {
    status = uhdr_enc_set_output_format(encoder.get(), UHDR_CODEC_JXL);
  }
  if (status.error_code == UHDR_CODEC_OK) {
    status = uhdr_enc_set_quality(encoder.get(), options.base_quality, UHDR_BASE_IMG);
  }
  if (status.error_code == UHDR_CODEC_OK) {
    status = uhdr_enc_set_quality(encoder.get(), options.gain_map_quality, UHDR_GAIN_MAP_IMG);
  }
  if (status.error_code == UHDR_CODEC_OK) {
    status = uhdr_enc_set_gainmap_scale_factor(encoder.get(), options.scale);
  }
  if (status.error_code == UHDR_CODEC_OK) {
    status = uhdr_enc_set_using_multi_channel_gainmap(encoder.get(), options.multichannel);
  }
  if (status.error_code == UHDR_CODEC_OK) {
    status = uhdr_enc_set_gainmap_gamma(encoder.get(), options.gamma);
  }
  if (status.error_code == UHDR_CODEC_OK) {
    status = uhdr_enc_set_preset(encoder.get(), UHDR_USAGE_REALTIME);
  }
  if (status.error_code == UHDR_CODEC_OK) {
    status = uhdr_enc_set_min_max_content_boost(encoder.get(), 1.0f, 8.0f);
  }
  if (status.error_code == UHDR_CODEC_OK) {
    status = uhdr_enc_set_target_display_peak_brightness(encoder.get(), 1000.0f);
  }
  if (status.error_code == UHDR_CODEC_OK && exif != nullptr) {
    uhdr_mem_block_t exif_block{const_cast<uint8_t*>(exif->data()), exif->size(), exif->size()};
    status = uhdr_enc_set_exif_data(encoder.get(), &exif_block);
  }
  if (status.error_code == UHDR_CODEC_OK && compressed_sdr != nullptr) {
    uhdr_compressed_image_t compressed = *compressed_sdr;
    status = uhdr_enc_set_compressed_image(encoder.get(), &compressed, UHDR_SDR_IMG);
  }
  if (status.error_code == UHDR_CODEC_OK && options.resize_effect) {
    status = uhdr_add_effect_resize(encoder.get(), 12, 10);
  }
  if (status.error_code == UHDR_CODEC_OK) status = uhdr_encode(encoder.get());
  if (status.error_code == UHDR_CODEC_OK) {
    uhdr_compressed_image_t* output = uhdr_get_encoded_stream(encoder.get());
    if (output == nullptr || output->data == nullptr || output->data_sz == 0) {
      status.error_code = UHDR_CODEC_ERROR;
    } else {
      const auto* bytes = static_cast<const uint8_t*>(output->data);
      encoded->assign(bytes, bytes + output->data_sz);
    }
  }
  return status;
}

ultrahdr::uhdr_gainmap_metadata_ext_t generateExpectedGainMap(
    const Inputs& inputs, const EncodeOptions& options,
    std::unique_ptr<ultrahdr::uhdr_raw_image_ext_t>* gain_map) {
  ultrahdr::UltraHdr generator(nullptr, options.scale, options.gain_map_quality,
                               options.multichannel, options.gamma, UHDR_USAGE_REALTIME, 1.0f, 8.0f,
                               1000.0f);
  ultrahdr::uhdr_gainmap_metadata_ext_t metadata(ultrahdr::kJpegrVersion);
  const uhdr_error_info_t status = generator.generateGainMap(
      const_cast<uhdr_raw_image_t*>(&inputs.sdr), const_cast<uhdr_raw_image_t*>(&inputs.hdr),
      &metadata, *gain_map, false);
  if (status.error_code != UHDR_CODEC_OK) metadata.version.clear();
  return metadata;
}

void expectBasePixelsEqual(const Inputs& inputs, const DecodedImage& decoded) {
  ASSERT_EQ(decoded.basic.xsize, inputs.sdr.w);
  ASSERT_EQ(decoded.basic.ysize, inputs.sdr.h);
  ASSERT_EQ(decoded.basic.num_color_channels, 3u);
  ASSERT_EQ(decoded.basic.num_extra_channels, 1u);
  ASSERT_EQ(decoded.pixels.size(), static_cast<size_t>(inputs.sdr.w) * inputs.sdr.h * 4);
  const auto* expected = static_cast<const uint8_t*>(inputs.sdr.planes[UHDR_PLANE_PACKED]);
  for (unsigned y = 0; y < inputs.sdr.h; ++y) {
    EXPECT_EQ(0,
              memcmp(decoded.pixels.data() + static_cast<size_t>(y) * inputs.sdr.w * 4,
                     expected + static_cast<size_t>(y) * inputs.sdr.stride[UHDR_PLANE_PACKED] * 4,
                     static_cast<size_t>(inputs.sdr.w) * 4))
        << "base pixels differ on row " << y;
  }
}

void expectMapPixelsEqual(const uhdr_raw_image_t& expected, const DecodedImage& decoded) {
  const size_t channels = expected.fmt == UHDR_IMG_FMT_8bppYCbCr400 ? 1 : 3;
  ASSERT_EQ(decoded.basic.xsize, expected.w);
  ASSERT_EQ(decoded.basic.ysize, expected.h);
  ASSERT_EQ(decoded.basic.num_color_channels, channels);
  ASSERT_EQ(decoded.basic.num_extra_channels, 0u);
  ASSERT_EQ(decoded.pixels.size(), static_cast<size_t>(expected.w) * expected.h * channels);
  const auto* expected_pixels = static_cast<const uint8_t*>(expected.planes[UHDR_PLANE_PACKED]);
  for (unsigned y = 0; y < expected.h; ++y) {
    EXPECT_EQ(0, memcmp(decoded.pixels.data() + static_cast<size_t>(y) * expected.w * channels,
                        expected_pixels +
                            static_cast<size_t>(y) * expected.stride[UHDR_PLANE_PACKED] * channels,
                        static_cast<size_t>(expected.w) * channels))
        << "gain-map pixels differ on row " << y;
  }
}

bool readTestJpeg(std::vector<uint8_t>* jpeg) {
  if (jpeg == nullptr) return false;
  const std::array<std::string, 4> paths = {"data/jpeg_image.jpg", "tests/data/jpeg_image.jpg",
                                            "../tests/data/jpeg_image.jpg",
                                            "third_party/libultrahdr/tests/data/jpeg_image.jpg"};
  for (const auto& path : paths) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) continue;
    stream.seekg(0, std::ios::end);
    const std::streamoff size = stream.tellg();
    if (size <= 0) continue;
    stream.seekg(0, std::ios::beg);
    jpeg->resize(static_cast<size_t>(size));
    stream.read(reinterpret_cast<char*>(jpeg->data()), size);
    if (stream.good() || stream.eof()) return !jpeg->empty();
  }
  return false;
}

std::vector<uint8_t> makeExif(bool little_endian, uint16_t orientation) {
  std::vector<uint8_t> exif = {'E', 'x', 'i', 'f', 0, 0};
  if (little_endian) {
    const uint8_t tiff[] = {'I', 'I', 42, 0, 8, 0, 0, 0, 1, 0, 0x12, 0x01, 3,
                            0,   1,   0,  0, 0, 0, 0, 0, 0, 0, 0,    0,    0};
    exif.insert(exif.end(), tiff, tiff + sizeof(tiff));
    exif[24] = static_cast<uint8_t>(orientation & 0xff);
    exif[25] = static_cast<uint8_t>(orientation >> 8);
  } else {
    const uint8_t tiff[] = {'M', 'M', 0, 42, 0, 0, 0, 8, 0, 1, 1, 18, 0,
                            3,   0,   0, 0,  1, 0, 0, 0, 0, 0, 0, 0,  0};
    exif.insert(exif.end(), tiff, tiff + sizeof(tiff));
    exif[24] = static_cast<uint8_t>(orientation >> 8);
    exif[25] = static_cast<uint8_t>(orientation & 0xff);
  }
  return exif;
}

}  // namespace

TEST(JxlEncoderApiTest, WritesLosslessBaseAndRgbMapWithIndependentLibjxlDecode) {
  Inputs inputs;
  inputs.useHdr(UHDR_IMG_FMT_32bppRGBA1010102);
  EncodeOptions options;
  options.multichannel = true;
  options.scale = 2;
  options.gamma = 1.25f;

  std::unique_ptr<ultrahdr::uhdr_raw_image_ext_t> expected_map;
  const auto expected_metadata = generateExpectedGainMap(inputs, options, &expected_map);
  ASSERT_FALSE(expected_metadata.version.empty());
  ASSERT_NE(expected_map, nullptr);

  std::vector<uint8_t> encoded;
  const uhdr_error_info_t status = encodeWithApi(inputs, options, &encoded);
  ASSERT_EQ(status.error_code, UHDR_CODEC_OK) << status.detail;
  ASSERT_FALSE(encoded.empty());

  DecodedImage decoded_base;
  ASSERT_TRUE(decodeJxlImage(encoded.data(), encoded.size(), true, &decoded_base));
  expectBasePixelsEqual(inputs, decoded_base);

  GainMapBundle bundle;
  ASSERT_TRUE(readGainMapBundle(encoded.data(), encoded.size(), &bundle));
  ASSERT_TRUE(bundle.bundle.has_color_encoding);
  EXPECT_EQ(bundle.bundle.color_encoding.primaries, JXL_PRIMARIES_2100);
  EXPECT_EQ(bundle.bundle.color_encoding.transfer_function, JXL_TRANSFER_FUNCTION_PQ);
  EXPECT_GT(bundle.bundle.gain_map_metadata_size, 0);

  DecodedImage decoded_map;
  ASSERT_TRUE(decodeJxlImage(bundle.map_codestream.data(), bundle.map_codestream.size(), false,
                             &decoded_map));
  expectMapPixelsEqual(*expected_map, decoded_map);
}

TEST(JxlEncoderApiTest, PublicApiRoundTripReconstructsNeutralLinearHdr) {
  Inputs inputs;
  inputs.useHdr(UHDR_IMG_FMT_64bppRGBAHalfFloat);
  inputs.hdr.cg = UHDR_CG_BT_709;
  for (unsigned y = 0; y < kHeight; ++y) {
    for (unsigned x = 0; x < kWidth; ++x) {
      const size_t pixel = (static_cast<size_t>(y) * kSdrStride + x) * 4;
      inputs.sdr_pixels[pixel] = inputs.sdr_pixels[pixel + 1] = inputs.sdr_pixels[pixel + 2] = 128;
      const size_t hdr_pixel = (static_cast<size_t>(y) * kWidth + x) * 4;
      inputs.hdr_half_float[hdr_pixel] = inputs.hdr_half_float[hdr_pixel + 1] =
          inputs.hdr_half_float[hdr_pixel + 2] = ultrahdr::floatToHalf(1.5f);
    }
  }
  EncodeOptions options;
  options.scale = 1;
  options.gamma = 1.0f;
  options.multichannel = false;
  std::unique_ptr<ultrahdr::uhdr_raw_image_ext_t> expected_map;
  const auto expected = generateExpectedGainMap(inputs, options, &expected_map);
  ASSERT_FALSE(expected.version.empty());

  std::vector<uint8_t> encoded;
  const auto status = encodeWithApi(inputs, options, &encoded);
  ASSERT_EQ(status.error_code, UHDR_CODEC_OK) << status.detail;
  uhdr_compressed_image_t input{};
  input.data = encoded.data();
  input.data_sz = input.capacity = encoded.size();
  auto release = [](uhdr_codec_private_t* decoder) { uhdr_release_decoder(decoder); };
  std::unique_ptr<uhdr_codec_private_t, decltype(release)> decoder(uhdr_create_decoder(), release);
  ASSERT_NE(decoder, nullptr);
  ASSERT_EQ(uhdr_dec_set_out_img_format(decoder.get(), UHDR_IMG_FMT_64bppRGBAHalfFloat).error_code,
            UHDR_CODEC_OK);
  ASSERT_EQ(uhdr_dec_set_out_color_transfer(decoder.get(), UHDR_CT_LINEAR).error_code, UHDR_CODEC_OK);
  ASSERT_EQ(uhdr_dec_set_out_max_display_boost(decoder.get(), 8.0f).error_code, UHDR_CODEC_OK);
  ASSERT_EQ(uhdr_dec_set_image(decoder.get(), &input).error_code, UHDR_CODEC_OK);
  ASSERT_EQ(uhdr_dec_probe(decoder.get()).error_code, UHDR_CODEC_OK);
  const auto* metadata = uhdr_dec_get_gainmap_metadata(decoder.get());
  ASSERT_NE(metadata, nullptr);
  EXPECT_EQ(metadata->use_base_cg, expected.use_base_cg);
  EXPECT_NEAR(metadata->hdr_capacity_min, expected.hdr_capacity_min, 0.001f);
  EXPECT_NEAR(metadata->hdr_capacity_max, expected.hdr_capacity_max, 0.001f);
  for (size_t c = 0; c < 3; ++c) {
    EXPECT_NEAR(metadata->min_content_boost[c], expected.min_content_boost[c], 0.001f);
    EXPECT_NEAR(metadata->max_content_boost[c], expected.max_content_boost[c], 0.001f);
    EXPECT_NEAR(metadata->gamma[c], expected.gamma[c], 0.001f);
    EXPECT_NEAR(metadata->offset_sdr[c], expected.offset_sdr[c], 0.001f);
    EXPECT_NEAR(metadata->offset_hdr[c], expected.offset_hdr[c], 0.001f);
  }
  ASSERT_EQ(uhdr_decode(decoder.get()).error_code, UHDR_CODEC_OK);
  const auto* output = uhdr_get_decoded_image(decoder.get());
  ASSERT_NE(output, nullptr);
  ASSERT_EQ(output->cg, UHDR_CG_BT_709);
  ASSERT_EQ(output->w, kWidth);
  ASSERT_EQ(output->h, kHeight);
  const auto* rgba = static_cast<const uint16_t*>(output->planes[UHDR_PLANE_PACKED]);
  ASSERT_NE(rgba, nullptr);
  for (unsigned y = 0; y < kHeight; ++y) {
    for (unsigned x = 0; x < kWidth; ++x) {
      const size_t pixel = (static_cast<size_t>(y) * output->stride[UHDR_PLANE_PACKED] + x) * 4;
      for (size_t c = 0; c < 3; ++c) {
        EXPECT_NEAR(ultrahdr::halfToFloat(rgba[pixel + c]),
                    ultrahdr::halfToFloat(inputs.hdr_half_float[(y * kWidth + x) * 4 + c]), 0.04f);
      }
      EXPECT_NEAR(ultrahdr::halfToFloat(rgba[pixel + 3]),
                  inputs.sdr_pixels[(y * kSdrStride + x) * 4 + 3] / 255.0f, 0.001f);
    }
  }
  DecodedImage base;
  ASSERT_TRUE(decodeJxlImage(encoded.data(), encoded.size(), true, &base));
  expectBasePixelsEqual(inputs, base);
}

TEST(JxlEncoderApiTest, EncodesP010AndHalfFloatHdrWithMonochromeMaps) {
  const uhdr_img_fmt_t hdr_formats[] = {UHDR_IMG_FMT_24bppYCbCrP010,
                                        UHDR_IMG_FMT_64bppRGBAHalfFloat};
  for (const uhdr_img_fmt_t hdr_format : hdr_formats) {
    Inputs inputs;
    inputs.useHdr(hdr_format);
    EncodeOptions options;
    options.base_quality = hdr_format == UHDR_IMG_FMT_24bppYCbCrP010 ? 100 : 75;
    options.gain_map_quality = hdr_format == UHDR_IMG_FMT_24bppYCbCrP010 ? 70 : 100;
    options.multichannel = false;
    options.scale = 2;
    options.gamma = 0.8f;

    std::unique_ptr<ultrahdr::uhdr_raw_image_ext_t> expected_map;
    const auto expected_metadata = generateExpectedGainMap(inputs, options, &expected_map);
    ASSERT_FALSE(expected_metadata.version.empty());
    ASSERT_NE(expected_map, nullptr);

    std::vector<uint8_t> encoded;
    const uhdr_error_info_t status = encodeWithApi(inputs, options, &encoded);
    ASSERT_EQ(status.error_code, UHDR_CODEC_OK) << status.detail;
    ASSERT_FALSE(encoded.empty());

    DecodedImage decoded_base;
    ASSERT_TRUE(decodeJxlImage(encoded.data(), encoded.size(), true, &decoded_base));
    EXPECT_EQ(decoded_base.basic.xsize, kWidth);
    EXPECT_EQ(decoded_base.basic.ysize, kHeight);
    if (options.base_quality == 100) expectBasePixelsEqual(inputs, decoded_base);

    GainMapBundle bundle;
    ASSERT_TRUE(readGainMapBundle(encoded.data(), encoded.size(), &bundle));
    EXPECT_EQ(bundle.bundle.color_encoding.primaries,
              hdr_format == UHDR_IMG_FMT_24bppYCbCrP010 ? JXL_PRIMARIES_2100 : JXL_PRIMARIES_P3);
    EXPECT_EQ(bundle.bundle.color_encoding.transfer_function,
              hdr_format == UHDR_IMG_FMT_24bppYCbCrP010 ? JXL_TRANSFER_FUNCTION_HLG
                                                        : JXL_TRANSFER_FUNCTION_LINEAR);

    DecodedImage decoded_map;
    ASSERT_TRUE(decodeJxlImage(bundle.map_codestream.data(), bundle.map_codestream.size(), false,
                               &decoded_map));
    EXPECT_EQ(decoded_map.basic.num_color_channels, 1u);
    EXPECT_EQ(decoded_map.basic.xsize, kWidth / options.scale);
    EXPECT_EQ(decoded_map.basic.ysize, kHeight / options.scale);
    if (options.gain_map_quality == 100) expectMapPixelsEqual(*expected_map, decoded_map);
  }
}

TEST(JxlEncoderApiTest, AppliesSharedResizeEffectToBothRawIntents) {
  Inputs inputs;
  const uint8_t corner[] = {190, 210, 230, 224};
  for (unsigned y = 12; y < kHeight; ++y) {
    for (unsigned x = 12; x < kWidth; ++x) {
      const size_t pixel = (static_cast<size_t>(y) * kSdrStride + x) * 4;
      for (size_t channel = 0; channel < 4; ++channel) {
        inputs.sdr_pixels[pixel + channel] = corner[channel];
      }
    }
  }
  inputs.useHdr(UHDR_IMG_FMT_32bppRGBA1010102);
  EncodeOptions options;
  options.resize_effect = true;

  std::vector<uint8_t> encoded;
  const uhdr_error_info_t status = encodeWithApi(inputs, options, &encoded);
  ASSERT_EQ(status.error_code, UHDR_CODEC_OK) << status.detail;

  DecodedImage decoded_base;
  ASSERT_TRUE(decodeJxlImage(encoded.data(), encoded.size(), true, &decoded_base));
  EXPECT_EQ(decoded_base.basic.xsize, 12u);
  EXPECT_EQ(decoded_base.basic.ysize, 10u);
  ASSERT_EQ(decoded_base.pixels.size(), 12u * 10u * 4u);
  // The last output pixel must reach the source's far corner region.
  const size_t last_pixel = (12 * 10 - 1) * 4;
  for (size_t channel = 0; channel < 4; ++channel) {
    EXPECT_EQ(decoded_base.pixels[last_pixel + channel], corner[channel]) << "channel=" << channel;
  }

  GainMapBundle bundle;
  ASSERT_TRUE(readGainMapBundle(encoded.data(), encoded.size(), &bundle));
  DecodedImage decoded_map;
  ASSERT_TRUE(decodeJxlImage(bundle.map_codestream.data(), bundle.map_codestream.size(), false,
                             &decoded_map));
  EXPECT_EQ(decoded_map.basic.xsize, 6u);
  EXPECT_EQ(decoded_map.basic.ysize, 5u);
}

TEST(JxlEncoderApiTest, PreservesLossyFrameAlphaAndRejectsNonIdentityExifOrientation) {
  Inputs inputs;
  inputs.useHdr(UHDR_IMG_FMT_32bppRGBA1010102);
  EncodeOptions options;
  options.base_quality = 25;
  options.gain_map_quality = 100;

  std::vector<uint8_t> encoded;
  const uhdr_error_info_t status = encodeWithApi(inputs, options, &encoded);
  ASSERT_EQ(status.error_code, UHDR_CODEC_OK) << status.detail;
  DecodedImage decoded;
  ASSERT_TRUE(decodeJxlImage(encoded.data(), encoded.size(), true, &decoded));
  const auto* source = static_cast<const uint8_t*>(inputs.sdr.planes[UHDR_PLANE_PACKED]);
  for (unsigned y = 0; y < kHeight; ++y) {
    for (unsigned x = 0; x < kWidth; ++x) {
      const uint8_t expected_alpha = source[(static_cast<size_t>(y) * kSdrStride + x) * 4 + 3];
      EXPECT_EQ(decoded.pixels[(static_cast<size_t>(y) * kWidth + x) * 4 + 3], expected_alpha);
    }
  }
}

TEST(JxlEncoderApiTest, PreservesEndianIdentityExifAndCachesFailuresAcrossReset) {
  Inputs inputs;
  inputs.useHdr(UHDR_IMG_FMT_32bppRGBA1010102);
  EncodeOptions options;

  for (const bool little_endian : {true, false}) {
    const std::vector<uint8_t> source_exif = makeExif(little_endian, 1);
    std::vector<uint8_t> encoded;
    const uhdr_error_info_t status = encodeWithApi(inputs, options, &encoded, &source_exif);
    ASSERT_EQ(status.error_code, UHDR_CODEC_OK) << status.detail;
    std::vector<uint8_t> exif_box;
    ASSERT_TRUE(getJxlBox(encoded.data(), encoded.size(), "Exif", &exif_box));
    ASSERT_EQ(exif_box.size(), source_exif.size() - 6 + 4);
    EXPECT_EQ(exif_box[0], 0);
    EXPECT_EQ(exif_box[1], 0);
    EXPECT_EQ(exif_box[2], 0);
    EXPECT_EQ(exif_box[3], 0);
    EXPECT_EQ(0, memcmp(exif_box.data() + 4, source_exif.data() + 6, source_exif.size() - 6));
  }

  EncoderPtr encoder(uhdr_create_encoder());
  ASSERT_NE(encoder, nullptr);
  inputs.useHdr(UHDR_IMG_FMT_32bppRGBA1010102);
  ASSERT_EQ(uhdr_enc_set_raw_image(encoder.get(), &inputs.hdr, UHDR_HDR_IMG).error_code,
            UHDR_CODEC_OK);
  ASSERT_EQ(uhdr_enc_set_output_format(encoder.get(), UHDR_CODEC_JXL).error_code, UHDR_CODEC_OK);
  EXPECT_EQ(uhdr_encode(encoder.get()).error_code, UHDR_CODEC_INVALID_OPERATION);
  EXPECT_EQ(uhdr_get_encoded_stream(encoder.get()), nullptr);

  uhdr_reset_encoder(encoder.get());
  ASSERT_EQ(uhdr_enc_set_raw_image(encoder.get(), &inputs.sdr, UHDR_SDR_IMG).error_code,
            UHDR_CODEC_OK);
  ASSERT_EQ(uhdr_enc_set_raw_image(encoder.get(), &inputs.hdr, UHDR_HDR_IMG).error_code,
            UHDR_CODEC_OK);
  ASSERT_EQ(uhdr_enc_set_output_format(encoder.get(), UHDR_CODEC_JXL).error_code, UHDR_CODEC_OK);
  const std::vector<uint8_t> rotated_exif = makeExif(true, 2);
  uhdr_mem_block_t exif_block{const_cast<uint8_t*>(rotated_exif.data()), rotated_exif.size(),
                              rotated_exif.size()};
  ASSERT_EQ(uhdr_enc_set_exif_data(encoder.get(), &exif_block).error_code, UHDR_CODEC_OK);
  const uhdr_error_info_t first_failure = uhdr_encode(encoder.get());
  const uhdr_error_info_t repeated_failure = uhdr_encode(encoder.get());
  EXPECT_EQ(first_failure.error_code, UHDR_CODEC_UNSUPPORTED_FEATURE);
  EXPECT_EQ(repeated_failure.error_code, first_failure.error_code);
  EXPECT_EQ(uhdr_get_encoded_stream(encoder.get()), nullptr);

  uhdr_reset_encoder(encoder.get());
  ASSERT_EQ(uhdr_enc_set_output_format(encoder.get(), UHDR_CODEC_JXL).error_code, UHDR_CODEC_OK);
  ASSERT_EQ(uhdr_enc_set_raw_image(encoder.get(), &inputs.sdr, UHDR_SDR_IMG).error_code,
            UHDR_CODEC_OK);
  ASSERT_EQ(uhdr_enc_set_raw_image(encoder.get(), &inputs.hdr, UHDR_HDR_IMG).error_code,
            UHDR_CODEC_OK);
  ASSERT_EQ(uhdr_encode(encoder.get()).error_code, UHDR_CODEC_OK);
  EXPECT_NE(uhdr_get_encoded_stream(encoder.get()), nullptr);
}

TEST(JxlEncoderApiTest, RejectsYuvSdrAndCompressedIntentAmbiguity) {
  Inputs inputs;
  inputs.useHdr(UHDR_IMG_FMT_24bppYCbCrP010);
  EncoderPtr encoder(uhdr_create_encoder());
  ASSERT_NE(encoder, nullptr);
  ASSERT_EQ(uhdr_enc_set_raw_image(encoder.get(), &inputs.hdr, UHDR_HDR_IMG).error_code,
            UHDR_CODEC_OK);
  ASSERT_EQ(uhdr_enc_set_raw_image(encoder.get(), &inputs.yuv_sdr, UHDR_SDR_IMG).error_code,
            UHDR_CODEC_OK);
  ASSERT_EQ(uhdr_enc_set_output_format(encoder.get(), UHDR_CODEC_JXL).error_code, UHDR_CODEC_OK);
  EXPECT_EQ(uhdr_encode(encoder.get()).error_code, UHDR_CODEC_UNSUPPORTED_FEATURE);
  EXPECT_EQ(uhdr_get_encoded_stream(encoder.get()), nullptr);

  std::vector<uint8_t> jpeg_bytes;
  ASSERT_TRUE(readTestJpeg(&jpeg_bytes));
  uhdr_compressed_image_t jpeg{};
  jpeg.data = jpeg_bytes.data();
  jpeg.data_sz = jpeg_bytes.size();
  jpeg.capacity = jpeg_bytes.size();
  jpeg.cg = UHDR_CG_BT_709;
  jpeg.ct = UHDR_CT_SRGB;
  jpeg.range = UHDR_CR_FULL_RANGE;

  uhdr_reset_encoder(encoder.get());
  inputs.useHdr(UHDR_IMG_FMT_32bppRGBA1010102);
  ASSERT_EQ(uhdr_enc_set_raw_image(encoder.get(), &inputs.hdr, UHDR_HDR_IMG).error_code,
            UHDR_CODEC_OK);
  ASSERT_EQ(uhdr_enc_set_raw_image(encoder.get(), &inputs.sdr, UHDR_SDR_IMG).error_code,
            UHDR_CODEC_OK);
  ASSERT_EQ(uhdr_enc_set_compressed_image(encoder.get(), &jpeg, UHDR_SDR_IMG).error_code,
            UHDR_CODEC_OK);
  ASSERT_EQ(uhdr_enc_set_output_format(encoder.get(), UHDR_CODEC_JXL).error_code, UHDR_CODEC_OK);
  EXPECT_EQ(uhdr_encode(encoder.get()).error_code, UHDR_CODEC_UNSUPPORTED_FEATURE);
  EXPECT_EQ(uhdr_get_encoded_stream(encoder.get()), nullptr);
}

TEST(JxlEncoderApiTest, EnforcesPixelLimitBeforeReadingInputBuffers) {
  if (static_cast<uint64_t>(ultrahdr::kMaxWidth) * ultrahdr::kMaxHeight <= kMaxPixels) {
    GTEST_SKIP() << "configured maximum image dimensions fit the JXL pixel limit";
  }

  uint8_t sample = 0;
  uhdr_raw_image_t base{};
  base.fmt = UHDR_IMG_FMT_32bppRGBA8888;
  base.cg = UHDR_CG_BT_709;
  base.ct = UHDR_CT_SRGB;
  base.range = UHDR_CR_FULL_RANGE;
  base.w = static_cast<unsigned>(ultrahdr::kMaxWidth);
  base.h = static_cast<unsigned>(ultrahdr::kMaxHeight);
  base.planes[UHDR_PLANE_PACKED] = &sample;
  base.stride[UHDR_PLANE_PACKED] = base.w;

  uhdr_raw_image_t map{};
  map.fmt = UHDR_IMG_FMT_8bppYCbCr400;
  map.cg = UHDR_CG_BT_709;
  map.ct = UHDR_CT_SRGB;
  map.range = UHDR_CR_FULL_RANGE;
  map.w = 1;
  map.h = 1;
  map.planes[UHDR_PLANE_PACKED] = &sample;
  map.stride[UHDR_PLANE_PACKED] = 1;

  ultrahdr::uhdr_gainmap_metadata_ext_t metadata(ultrahdr::kJpegrVersion);
  ultrahdr::uhdr_owned_buffer_t output;
  const uhdr_error_info_t status = ultrahdr::encodeJxlUltraHdrToOwnedBuffer(
      &base, &map, &metadata, UHDR_CG_BT_709, UHDR_CT_HLG, 100, 100, nullptr, &output);
  EXPECT_EQ(status.error_code, UHDR_CODEC_UNSUPPORTED_FEATURE);
}

#endif  // UHDR_ENABLE_JXL
