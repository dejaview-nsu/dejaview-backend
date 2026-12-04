#pragma once

#include <drogon/HttpResponse.h>
#include <drogon/utils/coroutine.h>

#include <memory>

class ImageRequests
{
  public:
    ImageRequests();
    [[nodiscard]] std::shared_ptr<void> tryAcquire() const;
    [[nodiscard]] bool stopWhenIdle() const;

  private:
    struct State;
    std::shared_ptr<State> state_;
};

drogon::Task<drogon::HttpResponsePtr> finishImageRequest(
    ImageRequests requests, drogon::Task<drogon::HttpResponsePtr> handler);
