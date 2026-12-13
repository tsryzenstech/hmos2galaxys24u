/*
 * sensor_stub.cpp: an empty android.frameworks.sensorservice.ISensorManager/default for Samsung's camera HAL.
 *
 * The HAL's configure_streams waits (AServiceManager_waitForService, forever) for that service, which One UI's
 * SensorService serves from inside system_server; system_server does not run in a session (2026-12-06:
 * "Waited one second for android.frameworks.sensorservice.ISensorManager/default" every second, the guest's
 * CommitStreams timed out). This one says there is no sensor: getSensorList gives an empty list, the rest
 * RESULT_NOT_EXIST, so the HAL (libsensorndkbridge) goes on without gyro/accelerometer data. It is added only
 * when nobody serves the name; the service ends with this process (hmos-host stops it with the session).
 *
 * The interface is the frozen android.frameworks.sensorservice V1 (AOSP aidl_api/.../1): transaction codes
 * in declaration order from FIRST_CALL_TRANSACTION.
 *
 * License: Apache-2.0
 */
#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <string.h>

extern "C" {
AIBinder *AServiceManager_checkService(const char *instance);
binder_exception_t AServiceManager_addService(AIBinder *binder, const char *instance);
void AIBinder_markVintfStability(AIBinder *binder);
}

namespace hmoscam {
void log_line(const char *fmt, ...);

namespace {
const char kDescriptor[] = "android.frameworks.sensorservice.ISensorManager";
const char kInstance[] = "android.frameworks.sensorservice.ISensorManager/default";
const char kHash[] = "514f08f7a595501066b94e5de878d240b4d49456";
enum : transaction_code_t {
    CREATE_ASHMEM_DIRECT_CHANNEL = FIRST_CALL_TRANSACTION,
    CREATE_EVENT_QUEUE,
    CREATE_GRALLOC_DIRECT_CHANNEL,
    GET_DEFAULT_SENSOR,
    GET_SENSOR_LIST,
    GET_INTERFACE_HASH = 0x00fffffd,
    GET_INTERFACE_VERSION = 0x00fffffe,
};
const int32_t RESULT_NOT_EXIST = 1;

void *on_create(void *) { return nullptr; }
void on_destroy(void *) {}

binder_status_t write_ok(AParcel *out)
{
    AStatus *ok = AStatus_newOk();
    binder_status_t st = AParcel_writeStatusHeader(out, ok);
    AStatus_delete(ok);
    return st;
}

binder_status_t on_transact(AIBinder *, transaction_code_t code, const AParcel *, AParcel *out)
{
    binder_status_t st;
    switch (code) {
    case GET_SENSOR_LIST: /* SensorInfo[]: no sensor */
        if ((st = write_ok(out)) != STATUS_OK)
            return st;
        return AParcel_writeInt32(out, 0);
    case GET_INTERFACE_VERSION:
        if ((st = write_ok(out)) != STATUS_OK)
            return st;
        return AParcel_writeInt32(out, 1);
    case GET_INTERFACE_HASH:
        if ((st = write_ok(out)) != STATUS_OK)
            return st;
        return AParcel_writeString(out, kHash, sizeof(kHash) - 1);
    case CREATE_ASHMEM_DIRECT_CHANNEL:
    case CREATE_EVENT_QUEUE:
    case CREATE_GRALLOC_DIRECT_CHANNEL:
    case GET_DEFAULT_SENSOR: {
        AStatus *e = AStatus_fromServiceSpecificError(RESULT_NOT_EXIST);
        st = AParcel_writeStatusHeader(out, e);
        AStatus_delete(e);
        return st;
    }
    default:
        return STATUS_UNKNOWN_TRANSACTION;
    }
}
} // namespace

void sensor_stub_start()
{
    if (AIBinder *have = AServiceManager_checkService(kInstance)) {
        AIBinder_decStrong(have);
        return; /* One UI's SensorService (or an earlier stub) serves it */
    }
    static AIBinder_Class *cls = AIBinder_Class_define(kDescriptor, on_create, on_destroy, on_transact);
    static AIBinder *b = nullptr;
    if (!b) {
        b = AIBinder_new(cls, nullptr);
        AIBinder_markVintfStability(b);
    }
    binder_exception_t e = AServiceManager_addService(b, kInstance);
    if (e == EX_NONE)
        log_line("no SensorService (system_server is stopped): an empty %s for the camera HAL", kInstance);
    else
        log_line("%s not added (exception %d): the camera HAL may wait for it", kInstance, (int)e);
}
} // namespace hmoscam
