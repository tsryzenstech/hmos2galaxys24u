/*
 * platform_shim.cpp: the few libbinder_ndk/libnativewindow functions hmos-camera needs that the NDK's stub
 * libraries do not export (service manager, thread pool, VINTF stability, a buffer's native handle). The
 * phone's libraries have them; they are looked up at run time.
 *
 * License: Apache-2.0
 */
#include <android/binder_ibinder.h>
#include <android/hardware_buffer.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>

static void *sym(const char *lib, const char *name)
{
    void *h = dlopen(lib, RTLD_NOW | RTLD_NOLOAD);
    if (!h)
        h = dlopen(lib, RTLD_NOW);
    void *p = h ? dlsym(h, name) : nullptr;
    if (!p) {
        fprintf(stderr, "hmos-camera: %s has no %s\n", lib, name);
        abort();
    }
    return p;
}

#define SHIM(lib, ret, name, params, args)                                         \
    ret name params                                                                \
    {                                                                              \
        static auto fn = reinterpret_cast<ret(*) params>(sym(lib, #name));         \
        return fn args;                                                            \
    }

extern "C" {
struct hmos_native_handle;
SHIM("libbinder_ndk.so", void, AIBinder_markVintfStability, (AIBinder * b), (b))
SHIM("libbinder_ndk.so", AIBinder *, AServiceManager_checkService, (const char *n), (n))
SHIM("libbinder_ndk.so", AIBinder *, AServiceManager_waitForService, (const char *n), (n))
SHIM("libbinder_ndk.so", binder_exception_t, AServiceManager_addService, (AIBinder * b, const char *n), (b, n))
SHIM("libbinder_ndk.so", bool, ABinderProcess_setThreadPoolMaxThreadCount, (uint32_t n), (n))
SHIM("libbinder_ndk.so", void, ABinderProcess_startThreadPool, (), ())
SHIM("libnativewindow.so", const hmos_native_handle *, AHardwareBuffer_getNativeHandle, (const AHardwareBuffer *b), (b))
}
