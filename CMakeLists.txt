cmake_minimum_required(VERSION 3.16)
project(y-lib-treesitter CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if(WIN32)
    enable_language(C)
    # Windows has no packages of these: both are built here, static (tree-sitter as its one amalgamated file lib/src/lib.c)
    include(FetchContent)
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
    set(AMALGAMATED ON CACHE BOOL "" FORCE)
    set(PCRE2_BUILD_PCRE2_8 ON CACHE BOOL "" FORCE)
    set(PCRE2_BUILD_PCRE2GREP OFF CACHE BOOL "" FORCE)
    set(PCRE2_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(PCRE2_SHOW_REPORT OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(tree_sitter
        URL https://github.com/tree-sitter/tree-sitter/archive/refs/tags/v0.27.3.tar.gz
        URL_HASH SHA256=4aa0c32f52ea3088a26e96caded6c663ff8f10069a0e11011f15f320c0e0e0d7)
    FetchContent_Declare(pcre2
        URL https://github.com/PCRE2Project/pcre2/releases/download/pcre2-10.50/pcre2-10.50.tar.gz
        URL_HASH SHA256=6b82c13aec938cc8187e31d067277160ebd2262524c3ecd2dbf392511d623e4d)
    FetchContent_MakeAvailable(tree_sitter pcre2)
    set(TS_LIBS tree-sitter pcre2-8-static)
else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(TREE_SITTER REQUIRED IMPORTED_TARGET tree-sitter>=0.25)
    pkg_check_modules(PCRE2 REQUIRED IMPORTED_TARGET libpcre2-8)
    set(TS_LIBS PkgConfig::TREE_SITTER PkgConfig::PCRE2 ${CMAKE_DL_LIBS})
endif()
# y-- source tree to compile against; yenv passes its installed toolchain
set(YLANG_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../y---lang" CACHE PATH "y-- source directory")
set(YLIB_KIT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../y-lib-kit" CACHE PATH "folder of ymmlib.hpp")
add_library(y-treesitter SHARED module.cpp)
# symbols come from the ymm process at load time
if(APPLE)
    target_link_options(y-treesitter PRIVATE -undefined dynamic_lookup)
endif()
# headers of others are system includes: only our own code is held to -Wall -Wextra
target_include_directories(y-treesitter SYSTEM PRIVATE ${YLANG_DIR}/include ${YLANG_DIR}/include/ylang ${YLANG_DIR}/src ${YLIB_KIT_DIR})
target_link_libraries(y-treesitter PRIVATE ${TS_LIBS})
if(NOT MSVC)
    target_compile_options(y-treesitter PRIVATE -Wall -Wextra)
endif()

# the tests need grammars, and Windows has none: build the four they use (the versions of the Linux packages) the way a user would build them, as libtree-sitter-<name>.dll,
# and put them in tests/, which the test run copies to its working folder. Only when YLIB_TEST_GRAMMARS is ON, or on a CI runner.
option(YLIB_TEST_GRAMMARS "build the grammars that the tests load (Windows)" OFF)
if(WIN32 AND (YLIB_TEST_GRAMMARS OR DEFINED ENV{CI}))
    # SOURCE_SUBDIR none: the CMakeLists.txt of a grammar is not used
    FetchContent_Declare(ts_c SOURCE_SUBDIR none
        URL https://github.com/tree-sitter/tree-sitter-c/archive/refs/tags/v0.24.1.tar.gz
        URL_HASH SHA256=25dd4bb3dec770769a407e0fc803f424ce02c494a56ce95fedc525316dcf9b48)
    FetchContent_Declare(ts_lua SOURCE_SUBDIR none
        URL https://github.com/tree-sitter-grammars/tree-sitter-lua/archive/refs/tags/v0.5.0.tar.gz
        URL_HASH SHA256=cf01b93f4b61b96a6d27942cf28eeda4cbce7d503c3bef773a8930b3d778a2d9)
    FetchContent_Declare(ts_markdown SOURCE_SUBDIR none
        URL https://github.com/tree-sitter-grammars/tree-sitter-markdown/archive/refs/tags/v0.5.3.tar.gz
        URL_HASH SHA256=df845b1ab7c7c163ec57d7fa17170c92b04be199bddab02523636efec5224ab6)
    FetchContent_MakeAvailable(ts_c ts_lua ts_markdown)
    function(test_grammar lang dir) # dir has src/parser.c and maybe src/scanner.c
        file(GLOB files ${dir}/src/parser.c ${dir}/src/scanner.c)
        add_library(grammar_${lang} SHARED ${files})
        target_include_directories(grammar_${lang} PRIVATE ${dir}/src)
        set_target_properties(grammar_${lang} PROPERTIES PREFIX "" OUTPUT_NAME libtree-sitter-${lang})
        add_custom_command(TARGET grammar_${lang} POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:grammar_${lang}> ${CMAKE_CURRENT_SOURCE_DIR}/tests/)
    endfunction()
    test_grammar(c ${ts_c_SOURCE_DIR})
    test_grammar(lua ${ts_lua_SOURCE_DIR})
    test_grammar(markdown ${ts_markdown_SOURCE_DIR}/tree-sitter-markdown)
    test_grammar(markdown-inline ${ts_markdown_SOURCE_DIR}/tree-sitter-markdown-inline)
endif()
