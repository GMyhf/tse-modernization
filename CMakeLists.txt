cmake_minimum_required(VERSION 3.20)
project(TSE VERSION 2.0 LANGUAGES C CXX)

include(CTest)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Work around Xcode CLT C++ header path issue on some macOS installs.
# The compiler searches .../usr/include/c++/v1 but the real headers
# live under the SDK.  Use xcrun to find the SDK and add its C++
# include directory.  Harmless no-op when the path is already correct.
execute_process(COMMAND xcrun --sdk macosx --show-sdk-path
    OUTPUT_VARIABLE MACOS_SDK_PATH
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET)
if(MACOS_SDK_PATH AND EXISTS "${MACOS_SDK_PATH}/usr/include/c++/v1/iostream")
    add_compile_options(-I "${MACOS_SDK_PATH}/usr/include/c++/v1")
endif()

# Dependencies
find_package(ZLIB REQUIRED)
find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)

find_package(FLEX REQUIRED)

# === Shared utility library (Md5, StrFun) ===
# These sources were duplicated between tse/ and index/; unified here.
add_library(tse_shared STATIC
    shared/Md5.cpp
    shared/StrFun.cpp
)
target_include_directories(tse_shared PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/shared
)
target_compile_options(tse_shared PRIVATE
    -Wall -Wextra -Wno-unused-parameter
)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(tse_shared PRIVATE -Wno-deprecated-non-prototype)
endif()

# ------------------------------------------------------------------
# Generate flex lexers in the build tree. The generated C files are
# intentionally not committed; CMake recreates them from the .l sources.
# ------------------------------------------------------------------

file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/generated")

FLEX_TARGET(TseUriLexer
    ${CMAKE_CURRENT_SOURCE_DIR}/tse/uri/uri.l
    ${CMAKE_CURRENT_BINARY_DIR}/generated/lex.uri.c
)

FLEX_TARGET(TseHlinkLexer
    ${CMAKE_CURRENT_SOURCE_DIR}/tse/hlink/hlink.l
    ${CMAKE_CURRENT_BINARY_DIR}/generated/lex.hlink.c
)

# === C support libraries ===

# stack library
add_library(tse_stack STATIC
    tse/stack/stack.c
)
target_include_directories(tse_stack PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/tse/stack
)

# misc library
add_library(tse_misc STATIC
    tse/lib/misc.c
)
target_include_directories(tse_misc PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/tse/lib
)

# Flex-generated URI lexer (C)
add_library(tse_uri_lex STATIC
    ${FLEX_TseUriLexer_OUTPUTS}
)
target_include_directories(tse_uri_lex PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/tse/include
    ${CMAKE_CURRENT_SOURCE_DIR}/tse/uri
    ${CMAKE_CURRENT_SOURCE_DIR}/tse/lib
)
target_link_libraries(tse_uri_lex PUBLIC tse_stack)
# Flex-generated code needs relaxed warnings
target_compile_options(tse_uri_lex PRIVATE -w)

# Flex-generated hlink lexer (C)
add_library(tse_hlink_lex STATIC
    ${FLEX_TseHlinkLexer_OUTPUTS}
)
target_include_directories(tse_hlink_lex PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/tse/include
    ${CMAKE_CURRENT_SOURCE_DIR}/tse/hlink
    ${CMAKE_CURRENT_SOURCE_DIR}/tse/uri
)
target_link_libraries(tse_hlink_lex PUBLIC tse_uri_lex)
target_compile_options(tse_hlink_lex PRIVATE -w)

# === Crawling module executable ===

set(CRAWL_SOURCES
    tse/Main.cpp
    tse/Crawl.cpp
    tse/Http.cpp
    tse/Page.cpp
    tse/Url.cpp
    tse/Search.cpp
    tse/DataEngine.cpp
    tse/DatabaseEngine.cpp
    tse/FileEngine.cpp
    tse/TianwangFile.cpp
    tse/IsamFile.cpp
    tse/Link4SEFile.cpp
    tse/Res.cpp
)

add_executable(tse ${CRAWL_SOURCES})

target_include_directories(tse PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/tse
    ${CMAKE_CURRENT_SOURCE_DIR}/tse/include
)

target_link_libraries(tse PRIVATE
    tse_shared
    tse_stack
    tse_misc
    tse_uri_lex
    tse_hlink_lex
    ZLIB::ZLIB
    OpenSSL::SSL
    OpenSSL::Crypto
    Threads::Threads
)

target_compile_options(tse PRIVATE
    -Wall
    -Wextra
    -Wno-unused-parameter
    -Wno-deprecated-declarations
)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(tse PRIVATE -Wno-deprecated-non-prototype)
endif()

# === Index module tools ===

# ChSeg (Chinese segmentation) library
add_library(tse_chseg STATIC
    index/ChSeg/HzSeg.cpp
    index/ChSeg/Dict.cpp
)
target_include_directories(tse_chseg PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/index
    ${CMAKE_CURRENT_SOURCE_DIR}/index/ChSeg
)

# Index module shared sources (NOT the same as tse/ versions)
set(INDEX_COMMON
    index/Url.cpp
    index/Document.cpp
)

# DocIndex - build document index from raw data
add_executable(tse-docindex
    index/DocIndex.cpp
    ${INDEX_COMMON}
)
target_include_directories(tse-docindex PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/index
)
target_link_libraries(tse-docindex PRIVATE tse_shared)
target_compile_options(tse-docindex PRIVATE
    -Wall -Wextra -Wno-unused-parameter
)

# DocSegment - segment documents
add_executable(tse-docsegment
    index/DocSegment.cpp
    ${INDEX_COMMON}
)
target_include_directories(tse-docsegment PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/index
    ${CMAKE_CURRENT_SOURCE_DIR}/index/ChSeg
)
target_link_libraries(tse-docsegment PRIVATE tse_chseg tse_shared)
target_compile_options(tse-docsegment PRIVATE
    -Wall -Wextra -Wno-unused-parameter
)

# CrtForwardIdx - create forward index
add_executable(tse-fidx
    index/CrtForwardIdx.cpp
)
target_include_directories(tse-fidx PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/index
)
target_compile_options(tse-fidx PRIVATE
    -Wall -Wextra -Wno-unused-parameter
)

# CrtInvertedIdx - create inverted index
add_executable(tse-iidx
    index/CrtInvertedIdx.cpp
)
target_include_directories(tse-iidx PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/index
)
target_compile_options(tse-iidx PRIVATE
    -Wall -Wextra -Wno-unused-parameter
)

# === TSE Search Server ===

if(BUILD_TESTING)
    add_executable(tse-tests
        tests/test_search_engine.cpp
    )
    target_include_directories(tse-tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/serve
    )
    target_compile_options(tse-tests PRIVATE
        -Wall -Wextra -Wno-unused-parameter
        -std=c++17
    )

    add_executable(tse-http-tests
        tests/test_http_client.cpp
        tse/Http.cpp
        tse/Page.cpp
        tse/Url.cpp
    )
    target_include_directories(tse-http-tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/tse
        ${CMAKE_CURRENT_SOURCE_DIR}/tse/include
    )
    target_link_libraries(tse-http-tests PRIVATE
        tse_shared
        tse_stack
        tse_misc
        tse_uri_lex
        tse_hlink_lex
        OpenSSL::SSL
        OpenSSL::Crypto
        Threads::Threads
    )
    target_compile_options(tse-http-tests PRIVATE
        -Wall -Wextra -Wno-unused-parameter
        -Wno-deprecated-declarations
    )

    add_test(NAME tse-search-engine COMMAND tse-tests)
    add_test(NAME tse-http-client COMMAND tse-http-tests)
    set_tests_properties(tse-http-client PROPERTIES
        TIMEOUT 20
        SKIP_RETURN_CODE 77
    )
    add_test(NAME tse-index-pipeline
        COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_index_pipeline.sh
            $<TARGET_FILE:tse-docindex>
            $<TARGET_FILE:tse-docsegment>
            $<TARGET_FILE:tse-fidx>
            $<TARGET_FILE:tse-iidx>
    )
    set_tests_properties(tse-index-pipeline PROPERTIES TIMEOUT 30)
endif()

add_executable(tse-serve
    serve/main.cpp
)
target_include_directories(tse-serve PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/serve
)
target_compile_options(tse-serve PRIVATE
    -Wall -Wextra -Wno-unused-parameter
    -std=c++17
)
