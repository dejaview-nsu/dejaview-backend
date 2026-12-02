#pragma once

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/orm/DbClient.h>
#include <drogon/utils/coroutine.h>

#include <memory>
#include <string>
#include <string_view>

class Minio;

inline constexpr std::string_view kProfilePhotoPath = "/api/v1/users/me/avatar";

struct ProfilePhotoSettings
{
    std::shared_ptr<Minio> storage;
    std::string bucket;
    std::string apiUrl;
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

void processProfilePhotoCleanup(const drogon::orm::DbClientPtr &db, Minio &storage);
