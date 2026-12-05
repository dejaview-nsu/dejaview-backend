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

std::expected<std::string_view, ProfilePhotoError> checkJpeg(std::string_view content)
{
    const std::unique_ptr<void, decltype(&tj3Destroy)> codec(tj3Init(TJINIT_DECOMPRESS),
                                                             tj3Destroy);
    if (!codec || tj3Set(codec.get(), TJPARAM_STOPONWARNING, 1) != 0 ||
        tj3Set(codec.get(), TJPARAM_SCANLIMIT, kMaxJpegScans) != 0 ||
        tj3Set(codec.get(), TJPARAM_MAXMEMORY, kMaxJpegCodecMemoryMiB) != 0)
    {
        throw std::runtime_error("Не удалось инициализировать декодер JPEG");
    }

    const auto *data = reinterpret_cast<const unsigned char *>(content.data());
    if (tj3DecompressHeader(codec.get(), data, content.size()) != 0)
    {
        return std::unexpected(ProfilePhotoError::Corrupted);
    }
    const auto width = tj3Get(codec.get(), TJPARAM_JPEGWIDTH);
    const auto height = tj3Get(codec.get(), TJPARAM_JPEGHEIGHT);
    if (!validDimensions(width, height))
    {
        return std::unexpected(ProfilePhotoError::InvalidDimensions);
    }
    if (!decodeJpeg(codec.get(), data, content.size(), width, height))
    {
        return std::unexpected(ProfilePhotoError::Corrupted);
    }
    return kProfilePhotoJpeg;
}
}  // namespace

std::expected<std::string_view, ProfilePhotoError> checkProfilePhoto(std::string_view content)
{
    if (content.empty())
    {
        return std::unexpected(ProfilePhotoError::Required);
    }
    if (content.size() > kMaxProfilePhotoBytes)
    {
        return std::unexpected(ProfilePhotoError::TooLarge);
    }

    const auto mime = magicMime(content);
    if (mime == kProfilePhotoPng)
    {
        return checkPng(content);
    }
    if (mime == kProfilePhotoJpeg)
    {
        return checkJpeg(content);
    }
    return std::unexpected(ProfilePhotoError::UnsupportedFormat);
}

ProfilePhotoDecoder::ProfilePhotoDecoder(std::size_t workers) : workers_{workers, "image-decode"}
{
    if (workers == 0)
    {
        throw std::invalid_argument("Декодеру фотографий нужен хотя бы один рабочий поток");
    }
    workers_.start();
}

drogon::Task<std::expected<std::string_view, ProfilePhotoError>> ProfilePhotoDecoder::check(
    std::string_view content)
{
    std::expected<std::string_view, ProfilePhotoError> result;
    co_await drogon::queueInLoopCoro(
        workers_.getNextLoop(), [&] { result = checkProfilePhoto(content); },
        trantor::EventLoop::getEventLoopOfCurrentThread());
    co_return result;
}
