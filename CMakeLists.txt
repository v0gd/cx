cmake_minimum_required(VERSION 3.28)

set(CMAKE_OSX_DEPLOYMENT_TARGET 14.0 CACHE STRING "Oldest macOS the build runs on")
set(CMAKE_OSX_ARCHITECTURES arm64 CACHE STRING "Apple Silicon only")
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type")
endif()

project(cx LANGUAGES CXX OBJCXX)

# Sanitizers to build with, as accepted by -fsanitize=, for example "undefined" or "address,undefined".
set(CX_SANITIZE "" CACHE STRING "Sanitizers to build with")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_OBJCXX_STANDARD 20)
set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_compile_options(
    -fno-exceptions
    -fno-rtti
    -Wall
    -Wextra
    -Wshadow
    -Wconversion
    -Wsign-conversion
    -Wimplicit-fallthrough
    -Werror
)
set(CMAKE_OBJCXX_FLAGS "${CMAKE_OBJCXX_FLAGS} -fobjc-arc")

if(CX_SANITIZE)
    add_compile_options(-fsanitize=${CX_SANITIZE} -fno-sanitize-recover=all -fno-omit-frame-pointer)
    add_link_options(-fsanitize=${CX_SANITIZE})
endif()

enable_testing()

if(CX_SANITIZE MATCHES "address")
    set(GUARDED_TEST_ENVIRONMENT "CX_GUARD_MEMORY=1")
else()
    set(GUARDED_TEST_ENVIRONMENT "CX_GUARD_MEMORY=1;DYLD_INSERT_LIBRARIES=/usr/lib/libgmalloc.dylib")
endif()

# cx_module(<name> [DEPENDS <module>...] [LIBRARIES <library>...] [NO_GUARDED_TESTS])
#
# Declares the static library cx_<name> from src/<name>/*.cpp and *.mm (main.cpp excluded).
# A module without sources is skipped.
#
# Every tests/test_<name>.cpp and tests/test_<name>_<part>.cpp (or .mm) becomes a test executable
# of the same name with its own main(), registered with ctest twice: as <name>_<part>, and as
# <name>_<part>_guarded, which runs it with every arena allocation as its own block under Guard
# Malloc (see base/memory.h). A build with AddressSanitizer has its own allocator, with which Guard
# Malloc does not start: there the sanitizer watches the blocks. A build with ThreadSanitizer has
# no second test: its runtime ends a process whose memory leaves the part of the address space it
# watches ("mmap at bad address"), which the blocks of a large guarded test do.
# NO_GUARDED_TESTS leaves the second one out, for tests that spend their time inside system
# frameworks.
function(cx_module name)
    cmake_parse_arguments(MODULE "NO_GUARDED_TESTS" "" "DEPENDS;LIBRARIES" ${ARGN})
    file(GLOB sources CONFIGURE_DEPENDS src/${name}/*.cpp src/${name}/*.mm)
    list(FILTER sources EXCLUDE REGEX "/main\\.cpp$")
    if(NOT sources)
        return()
    endif()
    add_library(cx_${name} STATIC ${sources})
    target_include_directories(cx_${name} PUBLIC src)
    foreach(dependency ${MODULE_DEPENDS})
        if(TARGET cx_${dependency})
            target_link_libraries(cx_${name} PUBLIC cx_${dependency})
        endif()
    endforeach()
    target_link_libraries(cx_${name} PUBLIC ${MODULE_LIBRARIES})

    file(GLOB test_sources CONFIGURE_DEPENDS
        tests/test_${name}.cpp tests/test_${name}.mm tests/test_${name}_*.cpp tests/test_${name}_*.mm)
    foreach(test_source ${test_sources})
        get_filename_component(test_target ${test_source} NAME_WE)
        string(REGEX REPLACE "^test_" "" test_name ${test_target})
        add_executable(${test_target} ${test_source} tests/test.cpp)
        target_include_directories(${test_target} PRIVATE tests)
        target_link_libraries(${test_target} PRIVATE cx_${name})
        add_test(NAME ${test_name} COMMAND ${test_target} WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
        set_tests_properties(${test_name} PROPERTIES TIMEOUT 600)
        if(NOT MODULE_NO_GUARDED_TESTS AND NOT CX_SANITIZE MATCHES "thread")
            add_test(NAME ${test_name}_guarded COMMAND ${test_target} WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
            set_tests_properties(${test_name}_guarded PROPERTIES TIMEOUT 1800 ENVIRONMENT "${GUARDED_TEST_ENVIRONMENT}")
        endif()
    endforeach()
endfunction()

# Modules in dependency order: a module may include headers only from the modules it DEPENDS on.
cx_module(base)
cx_module(text DEPENDS base)
cx_module(file DEPENDS base text)
cx_module(syntax DEPENDS base)
cx_module(diff DEPENDS base)
cx_module(git DEPENDS base LIBRARIES z iconv)
cx_module(render DEPENDS base text
    LIBRARIES "-framework CoreFoundation" "-framework CoreGraphics" "-framework CoreText" "-framework ImageIO")
cx_module(view DEPENDS base text syntax diff)
cx_module(platform DEPENDS base render NO_GUARDED_TESTS
    LIBRARIES "-framework Cocoa" "-framework Carbon" "-framework Metal" "-framework QuartzCore"
              "-framework CoreServices" "-framework ImageIO" "-framework UniformTypeIdentifiers")
cx_module(app DEPENDS base text file syntax diff git render view platform)

# The keys of a real window are checked against the key table of the application, which brings
# the platform with it.
if(TARGET test_platform_window_keys AND TARGET cx_app)
    set_target_properties(test_platform_window_keys PROPERTIES LINK_LIBRARIES cx_app)
endif()

# The tests that ask the system for watches. Every other test has silent watches
# (platform_test_silence_watches) and reports changes itself. The system's file event daemon serves
# all processes of the machine one after the other: beside tests that make and remove files it
# answers late, reports late and out of order, and tells a watch to list everything again. So ctest
# runs each of these while no other test runs.
set(SYSTEM_WATCH_TESTS
    platform_events platform_lifecycle platform_watch_start platform_watch_start_model
    app_watch_start app_watch_start_moments app_project_files_watch app_system_watches)
foreach(test_name ${SYSTEM_WATCH_TESTS})
    foreach(test_variant ${test_name} ${test_name}_guarded)
        if(TEST ${test_variant})
            set_tests_properties(${test_variant} PROPERTIES RUN_SERIAL TRUE)
        endif()
    endforeach()
endforeach()

if(EXISTS ${CMAKE_SOURCE_DIR}/src/app/main.cpp)
    add_executable(cx MACOSX_BUNDLE src/app/main.cpp)
    target_link_libraries(cx PRIVATE cx_app)
    set_target_properties(cx PROPERTIES MACOSX_BUNDLE_INFO_PLIST ${CMAKE_SOURCE_DIR}/resources/Info.plist)
endif()

# Generators for checked-in tables. They are built with everything else so that they keep compiling,
# and run only on request: cmake --build <dir> --target unicode_tables
if(EXISTS ${CMAKE_SOURCE_DIR}/tools/generate_unicode_tables.cpp)
    add_executable(generate_unicode_tables tools/generate_unicode_tables.cpp)
    target_link_libraries(generate_unicode_tables PRIVATE cx_base icucore)
    add_custom_target(unicode_tables
        COMMAND generate_unicode_tables ${CMAKE_SOURCE_DIR}/src/text/unicode_tables.inc
        COMMENT "Regenerating src/text/unicode_tables.inc from the ICU library of the SDK")
endif()
