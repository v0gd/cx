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

# cx_module(<name> [DEPENDS <module>...] [LIBRARIES <library>...])
# Declares the static library cx_<name> from src/<name>/*.cpp and *.mm, and the test executable
# test_<name> from tests/test_<name>*.cpp when such files exist. A module without sources is skipped.
function(cx_module name)
    cmake_parse_arguments(MODULE "" "" "DEPENDS;LIBRARIES" ${ARGN})
    file(GLOB sources CONFIGURE_DEPENDS src/${name}/*.cpp src/${name}/*.mm)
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

    file(GLOB test_sources CONFIGURE_DEPENDS tests/test_${name}*.cpp tests/test_${name}*.mm)
    if(test_sources)
        add_executable(test_${name} ${test_sources} tests/test.cpp)
        target_include_directories(test_${name} PRIVATE tests)
        target_link_libraries(test_${name} PRIVATE cx_${name})
        add_test(NAME ${name} COMMAND test_${name} WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
        # The same tests with every arena allocation as its own block under Guard Malloc (see base/memory.h).
        add_test(NAME ${name}_guarded COMMAND test_${name} WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
        set_tests_properties(${name}_guarded PROPERTIES
            ENVIRONMENT "CX_GUARD_MEMORY=1;DYLD_INSERT_LIBRARIES=/usr/lib/libgmalloc.dylib")
    endif()
endfunction()

# Modules in dependency order: a module may include headers only from the modules it DEPENDS on.
cx_module(base)
cx_module(text DEPENDS base)
cx_module(syntax DEPENDS base)
cx_module(diff DEPENDS base)
cx_module(git DEPENDS base LIBRARIES z)
cx_module(render DEPENDS base text
    LIBRARIES "-framework CoreFoundation" "-framework CoreGraphics" "-framework CoreText")
