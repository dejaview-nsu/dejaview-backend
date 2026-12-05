#pragma once

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/orm/DbClient.h>
#include <drogon/utils/coroutine.h>

#include <string>

drogon::Task<drogon::HttpResponsePtr> deleteUserProfileHandler(drogon::orm::DbClientPtr db,
                                                               drogon::HttpRequestPtr req,
                                                               std::string photoBucket);

drogon::Task<drogon::HttpResponsePtr> userProfileHandler(drogon::orm::DbClientPtr db,
                                                         drogon::HttpRequestPtr req,
                                                         std::string apiUrl = {});

drogon::Task<drogon::HttpResponsePtr> changeUsernameHandler(drogon::orm::DbClientPtr db,
                                                            drogon::HttpRequestPtr req);
