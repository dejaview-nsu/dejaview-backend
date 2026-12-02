#include "profile_photo_validation.hpp"

#include "search/magic_mime.hpp"

#include <png.h>
#include <turbojpeg.h>

#include <limits>
#include <memory>
#include <stdexcept>
#include <vector>

namespace
{
constexpr int kMinSide = 200;
constexpr int kMaxSide = 1024;
constexpr int kMaxJpegScans = 64;
constexpr int kMaxJpegCodecMemoryMiB = 32;
constexpr int kJpegPrecision8 = std::numeric_limits<unsigned char>::digits;
constexpr int kJpegPrecision12 = 12;

template <typename Size>
bool validDimensions(Size width, Size height)
{
    return width == height && width >= kMinSide && width <= kMaxSide;
}

std::expected<std::string_view, ProfilePhotoError> checkPng(std::string_view content)
{
    png_image image{};
    const std::unique_ptr<png_image, decltype(&png_image_free)> read(&image, png_image_free);
    image.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(read.get(), content.data(), content.size()))
    {
        return std::unexpected(ProfilePhotoError::Corrupted);
    }
    if (!validDimensions(image.width, image.height))
    {
        return std::unexpected(ProfilePhotoError::InvalidDimensions);
    }

    image.format = PNG_FORMAT_RGBA;
    std::vector<png_byte> pixels(PNG_IMAGE_SIZE(image));
    if (!png_image_finish_read(read.get(), nullptr, pixels.data(), 0, nullptr))
    {
        return std::unexpected(ProfilePhotoError::Corrupted);
    }
    return kProfilePhotoPng;
}
}  // namespace
