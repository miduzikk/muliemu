cmake_minimum_required(VERSION 3.16)
project(muliemu LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if (NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

add_executable(muliemu
  src/main.cpp
  src/cpu.cpp
  src/bus.cpp
)

target_include_directories(muliemu PRIVATE src)

if (MSVC)
  target_compile_definitions(muliemu PRIVATE _CRT_SECURE_NO_WARNINGS)
  target_compile_options(muliemu PRIVATE /W3)
else()
  target_compile_options(muliemu PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()

install(TARGETS muliemu RUNTIME DESTINATION bin)
