// Windows-only stub for SkPngDecoder::Decode.
//
// YACut builds trimmed Skia with skia_use_libpng_decode = false to avoid
// bundling libpng. On Windows, DirectWrite's SkScalerContext_DW::generatePngMetrics
// unconditionally references SkPngDecoder::Decode(sk_sp<SkData>, ...) and gracefully
// falls back when it returns nullptr.
#include "include/codec/SkPngDecoder.h"
#include "include/core/SkData.h"

namespace SkPngDecoder {

std::unique_ptr<SkCodec> Decode(sk_sp<SkData>,
                                SkCodec::Result* result,
                                SkCodecs::DecodeContext) {
  if (result) {
    *result = SkCodec::kUnimplemented;
  }
  return nullptr;
}

}  // namespace SkPngDecoder
