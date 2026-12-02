#pragma once

#include "config.hpp"

#include <drogon/orm/DbClient.h>

#include <memory>
#include <thread>

class Minio;

// Фоновые задачи backend в отдельном потоке: раз в 5 с - почтовая очередь и очистка фото,
// раз в час - удаление устаревших записей (сессии, ссылки, журнал старше 30 дней).
// Каждый экземпляр backend запускает свой поток, задачи от этого не дублируются.
// Поток останавливается и дожидается конца текущей задачи, когда разрушается возвращённый
// объект - в конце main.
std::jthread startBackgroundJobs(drogon::orm::DbClientPtr db, SmtpConfig smtp,
                                 std::shared_ptr<Minio> storage = {});

// Удаляет устаревшее: истёкшие сессии и oidc_pending, ссылки из писем через 7 дней после
// истечения, журнал безопасности старше 30 дней, неотправленные письма старше суток.
void deleteExpired(const drogon::orm::DbClientPtr &db);
