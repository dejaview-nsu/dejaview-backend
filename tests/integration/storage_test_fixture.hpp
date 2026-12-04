#pragma once

#include <drogon/HttpTypes.h>

#include <string>

void fakeImageReply(const std::string &path, drogon::HttpStatusCode status,
                    const std::string &bytes, drogon::ContentType mime);
