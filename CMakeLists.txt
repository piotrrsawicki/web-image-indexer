cmake_minimum_required(VERSION 3.16)
project(web-image-indexer LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 11)

find_package(PkgConfig REQUIRED)

pkg_check_modules(CURL REQUIRED IMPORTED_TARGET libcurl)
pkg_check_modules(LIBXML2 REQUIRED IMPORTED_TARGET libxml-2.0)
pkg_check_modules(SQLITE3 REQUIRED IMPORTED_TARGET sqlite3)
pkg_check_modules(JSONCPP REQUIRED IMPORTED_TARGET jsoncpp)
pkg_check_modules(EIGEN3 REQUIRED IMPORTED_TARGET eigen3)
pkg_check_modules(GMAGICKPP REQUIRED IMPORTED_TARGET GraphicsMagick++)

# SDDPACK (original Semidiscrete Decomposition C library)
add_library(sddpack STATIC
    third_party/sddpack/sdd.c
)
target_include_directories(sddpack PUBLIC third_party/sddpack)
target_compile_definitions(sddpack PRIVATE INFO=0)
target_link_libraries(sddpack PUBLIC m)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(sddpack PRIVATE -Wno-unused-result -Wno-sign-compare -Wno-unused-variable -Wno-format)
endif()

# Porter Stemmer (Martin Porter's canonical ANSI C algorithm, stateless C++17 wrapper)
add_library(porter_stemmer STATIC
    third_party/porter_stemmer/PorterStemmer.cpp
)
target_include_directories(porter_stemmer PUBLIC third_party/porter_stemmer)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(porter_stemmer PRIVATE -Wall -Wextra -Wpedantic)
endif()

# Core library shared by the CLI executable and unit tests
add_library(wii_core STATIC
    src/Config.cpp
    src/Database.cpp
    src/Tags.cpp
    src/VisualFeatures.cpp
    src/LsiEngine.cpp
    src/LsiInspector.cpp
    src/HtmlParser.cpp
    src/RobotsTxt.cpp
    src/Crawler.cpp
    src/QueryEngine.cpp
    src/WebServer.cpp
)

target_include_directories(wii_core PUBLIC
    src
    third_party/sddpack
    third_party/porter_stemmer
)

target_link_libraries(wii_core PUBLIC
    sddpack
    porter_stemmer
    PkgConfig::CURL
    PkgConfig::LIBXML2
    PkgConfig::SQLITE3
    PkgConfig::JSONCPP
    PkgConfig::EIGEN3
    PkgConfig::GMAGICKPP
    m
)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(wii_core PRIVATE -Wall -Wextra -Wpedantic)
endif()

add_executable(web-image-indexer
    src/main.cpp
)
target_link_libraries(web-image-indexer PRIVATE wii_core)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(web-image-indexer PRIVATE -Wall -Wextra -Wpedantic)
endif()

enable_testing()
add_executable(wii_unit_tests
    tests/UnitTests.cpp
)
target_link_libraries(wii_unit_tests PRIVATE wii_core)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(wii_unit_tests PRIVATE -Wall -Wextra -Wpedantic)
endif()
add_test(NAME wii_unit_tests COMMAND wii_unit_tests)
