cmake_minimum_required(VERSION 3.20)

# CMake initializes Apple deployment defaults during the first project() call.
# Explicit settings and toolchains retain ownership of their target platform.
if (CMAKE_HOST_APPLE AND (NOT CMAKE_SYSTEM_NAME OR CMAKE_SYSTEM_NAME STREQUAL "Darwin")
        AND NOT CMAKE_TOOLCHAIN_FILE AND "$ENV{CMAKE_TOOLCHAIN_FILE}" STREQUAL ""
        AND NOT DEFINED CMAKE_OSX_DEPLOYMENT_TARGET AND "$ENV{MACOSX_DEPLOYMENT_TARGET}" STREQUAL "")
    set(CMAKE_OSX_DEPLOYMENT_TARGET "12.0" CACHE STRING "Minimum macOS deployment target")
endif ()

project(device_io VERSION 0.1.0 LANGUAGES NONE)

include("${CMAKE_CURRENT_SOURCE_DIR}/HuxerUIProject.cmake")

file(GLOB_RECURSE LIBRARY_SOURCE_FILES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cc"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cxx"
)
if (ANDROID)
    file(GLOB_RECURSE LIBRARY_ANDROID_SOURCE_FILES CONFIGURE_DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/android/src/main/cpp/*.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/android/src/main/cpp/*.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/android/src/main/cpp/*.cxx"
    )
    list(APPEND LIBRARY_SOURCE_FILES ${LIBRARY_ANDROID_SOURCE_FILES})
endif ()
if (WIN32)
    file(GLOB_RECURSE LIBRARY_WINDOWS_SOURCE_FILES CONFIGURE_DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/windows/src/*.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/windows/src/*.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/windows/src/*.cxx"
    )
    list(APPEND LIBRARY_SOURCE_FILES ${LIBRARY_WINDOWS_SOURCE_FILES})
endif ()
if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    file(GLOB_RECURSE LIBRARY_LINUX_SOURCE_FILES CONFIGURE_DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/linux/src/*.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/linux/src/*.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/linux/src/*.cxx"
    )
    list(APPEND LIBRARY_SOURCE_FILES ${LIBRARY_LINUX_SOURCE_FILES})
endif ()
if (APPLE AND NOT IOS)
    file(GLOB_RECURSE LIBRARY_MACOS_SOURCE_FILES CONFIGURE_DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/macos/src/*.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/macos/src/*.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/macos/src/*.cxx"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/macos/src/*.mm"
    )
    list(APPEND LIBRARY_SOURCE_FILES ${LIBRARY_MACOS_SOURCE_FILES})
elseif (IOS)
    file(GLOB_RECURSE LIBRARY_IOS_SOURCE_FILES CONFIGURE_DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/ios/src/*.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/ios/src/*.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/ios/src/*.cxx"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/ios/src/*.mm"
    )
    list(APPEND LIBRARY_SOURCE_FILES ${LIBRARY_IOS_SOURCE_FILES})
endif ()
if (EMSCRIPTEN)
    file(GLOB_RECURSE LIBRARY_WEB_SOURCE_FILES CONFIGURE_DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/web/src/*.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/web/src/*.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/web/src/*.cxx"
    )
    list(APPEND LIBRARY_SOURCE_FILES ${LIBRARY_WEB_SOURCE_FILES})
endif ()

huxerui_add_library(huxerui_deviceio
        SOURCES
            ${LIBRARY_SOURCE_FILES}
        PUBLIC_INCLUDES
            "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
            "$<INSTALL_INTERFACE:include>"
)

add_library(HuxerUI::DeviceIO ALIAS huxerui_deviceio)

huxerui_add_resources(huxerui_deviceio
        ROOT resources
        NAMESPACE huxerui_deviceio
)

if (HUXERUI_LIBRARY_GRAPH_ONLY)
    return()
endif ()

if (ANDROID OR WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Linux" OR (APPLE AND NOT IOS))
    enable_language(C)
    find_package(Threads REQUIRED)
    target_compile_definitions(huxerui_deviceio PRIVATE DEVICEIO_USB_BACKEND)
    set(DEVICEIO_LIBUSB_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/libusb")
    target_include_directories(huxerui_deviceio SYSTEM PRIVATE
            "${DEVICEIO_LIBUSB_ROOT}"
            "${DEVICEIO_LIBUSB_ROOT}/libusb"
    )
    target_sources(huxerui_deviceio PRIVATE
            "${DEVICEIO_LIBUSB_ROOT}/libusb/core.c"
            "${DEVICEIO_LIBUSB_ROOT}/libusb/descriptor.c"
            "${DEVICEIO_LIBUSB_ROOT}/libusb/hotplug.c"
            "${DEVICEIO_LIBUSB_ROOT}/libusb/io.c"
            "${DEVICEIO_LIBUSB_ROOT}/libusb/strerror.c"
            "${DEVICEIO_LIBUSB_ROOT}/libusb/sync.c"
    )
    target_link_libraries(huxerui_deviceio PRIVATE Threads::Threads)

    set(DEVICEIO_LIBUSB_OS "${DEVICEIO_LIBUSB_ROOT}/libusb/os")
    if (WIN32)
        target_sources(huxerui_deviceio PRIVATE
                "${DEVICEIO_LIBUSB_OS}/events_windows.c"
                "${DEVICEIO_LIBUSB_OS}/threads_windows.c"
                "${DEVICEIO_LIBUSB_OS}/windows_common.c"
                "${DEVICEIO_LIBUSB_OS}/windows_hotplug.c"
                "${DEVICEIO_LIBUSB_OS}/windows_usbdk.c"
                "${DEVICEIO_LIBUSB_OS}/windows_winusb.c"
        )
        target_link_libraries(huxerui_deviceio PRIVATE advapi32 cfgmgr32 ole32 setupapi)
    else ()
        target_sources(huxerui_deviceio PRIVATE
                "${DEVICEIO_LIBUSB_OS}/events_posix.c"
                "${DEVICEIO_LIBUSB_OS}/threads_posix.c"
        )
        if (APPLE)
            target_sources(huxerui_deviceio PRIVATE "${DEVICEIO_LIBUSB_OS}/darwin_usb.c")
            find_library(DEVICEIO_IOKIT IOKit REQUIRED)
            find_library(DEVICEIO_COREFOUNDATION CoreFoundation REQUIRED)
            find_library(DEVICEIO_SECURITY Security REQUIRED)
            target_link_libraries(huxerui_deviceio PRIVATE
                    "${DEVICEIO_IOKIT}" "${DEVICEIO_COREFOUNDATION}" "${DEVICEIO_SECURITY}"
            )
        else ()
            target_sources(huxerui_deviceio PRIVATE
                    "${DEVICEIO_LIBUSB_OS}/linux_usbfs.c"
                    "${DEVICEIO_LIBUSB_OS}/linux_netlink.c"
            )
            if (ANDROID)
                target_link_libraries(huxerui_deviceio PRIVATE log)
            endif ()
        endif ()
    endif ()
endif ()
