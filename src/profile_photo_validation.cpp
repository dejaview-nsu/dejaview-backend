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

int jpegPixelFormat(tjhandle codec)
{
    switch (tj3Get(codec, TJPARAM_COLORSPACE))
    {
        case TJCS_CMYK:
        case TJCS_YCCK:
            return TJPF_CMYK;
        case TJCS_GRAY:
            return TJPF_GRAY;
        default:
            return TJPF_RGB;
    }
}

bool decodeJpeg(tjhandle codec, const unsigned char *data, std::size_t bytes, int width, int height)
{
    const auto format = jpegPixelFormat(codec);
    const auto samples = static_cast<std::size_t>(width) * height * tjPixelSize[format];
    const auto precision = tj3Get(codec, TJPARAM_PRECISION);
    if (precision <= kJpegPrecision8)
    {
        std::vector<unsigned char> pixels(samples);
        return tj3Decompress8(codec, data, bytes, pixels.data(), 0, format) == 0;
    }
    if (precision <= kJpegPrecision12)
    {
        std::vector<short> pixels(samples);
        return tj3Decompress12(codec, data, bytes, pixels.data(), 0, format) == 0;
    }
    std::vector<unsigned short> pixels(samples);
    return tj3Decompress16(codec, data, bytes, pixels.data(), 0, format) == 0;
}
}  // namespace
