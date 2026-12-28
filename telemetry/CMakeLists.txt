cmake_minimum_required(VERSION 3.16)
project(ai-telemetry LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

add_executable(ai-telemetry src/main.c src/platform.c src/tjson.c)
if(WIN32)
  target_link_libraries(ai-telemetry PRIVATE ws2_32 iphlpapi)
  target_compile_definitions(ai-telemetry PRIVATE _WIN32_WINNT=0x0601 _CRT_SECURE_NO_WARNINGS)
endif()
if(MSVC)
  target_compile_options(ai-telemetry PRIVATE /W3 /utf-8)
else()
  target_compile_options(ai-telemetry PRIVATE -Wall -Wextra)
endif()

install(TARGETS ai-telemetry RUNTIME DESTINATION bin)
