#include "profile_photo.hpp"

#include "auth/session.hpp"
#include "integration/db_test.hpp"
#include "profile.hpp"
#include "profile_photo_samples.hpp"
#include "storage/minio.hpp"

#include <cstdint>
#include <cstdlib>
#include <future>
#include <latch>
#include <map>
#include <memory>
#include <string>
#include <string_view>

using namespace drogon;

namespace
{
const std::string kPath = "/api/v1/users/me/avatar";
const std::string kApiUrl = "https://api.example.test";
constexpr std::string_view kBoundary = "----dv-profile-boundary";

class ProfilePhotoTest : public DbTest
{
  protected:
    void SetUp() override
    {
        DbTest::SetUp();
        if (IsSkipped())
        {
            return;
        }
        db->execSqlSync("TRUNCATE profile_photo_cleanup");
        settings.bucket = "profile-photos";
        settings.apiUrl = kApiUrl;
    }

    std::map<std::string, std::string> signIn(const std::string &name)
    {
        const auto id = createUser(name, name + "@example.test");
        const auto session = run(createSession(db, request(Post, "/"), id));
        return {{"dv_session", session.token}};
    }

    static std::string filePart(std::string_view bytes, std::string_view field = "file")
    {
        std::string part = "--" + std::string(kBoundary);
        part += "\r\nContent-Disposition: form-data; name=\"";
        part += field;
        part += "\"; filename=\"upload.dat\"\r\nContent-Type: application/octet-stream\r\n\r\n";
        part += bytes;
        part += "\r\n";
        return part;
    }

    HttpResponsePtr put(std::string multipart, const std::map<std::string, std::string> &cookies)
    {
        auto req = request(Put, kPath, {}, cookies);
        req->addHeader("Content-Type", "multipart/form-data; boundary=" + std::string(kBoundary));
        req->setBody(multipart + "--" + std::string(kBoundary) + "--\r\n");
        return run(putProfilePhotoHandler(db, req, settings));
    }

    HttpResponsePtr get(const std::map<std::string, std::string> &cookies)
    {
        return run(getProfilePhotoHandler(db, request(Get, kPath, {}, cookies), settings));
    }

    HttpResponsePtr remove(const std::map<std::string, std::string> &cookies)
    {
        return run(deleteProfilePhotoHandler(db, request(Delete, kPath, {}, cookies), settings));
    }

    HttpResponsePtr profile(const std::map<std::string, std::string> &cookies)
    {
        return run(userProfileHandler(db, request(Get, "/api/v1/users/me", {}, cookies), kApiUrl));
    }

    HttpResponsePtr session(const std::map<std::string, std::string> &cookies)
    {
        return run(
            getSessionHandler(db, request(Get, "/api/v1/auth/session", {}, cookies), kApiUrl));
    }
    ProfilePhotoSettings settings;
};
}  // namespace
