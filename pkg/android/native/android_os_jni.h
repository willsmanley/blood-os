#ifndef BLOOD_ANDROID_OS_JNI_H
#define BLOOD_ANDROID_OS_JNI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Binary wire protocol version shared by Blood, C23 JNI glue, and Java host shims.
#define BLOOD_ANDROID_OS_ABI_VERSION 1u

// Bridge status codes returned in BloodAndroidOsCallMeta.status and invoke() return values.
#define BLOOD_ANDROID_OS_STATUS_OK                 0
#define BLOOD_ANDROID_OS_STATUS_NOT_ATTACHED      -1
#define BLOOD_ANDROID_OS_STATUS_PERMISSION_DENIED -2
#define BLOOD_ANDROID_OS_STATUS_UNAVAILABLE       -3
#define BLOOD_ANDROID_OS_STATUS_INVALID_ARG       -4
#define BLOOD_ANDROID_OS_STATUS_CANCELLED         -5
#define BLOOD_ANDROID_OS_STATUS_HOST_ERROR        -6
#define BLOOD_ANDROID_OS_STATUS_AUTH_FAILED       -7
#define BLOOD_ANDROID_OS_STATUS_MORE_DATA          1
#define BLOOD_ANDROID_OS_STATUS_EMPTY              2

// Asynchronous host event kinds delivered via AndroidOsHost.nativePushEvent().
#define BLOOD_ANDROID_OS_EV_NONE              0u
#define BLOOD_ANDROID_OS_EV_NOTIFICATION_TAP  1u
#define BLOOD_ANDROID_OS_EV_PERMISSION_RESULT 2u
#define BLOOD_ANDROID_OS_EV_PHOTO_PICKED      3u
#define BLOOD_ANDROID_OS_EV_CALL_STATE        4u
#define BLOOD_ANDROID_OS_EV_CALL_AUDIO        5u
#define BLOOD_ANDROID_OS_EV_CALL_REMOVED      6u
#define BLOOD_ANDROID_OS_EV_FILE_PICKED       7u

// Exact C ABI metadata returned by blood_android_os_invoke().
typedef struct BloodAndroidOsCallMeta {
    int32_t status;
    uint32_t payload_len;
    uint64_t overflow_token;
} BloodAndroidOsCallMeta;

// Exact C ABI metadata returned by blood_android_os_poll_event().
typedef struct BloodAndroidOsEventMeta {
    uint32_t kind;
    uint32_t payload_len;
    uint64_t overflow_token;
} BloodAndroidOsEventMeta;

#if defined(__GNUC__) || defined(__clang__)
#define BLOOD_ANDROID_OS_API __attribute__((visibility("default")))
#else
#define BLOOD_ANDROID_OS_API
#endif

// Registers JavaVM* and caches dev/willsmanley/blood/androidos/AndroidOsHost.
// Call from JNI_OnLoad (returns JNI_VERSION_1_6 on Android, or JNI_ERR / negative on failure).
BLOOD_ANDROID_OS_API int32_t blood_android_os_register(uint64_t java_vm);

// Returns 1 when JavaVM and AndroidOsHost are registered, 0 otherwise.
uint8_t blood_android_os_is_registered(void);

// Invokes AndroidOsHost.dispatch(opcode, req) synchronously.
// On success: writes up to out_cap bytes to out_ptr; if full payload exceeds out_cap,
// retains a one-shot overflow buffer referenced by meta->overflow_token and returns
// BLOOD_ANDROID_OS_STATUS_MORE_DATA with meta->payload_len = full payload length.
int32_t blood_android_os_invoke(
    uint32_t opcode,
    const uint8_t *req_ptr,
    size_t req_len,
    uint8_t *out_ptr,
    size_t out_cap,
    BloodAndroidOsCallMeta *meta
);

// Copies and frees a retained overflow buffer produced by invoke() or poll_event().
int32_t blood_android_os_take_overflow(
    uint64_t token,
    uint8_t *out_ptr,
    size_t out_cap
);

// Polls the next queued asynchronous Android host event (FIFO).
// Returns BLOOD_ANDROID_OS_STATUS_OK, BLOOD_ANDROID_OS_STATUS_MORE_DATA, or
// BLOOD_ANDROID_OS_STATUS_EMPTY when no events are queued.
int32_t blood_android_os_poll_event(
    uint8_t *out_ptr,
    size_t out_cap,
    BloodAndroidOsEventMeta *meta
);

// Enqueues a host event into the bounded FIFO queue (called by JNI nativePushEvent and tests).
int32_t blood_android_os_push_event(
    uint32_t kind,
    const uint8_t *payload_ptr,
    size_t payload_len
);

// Drops all queued asynchronous events (useful for lifecycle reset and tests).
void blood_android_os_clear_events(void);

// Returns BLOOD_ANDROID_OS_ABI_VERSION.
uint32_t blood_android_os_abi_version(void);

// Writes sizeof(BloodAndroidOsCallMeta) and sizeof(BloodAndroidOsEventMeta) for ABI checks.
void blood_android_os_struct_sizes(uint32_t *call_meta_size, uint32_t *event_meta_size);

#ifdef __cplusplus
}
#endif

#endif // BLOOD_ANDROID_OS_JNI_H
