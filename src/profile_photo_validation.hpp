#pragma once

#include <drogon/utils/coroutine.h>
#include <trantor/net/EventLoopThreadPool.h>

#include <cstddef>
#include <expected>
#include <string_view>

inline constexpr std::size_t kMaxProfilePhotoBytes = 5 * 1024 * 1024;
inline constexpr std::string_view kProfilePhotoPng = "image/png";
inline constexpr std::string_view kProfilePhotoJpeg = "image/jpeg";

enum class ProfilePhotoError
{
    Required,
    TooLarge,
    UnsupportedFormat,
    InvalidDimensions,
    Corrupted
};

// MIME определяется по содержимому. Геометрия проверяется до декодирования пикселей.
std::expected<std::string_view, ProfilePhotoError> checkProfilePhoto(std::string_view content);

class ProfilePhotoDecoder
{
  public:
    ProfilePhotoDecoder();

    // Владелец тела запроса должен держать его до завершения проверки.
    drogon::Task<std::expected<std::string_view, ProfilePhotoError>> check(
        std::string_view content);

  private:
    static constexpr std::size_t kWorkerCount = 2;
    trantor::EventLoopThreadPool workers_{kWorkerCount, "image-decode"};
};
