#include "storage/image_response.hpp"

#include "error_response.hpp"

#include <algorithm>
#include <cstring>
#include <utility>

ImageBudget::ImageBudget(std::size_t limit)
    : remaining_(std::make_shared<std::atomic_size_t>(limit))
{
}

std::shared_ptr<void> ImageBudget::tryAcquire() const
{
    auto available = remaining_->load(std::memory_order_relaxed);
    while (available != 0)
    {
        if (remaining_->compare_exchange_weak(available, available - 1, std::memory_order_relaxed))
        {
            return std::shared_ptr<void>(remaining_.get(), [remaining = remaining_](void *)
                                         { remaining->fetch_add(1, std::memory_order_relaxed); });
        }
    }
    return {};
}

drogon::HttpResponsePtr imageResponse(std::string bytes, drogon::ContentType mime,
                                      std::shared_ptr<void> permit)
{
    struct Body
    {
        std::shared_ptr<void> permit;
        std::string bytes;
    };
    const auto length = bytes.size();
    auto body = std::make_shared<Body>(Body{std::move(permit), std::move(bytes)});
    // Drogon копирует callback при передаче в сокет. Тело остаётся в единственном экземпляре.
    auto response = drogon::HttpResponse::newStreamResponse(
        [body = std::move(body), offset = std::size_t{}](char *buffer, std::size_t capacity) mutable
        {
            if (buffer == nullptr)
            {
                body.reset();
            }
            if (!body)
            {
                return std::size_t{};
            }
            const auto length = std::min(capacity, body->bytes.size() - offset);
            std::memcpy(buffer, body->bytes.data() + offset, length);
            offset += length;
            return length;
        },
        {}, mime);
    response->addHeader("content-length", std::to_string(length));
    response->addHeader("x-content-type-options", "nosniff");
    return response;
}

drogon::HttpResponsePtr imageBusy()
{
    auto response = errorResponse(drogon::k503ServiceUnavailable, "SERVER_BUSY",
                                  "Сервер занят. Попробуйте позже.");
    response->addHeader("cache-control", "no-store");
    return response;
}
