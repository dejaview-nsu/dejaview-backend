#include "storage/image_requests.hpp"

#include "storage/image_response.hpp"

#include <cstddef>
#include <exception>
#include <mutex>

struct ImageRequests::State
{
    std::mutex mutex;
    std::size_t active = 0;
    bool closed = false;
};

ImageRequests::ImageRequests() : state_(std::make_shared<State>()) {}

std::shared_ptr<void> ImageRequests::tryAcquire() const
{
    {
        const std::scoped_lock lock(state_->mutex);
        if (state_->closed)
        {
            return {};
        }
        ++state_->active;
    }
    return std::shared_ptr<void>(state_.get(),
                                 [state = state_](void *)
                                 {
                                     const std::scoped_lock lock(state->mutex);
                                     --state->active;
                                 });
}

bool ImageRequests::stopWhenIdle() const
{
    const std::scoped_lock lock(state_->mutex);
    state_->closed = true;
    return state_->active == 0;
}

drogon::Task<drogon::HttpResponsePtr> finishImageRequest(
    ImageRequests requests, drogon::Task<drogon::HttpResponsePtr> handler)
{
    const auto permit = requests.tryAcquire();
    if (!permit)
    {
        co_return imageBusy();
    }
    auto *origin = trantor::EventLoop::getEventLoopOfCurrentThread();
    drogon::HttpResponsePtr response;
    std::exception_ptr failure;
    try
    {
        response = co_await handler;
    }
    catch (...)
    {
        failure = std::current_exception();
    }
    // После ожидания SQL корутина может продолжиться в потоке БД. HTTP-ответ отправляет его loop.
    if (origin != nullptr && !origin->isInLoopThread())
    {
        co_await drogon::switchThreadCoro(origin);
    }
    if (failure)
    {
        std::rethrow_exception(failure);
    }
    co_return response;
}
