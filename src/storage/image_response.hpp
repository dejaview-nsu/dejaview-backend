#pragma once

#include <drogon/HttpResponse.h>

#include <atomic>
#include <cstddef>
#include <memory>
#include <string>

class ImageBudget
{
  public:
    explicit ImageBudget(std::size_t limit);
    [[nodiscard]] std::shared_ptr<void> tryAcquire() const;

  private:
    std::shared_ptr<std::atomic_size_t> remaining_;
};

drogon::HttpResponsePtr imageResponse(std::string bytes, drogon::ContentType mime,
                                      std::shared_ptr<void> permit);
drogon::HttpResponsePtr imageBusy();
