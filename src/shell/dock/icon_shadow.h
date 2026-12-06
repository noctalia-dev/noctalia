#pragma once

#include "render/core/image_decoder.h"
#include "shell/app_icon_shape.h"

namespace shell::dock {

  // Shadow mask for `source` drawn in an iconSize square with `shape`'s inset and rounded corners.
  [[nodiscard]] LoadedImageFile
  makeIconShadow(const LoadedImageFile& source, int iconSize, int density, const AppIconShape& shape = {});

} // namespace shell::dock
