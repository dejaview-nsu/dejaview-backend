#pragma once

#include "profile_photo_validation.hpp"
#include "storage/image_response.hpp"

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/orm/DbClient.h>
#include <drogon/utils/coroutine.h>

#include <memory>
#include <string>
#include <string_view>

class Minio;
class ImageRequests;

namespace drogon
{
class HttpAppFramework;
}

inline constexpr std::string_view kProfilePhotoPath = "/api/v1/users/me/avatar";
inline constexpr std::size_t kProfilePhotoConcurrency = 24;

struct ProfilePhotoSettings
{
    std::shared_ptr<Minio> storage;
    std::string bucket;
    std::string apiUrl;
    ImageBudget downloadBudget{kProfilePhotoConcurrency};
    ImageBudget uploadBudget{kProfilePhotoConcurrency};
    std::shared_ptr<ProfilePhotoDecoder> decoder = std::make_shared<ProfilePhotoDecoder>();
};

std::string profilePhotoUrl(std::string_view apiUrl, std::string_view key);
drogon::HttpResponsePtr profilePhotoTooLarge();

drogon::Task<drogon::HttpResponsePtr> putProfilePhotoHandler(drogon::orm::DbClientPtr db,
                                                             drogon::HttpRequestPtr req,
                                                             ProfilePhotoSettings settings);
drogon::Task<drogon::HttpResponsePtr> getProfilePhotoHandler(drogon::orm::DbClientPtr db,
                                                             drogon::HttpRequestPtr req,
                                                             ProfilePhotoSettings settings);
drogon::Task<drogon::HttpResponsePtr> deleteProfilePhotoHandler(drogon::orm::DbClientPtr db,
                                                                drogon::HttpRequestPtr req,
                                                                ProfilePhotoSettings settings);

void registerProfilePhotoRoutes(drogon::HttpAppFramework &framework, drogon::orm::DbClientPtr db,
                                ProfilePhotoSettings settings, ImageRequests requests);

void processProfilePhotoCleanup(const drogon::orm::DbClientPtr &db, Minio &storage);
