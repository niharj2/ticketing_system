cmake_minimum_required(VERSION 3.28)
project(ticketing_system CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
option(TSAN "Build with ThreadSanitizer" OFF)
if(TSAN)
  add_compile_options(-fsanitize=thread -g)
  add_link_options(-fsanitize=thread)
endif()

include(FetchContent)
set(REDIS_PLUS_PLUS_BUILD_TEST OFF CACHE BOOL "" FORCE)
set(REDIS_PLUS_PLUS_BUILD_SHARED OFF CACHE BOOL "" FORCE)
FetchContent_Declare(redis_plus_plus
  GIT_REPOSITORY https://github.com/sewenew/redis-plus-plus.git
  GIT_TAG 1.3.15
  GIT_SHALLOW ON
  EXCLUDE_FROM_ALL SYSTEM)
FetchContent_MakeAvailable(redis_plus_plus)

find_package(PkgConfig REQUIRED)
# Link libpqxx statically. Its headers define global strings (pqxx::type_name) that the
# shared library and the executable would both destroy, a double free at exit.
find_library(PQXX_STATIC libpqxx.a REQUIRED)
pkg_check_modules(PQ REQUIRED IMPORTED_TARGET libpq)
pkg_check_modules(HIREDIS REQUIRED IMPORTED_TARGET hiredis)
find_package(Threads REQUIRED)

# Everything except HTTP, so tests can link it without Drogon.
add_library(booking STATIC
  src/connection_pool.cpp src/repository.cpp src/redis_inventory.cpp
  src/strategies.cpp src/booking_service.cpp src/checkout.cpp src/demo.cpp)
target_include_directories(booking PUBLIC src)
target_link_libraries(booking PUBLIC
  ${PQXX_STATIC} PkgConfig::PQ
  redis++::redis++_static PkgConfig::HIREDIS  # static redis++ does not link hiredis itself
  Threads::Threads)
target_compile_options(booking PRIVATE -Wall -Wextra)

find_package(Drogon REQUIRED)
add_executable(server src/main.cpp src/http_payment_gateway.cpp)
target_link_libraries(server PRIVATE booking Drogon::Drogon)
target_compile_options(server PRIVATE -Wall -Wextra)

add_executable(fake_payments src/fake_payments.cpp)
target_link_libraries(fake_payments PRIVATE Drogon::Drogon)
target_compile_options(fake_payments PRIVATE -Wall -Wextra)

find_package(Catch2 3 REQUIRED)
add_executable(booking_test tests/booking_test.cpp tests/checkout_test.cpp
  tests/demo_test.cpp)
target_link_libraries(booking_test PRIVATE booking Catch2::Catch2WithMain)
