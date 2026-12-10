cmake_minimum_required(VERSION 3.20)
project(XmpFilter CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(FetchContent)

set(LIBXMP_VERSION 4.7.4)

set(BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(BUILD_STATIC ON CACHE BOOL "" FORCE)

FetchContent_Declare(libxmp
    URL "https://github.com/libxmp/libxmp/releases/download/libxmp-${LIBXMP_VERSION}/libxmp-lite-${LIBXMP_VERSION}.tar.gz"
    DOWNLOAD_EXTRACT_TIMESTAMP OFF
)

FetchContent_MakeAvailable(libxmp)

add_library(xmpfilter SHARED
    xmpfilter.cpp
    xmpfilter.def
)

# DirectShow filters use the .ax extension and no "lib" prefix
set_target_properties(xmpfilter PROPERTIES
    PREFIX ""
    SUFFIX ".ax"
)

target_link_libraries(xmpfilter PRIVATE
    xmp_lite_static
    strmiids
    ole32
    oleaut32
    uuid
    winmm
)

# Static-link to avoid missing libstdc++/libwinpthread DLLs error
target_link_options(xmpfilter PRIVATE
    -static -static-libgcc -static-libstdc++)
