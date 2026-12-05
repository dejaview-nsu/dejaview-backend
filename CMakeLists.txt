cmake_minimum_required(VERSION 3.28)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
project(dejaview-backend LANGUAGES CXX)

# compile_commands.json: по нему clangd узнаёт флаги компиляции и пути к заголовкам
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

find_package(Drogon CONFIG REQUIRED)
find_package(GTest CONFIG REQUIRED)
find_package(PostgreSQL CONFIG REQUIRED)
find_package(libsodium CONFIG REQUIRED)
find_package(CURL CONFIG REQUIRED)
find_package(ICU CONFIG REQUIRED)
find_package(PNG CONFIG REQUIRED)
find_package(libjpeg-turbo CONFIG REQUIRED)

# libmagic системная (apt: libmagic-dev, в образе libmagic1t64 с базой правил), не из Conan:
# база правил - файл системы, и на всех стадиях Docker одна Ubuntu. pkg-config в образах нет
find_path(MAGIC_INCLUDE_DIR magic.h REQUIRED)
find_library(MAGIC_LIBRARY magic REQUIRED)
add_library(libmagic UNKNOWN IMPORTED)
set_target_properties(libmagic PROPERTIES
    IMPORTED_LOCATION ${MAGIC_LIBRARY}
    INTERFACE_INCLUDE_DIRECTORIES ${MAGIC_INCLUDE_DIR})

# HTML-шаблоны писем встраиваются в программу: CMake вставляет содержимое файла в строковый
# литерал R"html(...)html" (src/email/templates.cpp.in). Шаблон <вид>.html попадает в переменную
# <ВИД>_HTML. CMAKE_CONFIGURE_DEPENDS - правка шаблона сама перезапускает cmake при следующей сборке
foreach(EMAIL_KIND email_confirm password_reset password_changed)
    set(EMAIL_TEMPLATE ${CMAKE_SOURCE_DIR}/src/email/templates/${EMAIL_KIND}.html)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${EMAIL_TEMPLATE})
    string(TOUPPER ${EMAIL_KIND}_HTML EMAIL_TEMPLATE_VARIABLE)
    file(READ ${EMAIL_TEMPLATE} ${EMAIL_TEMPLATE_VARIABLE})
endforeach()
configure_file(src/email/templates.cpp.in ${CMAKE_BINARY_DIR}/generated/email_templates.cpp
               @ONLY)

# Весь код приложения, кроме main.cpp: его подключают и сервер, и тесты
add_library(dejaview-core STATIC
    src/background.cpp
    src/config.cpp
    src/email/message.cpp
    src/email/outbox.cpp
    ${CMAKE_BINARY_DIR}/generated/email_templates.cpp
    src/error_response.cpp
    src/health.cpp
    src/lists.cpp
    src/movies/card.cpp
    src/movies/media.cpp
    src/movies/tmdb_client.cpp
    src/movies/tmdb_movie.cpp
    src/profile.cpp
    src/profile_delete.cpp
    src/profile_photo.cpp
    src/profile_photo_multipart.cpp
    src/profile_photo_validation.cpp
    src/ratings.cpp
    src/reviews.cpp
    src/auth/captcha.cpp
    src/auth/crypto.cpp
    src/auth/http_common.cpp
    src/auth/login.cpp
    src/auth/login_rules.cpp
    src/auth/oidc.cpp
    src/auth/oidc_profile.cpp
    src/auth/password.cpp
    src/auth/password_rules.cpp
    src/auth/registration.cpp
    src/auth/security_log.cpp
    src/auth/session.cpp
    src/auth/validation.cpp
    src/search/circuit_breaker.cpp
    src/search/errors.cpp
    src/search/magic_mime.cpp
    src/search/ml_client.cpp
    src/search/ml_reply.cpp
    src/search/mp4_tracks.cpp
    src/search/query.cpp
    src/search/rules.cpp
    src/search/search.cpp
    src/storage/image_requests.cpp
    src/storage/image_response.cpp
    src/storage/minio.cpp)
target_compile_features(dejaview-core PUBLIC cxx_std_23)
target_include_directories(dejaview-core PUBLIC src)
target_link_libraries(dejaview-core PUBLIC Drogon::Drogon libsodium::libsodium CURL::libcurl
                      ICU::uc libmagic PNG::PNG libjpeg-turbo::turbojpeg-static)

# Санитайзеры (ASan + UBSan): чтение за границей, переполнение и UB роняют тест, а не проходят
# молча. Отдельная сборка в build-sanitize - docs/code.md
option(DEJAVIEW_SANITIZE "Код и тесты с ASan и UBSan" OFF)
if(DEJAVIEW_SANITIZE)
    set(SANITIZE_FLAGS -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    target_compile_options(dejaview-core PUBLIC ${SANITIZE_FLAGS})
    target_link_options(dejaview-core PUBLIC ${SANITIZE_FLAGS})
endif()

add_executable(dejaview-backend src/main.cpp)
target_link_libraries(dejaview-backend PRIVATE dejaview-core)

# Модульные тесты. Собрать и запустить одной командой: cmake --build build --target check
enable_testing()
add_executable(dejaview-tests
    tests/config_test.cpp
    tests/error_response_test.cpp
    tests/lists_test.cpp
    tests/movies/card_test.cpp
    tests/movies/tmdb_movie_test.cpp
    tests/profile_photo_validation_test.cpp
    tests/reviews_test.cpp
    tests/auth/crypto_test.cpp
    tests/auth/login_rules_test.cpp
    tests/auth/oidc_profile_test.cpp
    tests/auth/password_rules_test.cpp
    tests/auth/session_test.cpp
    tests/auth/validation_test.cpp
    tests/email/message_test.cpp
    tests/search/circuit_breaker_test.cpp
    tests/search/errors_test.cpp
    tests/search/ml_reply_test.cpp
    tests/search/mp4_tracks_test.cpp
    tests/search/query_test.cpp
    tests/search/rules_test.cpp
    tests/storage/image_response_test.cpp
    # интеграционные: с БД из TEST_DATABASE_URL, без неё пропускаются (tests/integration/db_test.hpp)
    tests/integration/db_test.cpp
    tests/integration/background_test.cpp
    tests/integration/catalog_images_test.cpp
    tests/integration/guest_test.cpp
    tests/integration/lists_test.cpp
    tests/integration/login_test.cpp
    tests/integration/ml_client_test.cpp
    tests/integration/movies_test.cpp
    tests/integration/ratings_test.cpp
    tests/integration/oidc_test.cpp
    tests/integration/password_test.cpp
    tests/integration/profile_photo_test.cpp
    tests/integration/profile_test.cpp
    tests/integration/registration_test.cpp
    tests/integration/reviews_test.cpp
    tests/integration/search_test.cpp)
target_include_directories(dejaview-tests PRIVATE tests)
# миграции интеграционные тесты применяют сами - через libpq, как dbmate
target_compile_definitions(dejaview-tests PRIVATE
    DEJAVIEW_MIGRATIONS_DIR="${CMAKE_SOURCE_DIR}/db/migrations"
    DEJAVIEW_TEST_DATA_DIR="${CMAKE_SOURCE_DIR}/tests/data")
target_link_libraries(dejaview-tests PRIVATE dejaview-core PostgreSQL::PostgreSQL GTest::gtest_main)
include(GoogleTest)
gtest_discover_tests(dejaview-tests)
add_custom_target(check COMMAND ${CMAKE_CTEST_COMMAND} --output-on-failure DEPENDS dejaview-tests)

# Фаззинг разбора чужих файлов (libFuzzer есть только в Clang) - в сборке с санитайзерами.
# Разбор собирается прямо в фаззер: libFuzzer нужно инструментировать именно проверяемый код.
# cmake --build build-sanitize --target fuzz - 15 минут, начальный корпус - образцы из tests/data
if(DEJAVIEW_SANITIZE AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    add_executable(mp4-tracks-fuzz tests/fuzz/mp4_tracks_fuzz.cpp src/search/mp4_tracks.cpp)
    target_compile_features(mp4-tracks-fuzz PRIVATE cxx_std_23)
    target_include_directories(mp4-tracks-fuzz PRIVATE src)
    target_compile_options(mp4-tracks-fuzz PRIVATE -fsanitize=fuzzer ${SANITIZE_FLAGS})
    target_link_options(mp4-tracks-fuzz PRIVATE -fsanitize=fuzzer ${SANITIZE_FLAGS})
    add_custom_target(fuzz
        COMMAND ${CMAKE_COMMAND} -E make_directory fuzz-corpus/mp4-tracks
        COMMAND mp4-tracks-fuzz -max_total_time=900 fuzz-corpus/mp4-tracks
                ${CMAKE_SOURCE_DIR}/tests/data/search
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        DEPENDS mp4-tracks-fuzz
        VERBATIM)
endif()

# Покрытие тестами (#17098 п. 1) - только в Clang-сборке: gcov из GCC не видит тел корутин
# (Task<...>), а это почти все обработчики. Как собрать - docs/code.md. В Debug код приложения
# собирается с --coverage и при работе записывает, какие строки выполнились. Отчёт:
# cmake --build build-coverage --target coverage, по строкам - build-coverage/coverage/index.html
if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND NOT DEJAVIEW_SANITIZE)
    target_compile_options(dejaview-core PRIVATE $<$<CONFIG:Debug>:--coverage>)
    target_link_options(dejaview-core PUBLIC $<$<CONFIG:Debug>:--coverage>)
    # gcovr читает счётчики Clang через llvm-cov той же версии, что и компилятор
    string(REGEX MATCH "^[0-9]+" CLANG_MAJOR ${CMAKE_CXX_COMPILER_VERSION})
    set(GCOV "llvm-cov-${CLANG_MAJOR} gcov")
    # Пороги - #17098: весь src/ - 70% (п. 1.1), авторизация src/auth/ и поиск src/search/ - 80%
    # (п. 1.2). Ниже - команда завершается ошибкой. Интеграционные тесты нужны для всех:
    # задать TEST_DATABASE_URL.
    add_custom_target(coverage
        # счётчики копятся между запусками (и от ручного запуска сервера) - обнуляем
        COMMAND find . -name "*.gcda" -delete
        COMMAND ${CMAKE_CTEST_COMMAND} --output-on-failure
        COMMAND ${CMAKE_COMMAND} -E make_directory coverage
        COMMAND gcovr --root ${CMAKE_SOURCE_DIR} --filter ${CMAKE_SOURCE_DIR}/src/
                --gcov-executable ${GCOV} --txt --html-details coverage/index.html
                --fail-under-line 70 .
        COMMAND gcovr --root ${CMAKE_SOURCE_DIR} --filter ${CMAKE_SOURCE_DIR}/src/auth/
                --gcov-executable ${GCOV} --txt-summary --fail-under-line 80 .
        COMMAND gcovr --root ${CMAKE_SOURCE_DIR} --filter ${CMAKE_SOURCE_DIR}/src/search/
                --gcov-executable ${GCOV} --txt-summary --fail-under-line 80 .
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        DEPENDS dejaview-tests
        VERBATIM)
else()
    add_custom_target(coverage
        COMMAND ${CMAKE_COMMAND} -E echo "Покрытие считается в Clang-сборке без санитайзеров: см. docs/code.md"
        COMMAND ${CMAKE_COMMAND} -E false)
endif()
