cmake_minimum_required(VERSION 3.16)
project(ai-router LANGUAGES C CXX)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)

add_executable(ai-router
  router/src/main.cpp
  router/src/core.cpp
  router/src/http.cpp
  router/src/json.cpp
  router/src/translate.cpp)
target_link_libraries(ai-router PRIVATE Threads::Threads)
if(WIN32)
  target_link_libraries(ai-router PRIVATE ws2_32)
  target_compile_definitions(ai-router PRIVATE NOMINMAX _WIN32_WINNT=0x0601 _CRT_SECURE_NO_WARNINGS)
endif()
if(MSVC)
  target_compile_options(ai-router PRIVATE /W3 /utf-8)
else()
  target_compile_options(ai-router PRIVATE -Wall -Wextra)
endif()

# The telemetry transmitter is a separate application and can also be built on its own.
add_subdirectory(telemetry)

install(TARGETS ai-router RUNTIME DESTINATION bin)
