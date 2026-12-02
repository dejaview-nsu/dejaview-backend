#include "storage/minio.hpp"

#include "auth/crypto.hpp"

#include <curl/curl.h>
#include <trantor/utils/Logger.h>

#include <algorithm>
#include <exception>
#include <memory>
#include <ranges>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace
{
constexpr long kConnectTimeoutMs = 1000;
constexpr long kRequestTimeoutMs = 5000;
constexpr std::size_t kMaxWriteReplyBytes = 8 * 1024;
constexpr std::size_t kMinBucketNameBytes = 3;
constexpr std::size_t kMaxBucketNameBytes = 63;
constexpr std::size_t kMaxObjectKeyBytes = 1024;
constexpr long kFirstSuccessStatus = 200;
constexpr long kFirstRedirectStatus = 300;
constexpr long kNotFoundStatus = 404;

struct Download
{
    std::size_t maxBytes;
    std::string bytes;
};

std::size_t receive(char *data, std::size_t size, std::size_t count, void *userdata)
{
    auto &download = *static_cast<Download *>(userdata);
    const std::size_t length = size * count;  // CURLOPT_WRITEFUNCTION передаёт size = 1
    if (length > download.maxBytes - download.bytes.size())
    {
        return CURL_WRITEFUNC_ERROR;
    }
    try
    {
        download.bytes.append(data, length);
    }
    catch (const std::exception &)
    {
        // Исключение C++ не должно выходить из callback libcurl.
        return CURL_WRITEFUNC_ERROR;
    }
    return length;
}

std::string objectUrl(const MinioConfig &config, std::string_view bucket, std::string_view key)
{
    std::string url = config.endpoint;
    url += '/';
    url += bucket;
    // Для S3 слеши внутри ключа остаются разделителями пути.
    for (const auto &part : key | std::views::split('/'))
    {
        url += '/';
        const std::string_view segment(part);
        if (segment.empty())
        {
            continue;
        }
        const std::unique_ptr<char, decltype(&curl_free)> encoded(
            curl_easy_escape(nullptr, segment.data(), static_cast<int>(segment.size())), curl_free);
        if (!encoded)
        {
            return {};
        }
        url += encoded.get();
    }
    return url;
}

bool validObjectKey(std::string_view key)
{
    // libcurl нормализует URL с SigV4, поэтому сегменты "." и ".." изменили бы ключ.
    return !key.empty() && key.size() <= kMaxObjectKeyBytes &&
           std::ranges::none_of(key | std::views::split('/'),
                                [](const auto &part)
                                {
                                    const std::string_view segment(part);
                                    return segment == "." || segment == "..";
                                });
}

using Headers = std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)>;

bool addHeader(Headers &headers, const std::string &line)
{
    auto *updated = curl_slist_append(headers.get(), line.c_str());
    if (updated == nullptr)
    {
        return false;
    }
    headers.release();
    headers.reset(updated);
    return true;
}
}  // namespace

bool validMinioBucketName(std::string_view bucket)
{
    return bucket.size() >= kMinBucketNameBytes && bucket.size() <= kMaxBucketNameBytes &&
           !bucket.starts_with('.') && !bucket.ends_with('.') && !bucket.starts_with('-') &&
           !bucket.ends_with('-') && !bucket.contains("..") &&
           bucket.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-.") ==
               std::string_view::npos;
}

Minio::Minio(MinioConfig config) : config_(std::move(config))
{
    static const auto curlInit = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (curlInit != CURLE_OK)
    {
        throw std::runtime_error("MinIO: не удалось инициализировать libcurl");
    }
    workers_.start();
}

drogon::Task<std::expected<void, MinioError>> Minio::put(std::string bucket, std::string key,
                                                         std::string contentType, std::string body)
{
    auto operation = Request{.method = Method::Put,
                             .bucket = std::move(bucket),
                             .key = std::move(key),
                             .maxBytes = kMaxWriteReplyBytes,
                             .contentType = std::move(contentType),
                             .body = std::move(body)};
    const auto result = co_await request(std::move(operation));
    co_return result.transform([](const MinioObject &) {});
}

drogon::Task<std::expected<MinioObject, MinioError>> Minio::get(std::string bucket, std::string key,
                                                                std::size_t maxBytes)
{
    return request({.method = Method::Get,
                    .bucket = std::move(bucket),
                    .key = std::move(key),
                    .maxBytes = maxBytes,
                    .contentType = {},
                    .body = {}});
}

drogon::Task<std::expected<void, MinioError>> Minio::erase(std::string bucket, std::string key)
{
    auto operation = Request{.method = Method::Delete,
                             .bucket = std::move(bucket),
                             .key = std::move(key),
                             .maxBytes = kMaxWriteReplyBytes,
                             .contentType = {},
                             .body = {}};
    const auto result = co_await request(std::move(operation));
    co_return result.transform([](const MinioObject &) {});
}

drogon::Task<std::expected<MinioObject, MinioError>> Minio::request(Request operation)
{
    for (std::size_t index = 0; index < busy_.size(); ++index)
    {
        if (busy_[index].test_and_set(std::memory_order_acquire))
        {
            continue;
        }
        const auto release = [](std::atomic_flag *slot) { slot->clear(std::memory_order_release); };
        const std::unique_ptr<std::atomic_flag, decltype(release)> slot(&busy_[index], release);
        auto *origin = trantor::EventLoop::getEventLoopOfCurrentThread();
        if (origin == nullptr)
        {
            // Фоновый вызов уже вне event loop. Лимит общий с запросами HTTP.
            co_return perform(operation);
        }
        std::expected<MinioObject, MinioError> result;
        // Callback работает с кадром корутины, которую queueInLoopCoro возобновляет после него.
        co_await drogon::queueInLoopCoro(
            workers_.getLoop(index), [&] { result = perform(operation); }, origin);
        co_return std::move(result);
    }
    co_return std::unexpected(MinioError::Unavailable);
}
