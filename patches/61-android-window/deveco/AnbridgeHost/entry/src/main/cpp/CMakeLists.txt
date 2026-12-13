cmake_minimum_required(VERSION 3.5.0)
project(AnbridgeHost)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(DEFINED PACKAGE_FIND_FILE)
    include(${PACKAGE_FIND_FILE})
endif()

include_directories(${NATIVERENDER_ROOT_PATH}
                    ${NATIVERENDER_ROOT_PATH}/include)

add_library(anbridge SHARED
    napi_init.cpp
    anbridge_renderer.cpp)

# OHOS NDK libs: napi, XComponent (ace_napi), EGL/GLES, native window.
find_library(hilog-lib hilog_ndk.z)
target_link_libraries(anbridge PUBLIC
    libace_napi.z.so
    libace_ndk.z.so
    libnative_window.so
    libEGL.so
    libGLESv3.so
    libpthread.so
    ${hilog-lib})
