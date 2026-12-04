# dejaview-backend

REST API мультимодального поиска, бизнес-логика, база данных, интеграция с TMDB.

## Зона ответственности

- API поиска по четырём модальностям и формирование выдачи
- Профили, оценки, отзывы, списки «Хочу посмотреть» и «Просмотрено»
- Интеграция с TMDB: метаданные и постеры фильма по `movie_id`
- PostgreSQL: каталог фильмов и пользовательские данные
- Реализация контракта из `dejaview-docs/api/openapi.yaml`

## Стек

- C++23, GCC 14, CMake + Ninja
- [Drogon](https://github.com/drogonframework/drogon) 1.9.13: HTTP-сервер, JSON, клиент PostgreSQL
- Conan 2: зависимости C++, точные версии в `conan.lock`
- libmagic (определение формата файлов) - системная, из apt, а не из Conan: база правил - файл системы, на всех стадиях Docker одна и та же Ubuntu
- PostgreSQL 16, миграции [dbmate](https://github.com/amacneil/dbmate)
- GoogleTest, gcovr (покрытие - Clang 20), clang-format 20
- Сборка и запуск в Docker: компилятор на компьютере не нужен

## Быстрый старт

Нужны Docker и Git. Репозитории кладём рядом: так compose из `dejaview-infra` находит миграции.

```sh
git clone git@github.com:dejaview-nsu/dejaview-backend.git
git clone git@github.com:dejaview-nsu/dejaview-infra.git

# PostgreSQL и миграции
cd dejaview-infra
docker compose --profile infra --profile app up -d postgres db-migrate

# backend
cd ../dejaview-backend
cp .env.example .env
docker compose up --build
```

`docker compose up --build` собирает образ (стадии описаны в `Dockerfile`), прогоняет модульные
тесты (упавший тест останавливает сборку), применяет новые [миграции](docs/database.md) и
запускает сервер. Остановить - `Ctrl+C`; в фоне -
добавить `-d`, остановить - `docker compose down`. Первая сборка ~10 минут (Conan собирает Drogon и ICU),
дальше - секунды.

Проверка: `curl localhost:8081/health` → `{"database":"ok","status":"ok"}`, код 200.
503 - запущенный сервер потерял БД, ответ не дольше 2 с. Если БД недоступна при старте, контейнер
ждёт её до 1 минуты и завершается, не запустив сервер.

Если что-то не так - [частые проблемы](docs/devcontainer.md#частые-проблемы).

## Конфигурация

Только переменные окружения. Локально - файл `.env`: в git и в Docker-образ он не попадает.

| Переменная | Обязательная | По умолчанию | Назначение |
|---|---|---|---|
| `PORT` | нет | `8081` | порт HTTP-сервера |
| `POSTGRES_URL` | да | - | `postgres://user:password@host:5432/db?sslmode=disable`; `sslmode` обязателен: по этому адресу применяются и миграции |
| `APP_URL` | да | - | адрес frontend для ссылок в письмах, например `https://dejaview.ru` |
| `SMARTCAPTCHA_SERVER_KEY` | в продакшене | - | серверный ключ Yandex SmartCaptcha; не задан - CAPTCHA при входе отключена |
| `SMTP_URL` | да | - | почтовый сервер: `smtps://smtp.example.ru:465` (TLS), локально `smtp://host.docker.internal:1025` (Mailpit) |
| `SMTP_FROM` | да | - | адрес отправителя писем: `noreply@dejaview.ru` |
| `SMTP_USER`, `SMTP_PASSWORD` | нет | - | учётные данные SMTP; не заданы - без авторизации |
| `EMAIL_LINK_SHORTENER` | нет | - | сокращатель ссылок в письмах, `https://clck.ru/--`; временный обход антиспама с принятым риском утечки токенов, см. [docs/email.md](docs/email.md#короткие-ссылки-временно-18974); не задан - ссылки полные |
| `ML_URL` | нет | `http://ml:8000` | адрес ML-сервиса поиска по изображению, видео, аудио и тексту |
| `ML_MAX_CONCURRENT` | нет | `4` | сколько обращений к ML одновременно на экземпляр (>= 1); сверх лимита - 503 SERVER_BUSY |
| `ML_IMAGE_TIMEOUT_MS`, `ML_VIDEO_TIMEOUT_MS`, `ML_AUDIO_TIMEOUT_MS`, `ML_TEXT_TIMEOUT_MS` | нет | `9000`, `14000`, `14000`, `4000` | общий срок вызова ML для изображения, видео, аудио и текста, включая проверку `/health`; соединение - не дольше 1 с |
| `ML_FAILURES_TO_OPEN`, `ML_OPEN_FOR_MS` | нет | `5`, `30000` | сколько сбоев ML подряд отключают вызовы и на сколько (backend-ml.md, разд. 5) |
| `TMDB_ACCESS_TOKEN` | в продакшене | - | Read Access Token TMDB API (themoviedb.org → Settings → API); не задан - карточка фильма, которого нет в `movies`, отвечает 503 |
| `MEDIA_BASE_URL` | для зеркала | `https://image.tmdb.org/t/p` | публичный HTTP(S)-адрес изображений при пустом `MINIO_CATALOG_BUCKET`. Бэкенд добавляет `/w500` для постеров и `/w185` для фото актёров |
| `MINIO_ENDPOINT`, `MINIO_ROOT_USER`, `MINIO_ROOT_PASSWORD` | для изображений в MinIO | - | внутренний адрес MinIO и учётные данные, задаются вместе. В сети Compose адрес `minio:9000`. Для TLS укажите схему `https://` |
| `MINIO_PROFILE_BUCKET` | нет | `profile-photos` | имя приватного бакета фото профиля, который создаёт `minio-init` в `dejaview-infra` |
| `MINIO_CATALOG_BUCKET` | для отдачи каталога из MinIO | - | отдельный приватный бакет постеров и фото актёров. Если задан, ссылки каталога ведут на `API_URL/api/v1/media`. Если пуст, используется `MEDIA_BASE_URL` |
| `MINIO_PROFILE_WORKERS`, `MINIO_CATALOG_WORKERS` | нет | `24`, `24` | число одновременных операций в каждом пуле на экземпляр backend, от 1 до 128. Число удерживаемых ответов ограничено размером соответствующего пула |
| `PROFILE_PHOTO_DECODE_WORKERS` | нет | `2` | число параллельных проверок JPG и PNG при загрузке аватаров, от 1 до 16 |
| `API_URL` | нет | `APP_URL` | публичный адрес backend для ссылок на фото профиля и redirect_uri OIDC `{API_URL}/api/v1/auth/oidc/<провайдер>/callback` |
| `OIDC_YANDEX_CLIENT_ID`, `OIDC_YANDEX_CLIENT_SECRET` | нет | - | приложение на oauth.yandex.ru; не заданы - вход через Яндекс выключен |
| `OIDC_GOOGLE_CLIENT_ID`, `OIDC_GOOGLE_CLIENT_SECRET` | нет | - | клиент Web application в console.cloud.google.com; не заданы - вход через Google выключен |
| `OIDC_VK_CLIENT_ID` | нет | - | ID приложения в кабинете VK ID; не задан - вход через VK выключен |

При некорректном значении сервер не стартует: пишет причину в лог (без пароля), код выхода 1.

## Документация

- [Разработка в Dev Container](docs/devcontainer.md): сборка, отладка, тесты, частые проблемы
- [База данных и миграции](docs/database.md): новая миграция, сброс БД
- [Код и тесты](docs/code.md): структура `src/`, правила для кода и тестов
- [Авторизация](docs/auth.md): защита эндпоинта сессией, сессия для локальной проверки,
  устройство регистрации, входа, восстановления пароля, писем и OIDC
- [Вход через Яндекс, Google и VK ID](docs/oidc.md): регистрация приложений, проверка, частые ошибки
- [Frontend](docs/frontend.md): подключение SPA к API, локальный запуск, проверка экранов
- [Письма](docs/email.md): Mailpit, настоящая отправка, HTML-шаблон, продакшен
- [Развёртывание](docs/deployment.md): чек-лист переменных, nginx, провайдеров

## Ссылки

- Задачи и требования: https://ai.nsu.ru/projects/dejaview
- Архитектура, контракты, соглашения: https://github.com/dejaview-nsu/dejaview-docs
- Организация: https://github.com/dejaview-nsu

## Как работаем

- Ветка от `main`: `feat/<номер задачи>-<кратко>`, нейминг в `conventions.md`
- Изменения через Pull Request с ревью, прямой push в `main` закрыт
- Ревьюер назначается автоматически по CODEOWNERS
- Время трекается в Redmine, в задачу, а не в требование
