#include "storage/minio.hpp"

#include "auth/crypto.hpp"

#include <trantor/utils/Logger.h>

#include <algorithm>
#include <chrono>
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
constexpr std::size_t kRequestsPerWorker = 2;
constexpr std::size_t kMaxPendingUploadBytes = 120 * 1024 * 1024;
using Clock = std::chrono::steady_clock;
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
    bool tooLarge = false;
};

std::size_t receive(char *data, std::size_t size, std::size_t count, void *userdata)
{
    auto &download = *static_cast<Download *>(userdata);
    const std::size_t length = size * count;  // CURLOPT_WRITEFUNCTION передаёт size = 1
    if (length > download.maxBytes - download.bytes.size())
    {
        download.tooLarge = true;
        return CURL_WRITEFUNC_ERROR;
    }
    try
    {
        const auto required = download.bytes.size() + length;
        const auto capacity = download.bytes.capacity();
        if (required > capacity)
        {
            const auto grown = capacity + std::min(capacity, download.maxBytes - capacity);
            // Дальше удвоение буфера могло бы выйти за лимит объекта.
            download.bytes.reserve(grown > download.maxBytes / 2 || required > download.maxBytes / 2
                                       ? download.maxBytes
                                       : std::max(grown, required));
        }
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

MinioConfig prepareMinioConfig(MinioConfig config)
{
    if (config.workers == 0)
    {
        throw std::invalid_argument("MinIO: требуется хотя бы один рабочий поток");
    }
    static const auto curlInit = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (curlInit != CURLE_OK)
    {
        throw std::runtime_error("MinIO: не удалось инициализировать libcurl");
    }
    return config;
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

Minio::Minio(MinioConfig config)
    : config_(prepareMinioConfig(std::move(config))),
      connections_(config_.workers),
      pending_(config_.workers),
      workers_(config_.workers, "minio")
{
    for (auto &connection : connections_)
    {
        connection.reset(curl_easy_init());
        if (!connection)
        {
            throw std::runtime_error("MinIO: не удалось создать клиент libcurl");
        }
    }
    workers_.start();
}

void Minio::CurlCleanup::operator()(CURL *curl) const noexcept { curl_easy_cleanup(curl); }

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
    const auto deadline = Clock::now() + std::chrono::milliseconds(kRequestTimeoutMs);
    const auto bytes = operation.body.size();
    const auto selectWorker = [this, bytes]() -> std::expected<std::size_t, MinioError>
    {
        const std::scoped_lock lock(pendingMutex_);
        const auto worker = std::ranges::min_element(pending_);
        if (*worker == kRequestsPerWorker || bytes > kMaxPendingUploadBytes - uploadBytes_)
        {
            return std::unexpected(MinioError::Busy);
        }
        ++*worker;
        uploadBytes_ += bytes;
        return static_cast<std::size_t>(worker - pending_.begin());
    };
    const auto worker = selectWorker();
    if (!worker)
    {
        co_return std::unexpected(worker.error());
    }
    const auto release = [index = *worker, bytes](Minio *client)
    {
        const std::scoped_lock lock(client->pendingMutex_);
        --client->pending_[index];
        client->uploadBytes_ -= bytes;
    };
    std::unique_ptr<Minio, decltype(release)> slot(this, release);
    std::expected<MinioObject, MinioError> result;
    // Callback работает с кадром корутины, которую queueInLoopCoro возобновляет после него.
    co_await drogon::queueInLoopCoro(
        workers_.getLoop(*worker),
        [&]
        {
            const auto timeLeft =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
            if (timeLeft <= std::chrono::milliseconds::zero())
            {
                result = std::unexpected(MinioError::Busy);
            }
            else
            {
                try
                {
                    result = perform(operation, connections_[*worker], deadline);
                }
                catch (const std::exception &)
                {
                    LOG_ERROR << "MinIO: исключение при обработке запроса";
                    result = std::unexpected(MinioError::Unavailable);
                }
            }
            std::string{}.swap(operation.body);
            slot.reset();
        },
        trantor::EventLoop::getEventLoopOfCurrentThread());
    co_return std::move(result);
}

std::expected<MinioObject, MinioError> Minio::perform(const Request &operation,
                                                      const Connection &curl,
                                                      Clock::time_point deadline) const
{
    if (!validMinioBucketName(operation.bucket) || !validObjectKey(operation.key) ||
        operation.contentType.find_first_of("\r\n") != std::string::npos)
    {
        return std::unexpected(MinioError::Unavailable);
    }

    Download download{.maxBytes = operation.maxBytes, .bytes = {}};
    Headers headers(nullptr, curl_slist_free_all);
    const auto url = objectUrl(config_, operation.bucket, operation.key);
    // Убираем указатели на тело и заголовки до их уничтожения, сохраняя кеш соединений.
    const std::unique_ptr<CURL, decltype(&curl_easy_reset)> reset(curl.get(), curl_easy_reset);
    if (url.empty() || curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str()) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_MAXCONNECTS, 1L) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_PROTOCOLS_STR, "http,https") != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_NOPROXY, "*") != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_USERNAME, config_.accessKey.c_str()) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_PASSWORD, config_.secretKey.c_str()) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_AWS_SIGV4, "aws:amz:us-east-1:s3") != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT_MS, kConnectTimeoutMs) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_FAILONERROR, 1L) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, receive) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &download) != CURLE_OK)
    {
        LOG_ERROR << "MinIO: не удалось настроить запрос";
        return std::unexpected(MinioError::Unavailable);
    }

    if (operation.method == Method::Put &&
        (!addHeader(headers, "Content-Type: " + operation.contentType) ||
         !addHeader(headers, "x-amz-content-sha256: " + tokenHash(operation.body)) ||
         curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, headers.get()) != CURLE_OK ||
         curl_easy_setopt(curl.get(), CURLOPT_CUSTOMREQUEST, "PUT") != CURLE_OK ||
         curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDSIZE_LARGE,
                          static_cast<curl_off_t>(operation.body.size())) != CURLE_OK ||
         curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, operation.body.data()) != CURLE_OK))
    {
        LOG_ERROR << "MinIO: не удалось настроить PUT";
        return std::unexpected(MinioError::Unavailable);
    }
    if (operation.method == Method::Delete &&
        curl_easy_setopt(curl.get(), CURLOPT_CUSTOMREQUEST, "DELETE") != CURLE_OK)
    {
        LOG_ERROR << "MinIO: не удалось настроить DELETE";
        return std::unexpected(MinioError::Unavailable);
    }

    const auto timeLeft =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
    if (timeLeft <= std::chrono::milliseconds::zero())
    {
        return std::unexpected(MinioError::Busy);
    }
    if (curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT_MS, static_cast<long>(timeLeft.count())) !=
        CURLE_OK)
    {
        LOG_ERROR << "MinIO: не удалось настроить таймаут запроса";
        return std::unexpected(MinioError::Unavailable);
    }
    const auto code = curl_easy_perform(curl.get());
    if (download.tooLarge)
    {
        return std::unexpected(MinioError::TooLarge);
    }
    long status = 0;
    curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status);
    if (operation.method == Method::Get && code == CURLE_HTTP_RETURNED_ERROR &&
        status == kNotFoundStatus)
    {
        return std::unexpected(MinioError::NotFound);
    }
    if (code != CURLE_OK || status < kFirstSuccessStatus || status >= kFirstRedirectStatus)
    {
        LOG_WARN << "MinIO: HTTP " << status << ", libcurl " << curl_easy_strerror(code);
        return std::unexpected(MinioError::Unavailable);
    }

    char *mime = nullptr;
    curl_easy_getinfo(curl.get(), CURLINFO_CONTENT_TYPE, &mime);
    return MinioObject{.body = std::move(download.bytes),
                       .contentType = mime == nullptr ? "" : mime};
}
