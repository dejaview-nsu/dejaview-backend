#include "movies/media.hpp"

#include "error_response.hpp"
#include "storage/image_requests.hpp"
#include "storage/minio.hpp"

#include <drogon/HttpAppFramework.h>

#include <algorithm>
#include <cctype>
#include <optional>
#include <string_view>
#include <utility>

using namespace drogon;

namespace
{
constexpr std::size_t kMaxImageBytes = 2 * 1024 * 1024;
constexpr std::size_t kMaxFilenameBytes = 255;
constexpr std::string_view kFilenameStem =
    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-";

struct ImageFormat
{
    std::string_view mime;
    ContentType type;
};

std::optional<ImageFormat> imageFormat(std::string_view name)
{
    const auto dot = name.find('.');
    if (name.size() > kMaxFilenameBytes || dot == 0 || dot == name.npos ||
        name.substr(0, dot).find_first_not_of(kFilenameStem) != name.npos)
    {
        return std::nullopt;
    }
    auto extension = std::string(name.substr(dot + 1));
    std::ranges::transform(extension, extension.begin(),
                           [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    if (extension == "jpg" || extension == "jpeg") return ImageFormat{"image/jpeg", CT_IMAGE_JPG};
    if (extension == "png") return ImageFormat{"image/png", CT_IMAGE_PNG};
    if (extension == "webp") return ImageFormat{"image/webp", CT_IMAGE_WEBP};
    return std::nullopt;
}

HttpResponsePtr catalogError(HttpStatusCode status, std::string_view code, std::string_view message)
{
    auto response = errorResponse(status, code, message);
    response->addHeader("cache-control", "no-store");
    return response;
}
}  // namespace

Task<HttpResponsePtr> movieImageHandler(MovieImageSettings settings, std::string size,
                                        std::string name)
{
    const auto format = imageFormat(name);
    if (!settings.storage || settings.bucket.empty() || (size != "w500" && size != "w185") ||
        !format)
    {
        co_return catalogError(k404NotFound, "NOT_FOUND", "Изображение не найдено");
    }
    auto permit = settings.budget.tryAcquire();
    if (!permit) co_return imageBusy();
    auto object =
        co_await settings.storage->get(settings.bucket, size + '/' + name, kMaxImageBytes);
    if (!object)
    {
        if (object.error() == MinioError::NotFound)
            co_return catalogError(k404NotFound, "NOT_FOUND", "Изображение не найдено");
        if (object.error() == MinioError::Busy) co_return imageBusy();
        if (object.error() == MinioError::TooLarge)
            co_return catalogError(k502BadGateway, "IMAGE_INVALID", "Изображение недоступно");
        co_return catalogError(k503ServiceUnavailable, "IMAGE_UNAVAILABLE",
                               "Изображение временно недоступно");
    }
    if (object->body.empty() || object->contentType != format->mime)
        co_return catalogError(k502BadGateway, "IMAGE_INVALID", "Изображение недоступно");

    auto response = imageResponse(std::move(object->body), format->type, std::move(permit));
    response->addHeader("cache-control", "public, max-age=3600");
    co_return response;
}

void registerMovieImageRoute(HttpAppFramework &framework,
                             std::shared_ptr<const MovieImageSettings> settings,
                             ImageRequests requests)
{
    framework.registerHandler(
        std::string(kMovieImagePath) + "/{size}/{name}",
        [settings = std::move(settings), requests = std::move(requests)](
            HttpRequestPtr, std::string size, std::string name)
        {
            return finishImageRequest(
                requests, movieImageHandler(*settings, std::move(size), std::move(name)));
        },
        {Get});
}
