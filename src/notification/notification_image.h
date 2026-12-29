#pragma once

#include "notification/notification.h"

#include <cstdint>
#include <vector>

// image-data comes from any D-Bus client, so its geometry must not be trusted over the buffer size.
bool validNotificationImage(const NotificationImageData& img);

// Tightly packed RGBA copy of the image; false when validNotificationImage() rejects it.
bool packContiguousRgba(const NotificationImageData& img, std::vector<std::uint8_t>& outRgba, int& outW, int& outH);

// Fits tightly packed RGBA within maxSide x maxSide, keeping the aspect; never upscales.
void downscaleRgbaIfNeeded(std::vector<std::uint8_t>& rgba, int& w, int& h, int maxSide);

// Leaves images within maxSide untouched and replaces larger ones with fitted, tightly packed RGBA.
// Returns false when the image is unusable.
bool shrinkNotificationImage(NotificationImageData& image, int maxSide);
