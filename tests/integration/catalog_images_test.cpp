#include "integration/db_test.hpp"
#include "integration/image_test_support.hpp"
#include "integration/storage_test_fixture.hpp"
#include "movies/media.hpp"
#include "storage/minio.hpp"

#include <drogon/HttpClient.h>

#include <memory>
#include <string>

using namespace drogon;

namespace
{
class CatalogImageTest : public DbTest
{
  protected:
    std::shared_ptr<Minio> fakeStorage()
    {
        return std::make_shared<Minio>(MinioConfig{fakeUrl, "test-access", "test-secret"});
    }
};
}  // namespace

TEST_F(CatalogImageTest, CatalogReadsPosterAndActorImageWithExactMimeAndBytes)
{
    const MovieImageSettings catalog{fakeStorage(), "catalog-images"};
    for (const auto *size : {"w500", "w185"})
    {
        const auto key = std::string("/catalog-images/") + size + "/example.jpg";
        fakeImageReply(key, k200OK, "image bytes", CT_IMAGE_JPG);
        auto response = run(movieImageHandler(catalog, size, "example.jpg"));
        ASSERT_EQ(response->statusCode(), k200OK);
        EXPECT_EQ(response->contentType(), CT_IMAGE_JPG);
        EXPECT_EQ(response->getHeader("cache-control"), "public, max-age=3600");
        EXPECT_EQ(readImage(response), "image bytes");
        ASSERT_TRUE(fakeReceived(key));
        EXPECT_FALSE(fakeReceived(key)->getHeader("authorization").empty());
    }
}

TEST_F(CatalogImageTest, CatalogRejectsUnsupportedPathsBeforeStorage)
{
    const MovieImageSettings catalog{fakeStorage(), "catalog-images"};
    fakeReply("/catalog-images/w500/private.svg", k200OK, "content");
    fakeReply("/catalog-images/original/valid.jpg", k200OK, "content");
    EXPECT_EQ(run(movieImageHandler(catalog, "original", "valid.jpg"))->statusCode(), k404NotFound);
    for (const auto *name : {"", "../valid.jpg", "%2Fvalid.jpg", "private.svg", "bad?url.jpg"})
    {
        EXPECT_EQ(run(movieImageHandler(catalog, "w500", name))->statusCode(), k404NotFound);
    }
    EXPECT_FALSE(fakeReceived("/catalog-images/w500/private.svg"));
    EXPECT_FALSE(fakeReceived("/catalog-images/original/valid.jpg"));
}

TEST_F(CatalogImageTest, CatalogReportsStorageErrorsAndRejectsMimeMismatch)
{
    const MovieImageSettings catalog{fakeStorage(), "catalog-images"};
    fakeImageReply("/catalog-images/w500/wrong.jpg", k200OK, "content", CT_IMAGE_PNG);
    fakeReply("/catalog-images/w500/unavailable.jpg", k503ServiceUnavailable, "{}");
    EXPECT_EQ(run(movieImageHandler(catalog, "w500", "missing.jpg"))->statusCode(), k404NotFound);
    EXPECT_EQ(run(movieImageHandler(catalog, "w500", "wrong.jpg"))->statusCode(), k502BadGateway);
    EXPECT_EQ(run(movieImageHandler(catalog, "w500", "unavailable.jpg"))->statusCode(),
              k503ServiceUnavailable);
}

TEST_F(CatalogImageTest, BusyUntilInFlightResponseIsDisposed)
{
    const MovieImageSettings catalog{fakeStorage(), "catalog-images", ImageBudget(1)};
    fakeImageReply("/catalog-images/w500/example.jpg", k200OK, "bytes", CT_IMAGE_JPG);
    auto first = run(movieImageHandler(catalog, "w500", "example.jpg"));
    ASSERT_EQ(first->statusCode(), k200OK);
    const auto busy = run(movieImageHandler(catalog, "w500", "example.jpg"));
    EXPECT_EQ(busy->statusCode(), k503ServiceUnavailable);
    EXPECT_EQ(busy->getHeader("cache-control"), "no-store");
    first.reset();
    EXPECT_EQ(run(movieImageHandler(catalog, "w500", "example.jpg"))->statusCode(), k200OK);
}

TEST_F(CatalogImageTest, CatalogDiscardsObjectsAboveImageSizeLimit)
{
    const MovieImageSettings catalog{fakeStorage(), "catalog-images"};
    constexpr std::size_t limit = 2 * 1024 * 1024;
    fakeImageReply("/catalog-images/w500/large.jpg", k200OK, std::string(limit, 'x'), CT_IMAGE_JPG);
    const auto atLimit = run(movieImageHandler(catalog, "w500", "large.jpg"));
    ASSERT_EQ(atLimit->statusCode(), k200OK);
    EXPECT_EQ(atLimit->getHeader("content-length"), std::to_string(limit));
    fakeImageReply("/catalog-images/w500/large.jpg", k200OK, std::string(limit + 1, 'x'),
                   CT_IMAGE_JPG);
    const auto response = run(movieImageHandler(catalog, "w500", "large.jpg"));
    EXPECT_EQ(response->statusCode(), k502BadGateway);
    EXPECT_EQ(response->getHeader("cache-control"), "no-store");
    EXPECT_FALSE(response->streamCallback());
}

TEST_F(CatalogImageTest, HttpRouteDoesNotResolveStaleSessions)
{
    const auto client = HttpClient::newHttpClient(fakeUrl);
    for (const auto &[url, key] :
         {std::pair{"/api/v1/media/w500/poster.jpg", "/catalog-images/w500/poster.jpg"},
          {"/API/V1/MEDIA/w185/actor.jpg", "/catalog-images/w185/actor.jpg"}})
    {
        SCOPED_TRACE(url);
        const std::string bytes = "wire-image-bytes";
        fakeImageReply(key, k200OK, bytes, CT_IMAGE_JPG);
        const auto req = request(Get, url);
        req->addHeader("cookie", "dv_session=stale-test-value");
        const auto [result, response] = client->sendRequest(req, 5);
        ASSERT_EQ(result, ReqResult::Ok);
        ASSERT_TRUE(response);
        ASSERT_EQ(response->statusCode(), k200OK);
        EXPECT_EQ(response->contentType(), CT_IMAGE_JPG);
        EXPECT_EQ(response->getHeader("x-content-type-options"), "nosniff");
        EXPECT_EQ(response->getHeader("content-length"), std::to_string(bytes.size()));
        EXPECT_TRUE(response->getHeader("location").empty());
        EXPECT_TRUE(response->getCookies().empty());
        EXPECT_EQ(response->body(), bytes);
        const auto upstream = fakeReceived(key);
        ASSERT_TRUE(upstream);
        EXPECT_TRUE(upstream->getHeader("authorization").starts_with("AWS4"));
    }
}
