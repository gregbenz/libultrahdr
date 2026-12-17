/* Licensed under the Apache License, Version 2.0 <LICENSE-APACHE or
 * https://www.apache.org/licenses/LICENSE-2.0> or the MIT license
 * <LICENSE-MIT or https://opensource.org/licenses/MIT>, at your
 * option. This file may not be copied, modified, or distributed
 * except according to those terms.
 */

#ifndef ULTRAHDR_JXLENCODERHELPER_H
#define ULTRAHDR_JXLENCODERHELPER_H

#ifdef UHDR_ENABLE_JXL

#include <cstdint>

#include "ultrahdr/ultrahdrcommon.h"

namespace ultrahdr {

inline bool isJxlPixelCountSupported(uint32_t width, uint32_t height) {
  // Match the decoder's 512 MiB UINT16 RGBA output bound: 8 bytes per base pixel.
  constexpr uint64_t kMaxJxlPixels = uint64_t{64} * 1024 * 1024;
  return width != 0 && height != 0 && static_cast<uint64_t>(width) <= kMaxJxlPixels / height;
}

uhdr_error_info_t encodeJxlUltraHdrToOwnedBuffer(
    const uhdr_raw_image_t* base_image, const uhdr_raw_image_t* gain_map,
    const uhdr_gainmap_metadata_ext_t* metadata, uhdr_color_gamut_t alternate_gamut,
    uhdr_color_transfer_t alternate_transfer, int base_quality, int gain_map_quality,
    const uhdr_mem_block_t* exif, uhdr_owned_buffer_t* dest);

}  // namespace ultrahdr

#endif  // UHDR_ENABLE_JXL

#endif  // ULTRAHDR_JXLENCODERHELPER_H
