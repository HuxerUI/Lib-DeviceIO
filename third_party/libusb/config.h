#pragma once

#if defined(__ANDROID__)
#include "android/config.h"
#elif defined(_MSC_VER)
#include "msvc/config.h"
#define LIBUSB_WINDOWS_HOTPLUG 1
#elif defined(_WIN32)
#define PLATFORM_WINDOWS 1
#define LIBUSB_WINDOWS_HOTPLUG 1
#define DEFAULT_VISIBILITY
#define ENABLE_LOGGING 1
#define PRINTF_FORMAT(a, b) __attribute__((format(printf, a, b)))
#else
#define DEFAULT_VISIBILITY __attribute__((visibility("default")))
#define ENABLE_LOGGING 1
#define PLATFORM_POSIX 1
#define PRINTF_FORMAT(a, b) __attribute__((format(printf, a, b)))
#define HAVE_SYS_TIME_H 1
#define HAVE_NFDS_T 1
#if defined(__APPLE__)
#define HAVE_PTHREAD_THREADID_NP 1
#if __has_include(<IOKit/usb/IOUSBHostFamilyDefinitions.h>)
#define HAVE_IOKIT_USB_IOUSBHOSTFAMILYDEFINITIONS_H 1
#endif
#else
#define _GNU_SOURCE 1
#define HAVE_ASM_TYPES_H 1
#define HAVE_CLOCK_GETTIME 1
#define HAVE_PIPE2 1
#define HAVE_EVENTFD 1
#define HAVE_TIMERFD 1
#define HAVE_PTHREAD_CONDATTR_SETCLOCK 1
#define HAVE_PTHREAD_SETNAME_NP 1
#endif
#endif
