#include "storage/image_response.hpp"
#include "storage/image_requests.hpp"

#include <gtest/gtest.h>
#include <trantor/net/EventLoopThread.h>

#include <array>
#include <string>
#include <utility>

TEST(ImageResponseTest, HoldsAdmissionUntilLastConsumerDisposesOfBody)
{
    const ImageBudget budget(1);
    auto permit = budget.tryAcquire();
    ASSERT_TRUE(permit);
    auto response = imageResponse("abcd", drogon::CT_IMAGE_PNG, std::move(permit));
    auto pull = response->streamCallback();
    ASSERT_TRUE(pull);
    EXPECT_EQ(response->statusCode(), drogon::k200OK);
    EXPECT_EQ(response->getHeader("content-length"), "4");
    EXPECT_EQ(response->getHeader("x-content-type-options"), "nosniff");
    response.reset();
    EXPECT_FALSE(budget.tryAcquire());
    std::array<char, 2> bytes{};
    EXPECT_EQ(pull(bytes.data(), bytes.size()), 2U);
    EXPECT_EQ(std::string(bytes.data(), bytes.size()), "ab");
    EXPECT_EQ(pull(bytes.data(), bytes.size()), 2U);
    EXPECT_EQ(std::string(bytes.data(), bytes.size()), "cd");
    EXPECT_EQ(pull(bytes.data(), bytes.size()), 0U);
    EXPECT_FALSE(budget.tryAcquire());
    pull(nullptr, 0);
    EXPECT_TRUE(budget.tryAcquire());
}

TEST(ImageResponseTest, ReleasesAdmissionIfTheResponseIsDiscardedBeforeSending)
{
    const ImageBudget budget(1);
    auto response = imageResponse("abc", drogon::CT_IMAGE_PNG, budget.tryAcquire());
    EXPECT_FALSE(budget.tryAcquire());
    response.reset();
    EXPECT_TRUE(budget.tryAcquire());
}

TEST(ImageRequestsTest, StopsAdmittingAndWaitsForOutstandingLease)
{
    const ImageRequests requests;
    auto active = requests.tryAcquire();
    ASSERT_TRUE(active);
    EXPECT_FALSE(requests.stopWhenIdle());
    EXPECT_FALSE(requests.tryAcquire());
    active.reset();
    EXPECT_TRUE(requests.stopWhenIdle());
}

namespace
{
drogon::Task<drogon::HttpResponsePtr> finishOnWorker(trantor::EventLoop *worker)
{
    co_await drogon::switchThreadCoro(worker);
    co_return drogon::HttpResponse::newHttpResponse();
}

drogon::Task<bool> returnsToHttpLoop(trantor::EventLoop *http, trantor::EventLoop *worker)
{
    co_await drogon::switchThreadCoro(http);
    const auto result = co_await finishImageRequest(ImageRequests{}, finishOnWorker(worker));
    co_return result && http->isInLoopThread();
}
}  // namespace

TEST(ImageRequestsTest, ReturnsToHttpLoopAfterWorkerFinishes)
{
    trantor::EventLoopThread http;
    trantor::EventLoopThread worker;
    http.run();
    worker.run();
    EXPECT_TRUE(drogon::sync_wait(returnsToHttpLoop(http.getLoop(), worker.getLoop())));
}
