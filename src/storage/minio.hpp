#pragma once

#include "config.hpp"

#include <curl/curl.h>
#include <drogon/utils/coroutine.h>
#include <trantor/net/EventLoopThreadPool.h>

#include <chrono>
#include <cstddef>
#include <expected>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

bool validMinioBucketName(std::string_view bucket);

struct MinioObject
{
    std::string body;
    std::string contentType;
};

enum class MinioError
{
    NotFound,
    Busy,
    TooLarge,
    Unavailable
};

class Minio
{
  public:
    explicit Minio(MinioConfig config);

    // Владелец клиента держит его до завершения ожидаемой операции.
    drogon::Task<std::expected<void, MinioError>> put(std::string bucket, std::string key,
                                                      std::string contentType, std::string body);
    drogon::Task<std::expected<MinioObject, MinioError>> get(std::string bucket, std::string key,
                                                             std::size_t maxBytes);
    drogon::Task<std::expected<void, MinioError>> erase(std::string bucket, std::string key);

  private:
    enum class Method
    {
        Get,
        Put,
        Delete
    };

    struct Request
    {
        Method method;
        std::string bucket;
        std::string key;
        std::size_t maxBytes;
        std::string contentType;
        std::string body;
    };

    struct CurlCleanup
    {
        void operator()(CURL *curl) const noexcept;
    };
    using Connection = std::unique_ptr<CURL, CurlCleanup>;

    drogon::Task<std::expected<MinioObject, MinioError>> request(Request operation);
    std::expected<MinioObject, MinioError> perform(
        const Request &operation, const Connection &curl,
        std::chrono::steady_clock::time_point deadline) const;

    MinioConfig config_;
    std::vector<Connection> connections_;
    std::mutex pendingMutex_;
    std::vector<std::size_t> pending_;
    std::size_t uploadBytes_ = 0;
    trantor::EventLoopThreadPool workers_;
};
