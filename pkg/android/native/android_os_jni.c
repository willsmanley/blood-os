#include "android_os_jni.h"

#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
typedef SRWLOCK os_mutex_t;
static os_mutex_t g_bridge_lock = SRWLOCK_INIT;
static void os_lock(void) { AcquireSRWLockExclusive(&g_bridge_lock); }
static void os_unlock(void) { ReleaseSRWLockExclusive(&g_bridge_lock); }
#else
#include <pthread.h>
typedef pthread_mutex_t os_mutex_t;
static os_mutex_t g_bridge_lock = PTHREAD_MUTEX_INITIALIZER;
static void os_lock(void) { (void)pthread_mutex_lock(&g_bridge_lock); }
static void os_unlock(void) { (void)pthread_mutex_unlock(&g_bridge_lock); }
#endif

#if defined(__ANDROID__)
#include <jni.h>
#endif

static_assert(sizeof(BloodAndroidOsCallMeta) == 16, "BloodAndroidOsCallMeta must be 16 bytes");
static_assert(sizeof(BloodAndroidOsEventMeta) == 16, "BloodAndroidOsEventMeta must be 16 bytes");

// Bounded overflow buffer table for responses/events larger than caller's stack buffer.
#define OVERFLOW_SLOTS 32u
#define EVENT_QUEUE_CAP 128u
#define MAX_WIRE_FIELD_BYTES (16u * 1024u * 1024u)
// Allow full 16 MiB field payloads plus wire framing/headers/metadata.
#define MAX_FRAME_BYTES (MAX_WIRE_FIELD_BYTES + 65536u)

#define OVERFLOW_OWNER_NONE  0u
#define OVERFLOW_OWNER_CALL  1u
#define OVERFLOW_OWNER_EVENT 2u

typedef struct OverflowSlot {
    uint64_t token;
    uint8_t *data;
    uint32_t len;
    uint8_t owner;
} OverflowSlot;

typedef struct EventEntry {
    uint32_t kind;
    uint8_t *data;
    uint32_t len;
} EventEntry;

static OverflowSlot g_overflow[OVERFLOW_SLOTS];
static uint64_t g_next_token = 1u;

static EventEntry g_events[EVENT_QUEUE_CAP];
static uint32_t g_event_head = 0u;
static uint32_t g_event_count = 0u;

static uint64_t stash_overflow_locked(const uint8_t *src, uint32_t len, uint8_t owner) {
    if (!src || len == 0u || len > MAX_FRAME_BYTES) return 0u;
    uint8_t *copy = (uint8_t *)malloc((size_t)len);
    if (!copy) return 0u;
    memcpy(copy, src, (size_t)len);

    uint32_t chosen = 0u;
    bool found_empty = false;
    bool found_same_owner = false;
    uint64_t oldest_same = UINT64_MAX;
    uint64_t oldest_any = UINT64_MAX;
    uint32_t chosen_any = 0u;

    for (uint32_t i = 0u; i < OVERFLOW_SLOTS; ++i) {
        if (g_overflow[i].token == 0u) {
            chosen = i;
            found_empty = true;
            break;
        }
        if (g_overflow[i].owner == owner && g_overflow[i].token < oldest_same) {
            oldest_same = g_overflow[i].token;
            chosen = i;
            found_same_owner = true;
        }
        if (g_overflow[i].token < oldest_any) {
            oldest_any = g_overflow[i].token;
            chosen_any = i;
        }
    }
    if (!found_empty && !found_same_owner) {
        chosen = chosen_any;
    }
    if (!found_empty && g_overflow[chosen].data) {
        free(g_overflow[chosen].data);
    }
    uint64_t token = g_next_token++;
    if (token == 0u) token = g_next_token++;
    g_overflow[chosen].token = token;
    g_overflow[chosen].data = copy;
    g_overflow[chosen].len = len;
    g_overflow[chosen].owner = owner;
    return token;
}

static int32_t write_or_stash_payload(
    const uint8_t *src,
    uint32_t len,
    uint8_t owner,
    uint8_t *out_ptr,
    size_t out_cap,
    uint32_t *out_len,
    uint64_t *out_token
) {
    *out_len = len;
    *out_token = 0u;
    if (len == 0u) {
        return BLOOD_ANDROID_OS_STATUS_OK;
    }
    if (out_ptr && (size_t)len <= out_cap) {
        memcpy(out_ptr, src, (size_t)len);
        return BLOOD_ANDROID_OS_STATUS_OK;
    }
    os_lock();
    uint64_t token = stash_overflow_locked(src, len, owner);
    os_unlock();
    if (token == 0u) {
        *out_len = 0u;
        return BLOOD_ANDROID_OS_STATUS_HOST_ERROR;
    }
    *out_token = token;
    return BLOOD_ANDROID_OS_STATUS_MORE_DATA;
}

static int32_t read_i32_le(const uint8_t *p) {
    uint32_t v = (uint32_t)p[0]
        | ((uint32_t)p[1] << 8u)
        | ((uint32_t)p[2] << 16u)
        | ((uint32_t)p[3] << 24u);
    return (int32_t)v;
}

#if defined(__ANDROID__)

#define RETIRED_REFS_CAP 8u

static JavaVM *g_jvm = nullptr;
static jclass g_host_class = nullptr;
static jmethodID g_dispatch_method = nullptr;
static jmethodID g_throwable_message_method = nullptr;
static uint32_t g_active_invokes = 0u;
static jclass g_retired_host_classes[RETIRED_REFS_CAP];
static uint32_t g_retired_count = 0u;

static void clear_jni_exception(JNIEnv *env) {
    if (env && (*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
    }
}

static JNIEnv *acquire_env(JavaVM *vm, bool *did_attach) {
    *did_attach = false;
    if (!vm) return nullptr;
    JNIEnv *env = nullptr;
    jint rc = (*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6);
    if (rc == JNI_OK && env) return env;
    if (rc == JNI_EDETACHED) {
        if ((*vm)->AttachCurrentThread(vm, &env, nullptr) == JNI_OK && env) {
            *did_attach = true;
            return env;
        }
    }
    return nullptr;
}

static void release_env(JavaVM *vm, bool did_attach) {
    if (did_attach && vm) {
        (*vm)->DetachCurrentThread(vm);
    }
}

static void drain_retired_refs(JNIEnv *env) {
    jclass to_delete[RETIRED_REFS_CAP];
    uint32_t n = 0u;
    os_lock();
    if (g_active_invokes == 0u && g_retired_count > 0u) {
        n = g_retired_count;
        for (uint32_t i = 0u; i < n; ++i) {
            to_delete[i] = g_retired_host_classes[i];
            g_retired_host_classes[i] = nullptr;
        }
        g_retired_count = 0u;
    }
    os_unlock();
    for (uint32_t i = 0u; i < n; ++i) {
        if (to_delete[i]) {
            (*env)->DeleteGlobalRef(env, to_delete[i]);
            clear_jni_exception(env);
        }
    }
}

static void JNICALL jni_native_push_event(
    JNIEnv *env,
    jclass cls,
    jint kind,
    jbyteArray payload
) {
    (void)cls;
    if (kind <= 0) return;
    if (!payload) {
        (void)blood_android_os_push_event((uint32_t)kind, nullptr, 0u);
        return;
    }
    jsize len = (*env)->GetArrayLength(env, payload);
    if ((*env)->ExceptionCheck(env)) {
        clear_jni_exception(env);
        return;
    }
    if (len < 0 || (uint32_t)len > MAX_FRAME_BYTES) return;
    if (len == 0) {
        (void)blood_android_os_push_event((uint32_t)kind, nullptr, 0u);
        return;
    }
    jbyte *bytes = (*env)->GetByteArrayElements(env, payload, nullptr);
    if (!bytes) {
        clear_jni_exception(env);
        return;
    }
    (void)blood_android_os_push_event((uint32_t)kind, (const uint8_t *)bytes, (size_t)len);
    (*env)->ReleaseByteArrayElements(env, payload, bytes, JNI_ABORT);
    clear_jni_exception(env);
}

static int32_t capture_pending_exception(
    JNIEnv *env,
    jmethodID throwable_msg_mid,
    uint8_t *out_ptr,
    size_t out_cap,
    BloodAndroidOsCallMeta *meta
) {
    jthrowable exc = (*env)->ExceptionOccurred(env);
    if (!exc) return BLOOD_ANDROID_OS_STATUS_OK;
    (*env)->ExceptionClear(env);

    const char *fallback = "Android host exception";
    const uint8_t *msg_bytes = (const uint8_t *)fallback;
    uint32_t msg_len = (uint32_t)strlen(fallback);
    jstring jmsg = nullptr;
    const char *utf = nullptr;

    if (throwable_msg_mid) {
        jmsg = (jstring)(*env)->CallObjectMethod(env, exc, throwable_msg_mid);
        if ((*env)->ExceptionCheck(env)) {
            (*env)->ExceptionClear(env);
            jmsg = nullptr;
        }
        if (jmsg) {
            utf = (*env)->GetStringUTFChars(env, jmsg, nullptr);
            if (!utf) {
                clear_jni_exception(env);
            } else if (utf[0] != '\0') {
                size_t n = strlen(utf);
                if (n > 4096u) n = 4096u;
                msg_bytes = (const uint8_t *)utf;
                msg_len = (uint32_t)n;
            }
        }
    }

    int32_t rc = write_or_stash_payload(
        msg_bytes,
        msg_len,
        OVERFLOW_OWNER_CALL,
        out_ptr,
        out_cap,
        &meta->payload_len,
        &meta->overflow_token
    );
    meta->status = BLOOD_ANDROID_OS_STATUS_HOST_ERROR;

    if (utf && jmsg) (*env)->ReleaseStringUTFChars(env, jmsg, utf);
    if (jmsg) (*env)->DeleteLocalRef(env, jmsg);
    (*env)->DeleteLocalRef(env, exc);
    clear_jni_exception(env);

    if (rc == BLOOD_ANDROID_OS_STATUS_MORE_DATA) {
        return BLOOD_ANDROID_OS_STATUS_MORE_DATA;
    }
    return BLOOD_ANDROID_OS_STATUS_HOST_ERROR;
}

int32_t blood_android_os_register(uint64_t java_vm) {
    if (java_vm == 0u) return JNI_ERR;
    JavaVM *vm = (JavaVM *)(uintptr_t)java_vm;
    JNIEnv *env = nullptr;
    if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK || !env) {
        return JNI_ERR;
    }

    jclass local_cls = (*env)->FindClass(env, "dev/willsmanley/blood/androidos/AndroidOsHost");
    if (!local_cls) {
        clear_jni_exception(env);
        return JNI_ERR;
    }
    jmethodID dispatch_mid = (*env)->GetStaticMethodID(env, local_cls, "dispatch", "(I[B)[B");
    if (!dispatch_mid) {
        clear_jni_exception(env);
        (*env)->DeleteLocalRef(env, local_cls);
        return JNI_ERR;
    }

    const JNINativeMethod methods[] = {
        {"nativePushEvent", "(I[B)V", (void *)jni_native_push_event},
    };
    if ((*env)->RegisterNatives(env, local_cls, methods, 1) != JNI_OK) {
        clear_jni_exception(env);
        (*env)->DeleteLocalRef(env, local_cls);
        return JNI_ERR;
    }

    jclass global_cls = (jclass)(*env)->NewGlobalRef(env, local_cls);
    (*env)->DeleteLocalRef(env, local_cls);
    if (!global_cls) {
        clear_jni_exception(env);
        return JNI_ERR;
    }

    jmethodID throwable_msg_mid = nullptr;
    jclass throwable_cls = (*env)->FindClass(env, "java/lang/Throwable");
    if (!throwable_cls) {
        clear_jni_exception(env);
    } else {
        throwable_msg_mid = (*env)->GetMethodID(env, throwable_cls, "getMessage", "()Ljava/lang/String;");
        if (!throwable_msg_mid || (*env)->ExceptionCheck(env)) {
            clear_jni_exception(env);
            throwable_msg_mid = nullptr;
        }
        (*env)->DeleteLocalRef(env, throwable_cls);
    }

    jclass old_to_delete = nullptr;
    os_lock();
    jclass prev = g_host_class;
    g_jvm = vm;
    g_host_class = global_cls;
    g_dispatch_method = dispatch_mid;
    g_throwable_message_method = throwable_msg_mid;
    if (prev) {
        if (g_active_invokes == 0u) {
            old_to_delete = prev;
        } else if (g_retired_count < RETIRED_REFS_CAP) {
            g_retired_host_classes[g_retired_count++] = prev;
        }
    }
    os_unlock();

    if (old_to_delete) {
        (*env)->DeleteGlobalRef(env, old_to_delete);
        clear_jni_exception(env);
    }
    drain_retired_refs(env);

    return JNI_VERSION_1_6;
}

uint8_t blood_android_os_is_registered(void) {
    os_lock();
    uint8_t ok = (g_jvm != nullptr && g_host_class != nullptr && g_dispatch_method != nullptr) ? 1u : 0u;
    os_unlock();
    return ok;
}

int32_t blood_android_os_invoke(
    uint32_t opcode,
    const uint8_t *req_ptr,
    size_t req_len,
    uint8_t *out_ptr,
    size_t out_cap,
    BloodAndroidOsCallMeta *meta
) {
    if (!meta) return BLOOD_ANDROID_OS_STATUS_INVALID_ARG;
    meta->status = BLOOD_ANDROID_OS_STATUS_NOT_ATTACHED;
    meta->payload_len = 0u;
    meta->overflow_token = 0u;

    if (req_len > MAX_FRAME_BYTES || (req_len > 0u && !req_ptr)) {
        meta->status = BLOOD_ANDROID_OS_STATUS_INVALID_ARG;
        return BLOOD_ANDROID_OS_STATUS_INVALID_ARG;
    }

    os_lock();
    JavaVM *vm = g_jvm;
    jclass host_cls = g_host_class;
    jmethodID dispatch_mid = g_dispatch_method;
    jmethodID throwable_msg_mid = g_throwable_message_method;
    if (!vm || !host_cls || !dispatch_mid) {
        os_unlock();
        return BLOOD_ANDROID_OS_STATUS_NOT_ATTACHED;
    }
    g_active_invokes++;
    os_unlock();

    bool did_attach = false;
    JNIEnv *env = acquire_env(vm, &did_attach);
    if (!env) {
        os_lock();
        g_active_invokes--;
        os_unlock();
        return BLOOD_ANDROID_OS_STATUS_NOT_ATTACHED;
    }

    int32_t result_rc = BLOOD_ANDROID_OS_STATUS_HOST_ERROR;
    if ((*env)->PushLocalFrame(env, 16) != JNI_OK) {
        clear_jni_exception(env);
        meta->status = BLOOD_ANDROID_OS_STATUS_HOST_ERROR;
        goto cleanup;
    }

    jbyteArray jreq = (*env)->NewByteArray(env, (jsize)req_len);
    if (!jreq) {
        result_rc = capture_pending_exception(env, throwable_msg_mid, out_ptr, out_cap, meta);
        (*env)->PopLocalFrame(env, nullptr);
        goto cleanup;
    }
    if (req_len > 0u) {
        (*env)->SetByteArrayRegion(env, jreq, 0, (jsize)req_len, (const jbyte *)req_ptr);
        if ((*env)->ExceptionCheck(env)) {
            result_rc = capture_pending_exception(env, throwable_msg_mid, out_ptr, out_cap, meta);
            (*env)->PopLocalFrame(env, nullptr);
            goto cleanup;
        }
    }

    jbyteArray jresp = (jbyteArray)(*env)->CallStaticObjectMethod(
        env,
        host_cls,
        dispatch_mid,
        (jint)opcode,
        jreq
    );
    if ((*env)->ExceptionCheck(env)) {
        result_rc = capture_pending_exception(env, throwable_msg_mid, out_ptr, out_cap, meta);
        (*env)->PopLocalFrame(env, nullptr);
        goto cleanup;
    }

    if (!jresp) {
        meta->status = BLOOD_ANDROID_OS_STATUS_HOST_ERROR;
        (*env)->PopLocalFrame(env, nullptr);
        goto cleanup;
    }

    jsize resp_len = (*env)->GetArrayLength(env, jresp);
    if ((*env)->ExceptionCheck(env) || resp_len < 4 || (uint32_t)resp_len > MAX_FRAME_BYTES) {
        clear_jni_exception(env);
        meta->status = BLOOD_ANDROID_OS_STATUS_HOST_ERROR;
        (*env)->PopLocalFrame(env, nullptr);
        goto cleanup;
    }

    jbyte *resp_bytes = (*env)->GetByteArrayElements(env, jresp, nullptr);
    if (!resp_bytes) {
        clear_jni_exception(env);
        meta->status = BLOOD_ANDROID_OS_STATUS_HOST_ERROR;
        (*env)->PopLocalFrame(env, nullptr);
        goto cleanup;
    }

    // Java response envelope: [i32_le status][payload bytes...]
    int32_t host_status = read_i32_le((const uint8_t *)resp_bytes);
    uint32_t body_len = (uint32_t)(resp_len - 4);
    const uint8_t *body_ptr = (const uint8_t *)resp_bytes + 4;

    meta->status = host_status;
    int32_t copy_rc = write_or_stash_payload(
        body_ptr,
        body_len,
        OVERFLOW_OWNER_CALL,
        out_ptr,
        out_cap,
        &meta->payload_len,
        &meta->overflow_token
    );

    (*env)->ReleaseByteArrayElements(env, jresp, resp_bytes, JNI_ABORT);
    clear_jni_exception(env);
    (*env)->PopLocalFrame(env, nullptr);

    if (copy_rc == BLOOD_ANDROID_OS_STATUS_MORE_DATA) {
        result_rc = BLOOD_ANDROID_OS_STATUS_MORE_DATA;
    } else if (copy_rc != BLOOD_ANDROID_OS_STATUS_OK) {
        meta->status = BLOOD_ANDROID_OS_STATUS_HOST_ERROR;
        result_rc = BLOOD_ANDROID_OS_STATUS_HOST_ERROR;
    } else {
        result_rc = host_status;
    }

cleanup:
    os_lock();
    g_active_invokes--;
    os_unlock();
    drain_retired_refs(env);
    release_env(vm, did_attach);
    return result_rc;
}

#else

// Non-Android host builds (used by `blood test` on Linux/macOS/Windows):
// JNI registration and dispatch report NOT_ATTACHED while the event queue,
// overflow buffer slab, and ABI checks execute natively.

int32_t blood_android_os_register(uint64_t java_vm) {
    (void)java_vm;
    return BLOOD_ANDROID_OS_STATUS_UNAVAILABLE;
}

uint8_t blood_android_os_is_registered(void) {
    return 0u;
}

int32_t blood_android_os_invoke(
    uint32_t opcode,
    const uint8_t *req_ptr,
    size_t req_len,
    uint8_t *out_ptr,
    size_t out_cap,
    BloodAndroidOsCallMeta *meta
) {
    (void)opcode;
    (void)out_ptr;
    (void)out_cap;
    (void)read_i32_le;
    if (!meta) return BLOOD_ANDROID_OS_STATUS_INVALID_ARG;
    meta->payload_len = 0u;
    meta->overflow_token = 0u;
    if (req_len > MAX_FRAME_BYTES || (req_len > 0u && !req_ptr)) {
        meta->status = BLOOD_ANDROID_OS_STATUS_INVALID_ARG;
        return BLOOD_ANDROID_OS_STATUS_INVALID_ARG;
    }
    meta->status = BLOOD_ANDROID_OS_STATUS_NOT_ATTACHED;
    return BLOOD_ANDROID_OS_STATUS_NOT_ATTACHED;
}

#endif

int32_t blood_android_os_take_overflow(
    uint64_t token,
    uint8_t *out_ptr,
    size_t out_cap
) {
    if (token == 0u || !out_ptr) return BLOOD_ANDROID_OS_STATUS_INVALID_ARG;

    uint8_t *found_data = nullptr;
    uint32_t found_len = 0u;

    os_lock();
    for (uint32_t i = 0u; i < OVERFLOW_SLOTS; ++i) {
        if (g_overflow[i].token == token) {
            if ((size_t)g_overflow[i].len > out_cap) {
                os_unlock();
                return BLOOD_ANDROID_OS_STATUS_INVALID_ARG;
            }
            found_data = g_overflow[i].data;
            found_len = g_overflow[i].len;
            g_overflow[i].token = 0u;
            g_overflow[i].data = nullptr;
            g_overflow[i].len = 0u;
            g_overflow[i].owner = OVERFLOW_OWNER_NONE;
            break;
        }
    }
    os_unlock();

    if (!found_data) return BLOOD_ANDROID_OS_STATUS_INVALID_ARG;
    if (found_len > 0u) {
        memcpy(out_ptr, found_data, (size_t)found_len);
    }
    free(found_data);
    return BLOOD_ANDROID_OS_STATUS_OK;
}

int32_t blood_android_os_push_event(
    uint32_t kind,
    const uint8_t *payload_ptr,
    size_t payload_len
) {
    if (kind == BLOOD_ANDROID_OS_EV_NONE) return BLOOD_ANDROID_OS_STATUS_INVALID_ARG;
    if (payload_len > MAX_FRAME_BYTES || (payload_len > 0u && !payload_ptr)) {
        return BLOOD_ANDROID_OS_STATUS_INVALID_ARG;
    }

    uint8_t *copy = nullptr;
    if (payload_len > 0u) {
        copy = (uint8_t *)malloc(payload_len);
        if (!copy) return BLOOD_ANDROID_OS_STATUS_HOST_ERROR;
        memcpy(copy, payload_ptr, payload_len);
    }

    os_lock();
    if (g_event_count == EVENT_QUEUE_CAP) {
        // Evict oldest event when queue is saturated so fresh state updates are never lost.
        free(g_events[g_event_head].data);
        g_events[g_event_head].data = nullptr;
        g_events[g_event_head].len = 0u;
        g_events[g_event_head].kind = BLOOD_ANDROID_OS_EV_NONE;
        g_event_head = (g_event_head + 1u) % EVENT_QUEUE_CAP;
        g_event_count--;
    }
    uint32_t tail = (g_event_head + g_event_count) % EVENT_QUEUE_CAP;
    g_events[tail].kind = kind;
    g_events[tail].data = copy;
    g_events[tail].len = (uint32_t)payload_len;
    g_event_count++;
    os_unlock();

    return BLOOD_ANDROID_OS_STATUS_OK;
}

int32_t blood_android_os_poll_event(
    uint8_t *out_ptr,
    size_t out_cap,
    BloodAndroidOsEventMeta *meta
) {
    if (!meta) return BLOOD_ANDROID_OS_STATUS_INVALID_ARG;
    meta->kind = BLOOD_ANDROID_OS_EV_NONE;
    meta->payload_len = 0u;
    meta->overflow_token = 0u;

    EventEntry entry = {0};
    os_lock();
    if (g_event_count == 0u) {
        os_unlock();
        return BLOOD_ANDROID_OS_STATUS_EMPTY;
    }
    entry = g_events[g_event_head];
    g_events[g_event_head].kind = BLOOD_ANDROID_OS_EV_NONE;
    g_events[g_event_head].data = nullptr;
    g_events[g_event_head].len = 0u;
    g_event_head = (g_event_head + 1u) % EVENT_QUEUE_CAP;
    g_event_count--;
    os_unlock();

    meta->kind = entry.kind;
    int32_t rc = write_or_stash_payload(
        entry.data,
        entry.len,
        OVERFLOW_OWNER_EVENT,
        out_ptr,
        out_cap,
        &meta->payload_len,
        &meta->overflow_token
    );
    free(entry.data);
    return rc;
}

void blood_android_os_clear_events(void) {
    os_lock();
    for (uint32_t i = 0u; i < g_event_count; ++i) {
        uint32_t idx = (g_event_head + i) % EVENT_QUEUE_CAP;
        free(g_events[idx].data);
        g_events[idx].data = nullptr;
        g_events[idx].len = 0u;
        g_events[idx].kind = BLOOD_ANDROID_OS_EV_NONE;
    }
    g_event_head = 0u;
    g_event_count = 0u;
    // Only reclaim overflow buffers belonging to events; leave concurrent call overflows intact.
    for (uint32_t i = 0u; i < OVERFLOW_SLOTS; ++i) {
        if (g_overflow[i].owner == OVERFLOW_OWNER_EVENT) {
            free(g_overflow[i].data);
            g_overflow[i].data = nullptr;
            g_overflow[i].len = 0u;
            g_overflow[i].token = 0u;
            g_overflow[i].owner = OVERFLOW_OWNER_NONE;
        }
    }
    os_unlock();
}

uint32_t blood_android_os_abi_version(void) {
    return BLOOD_ANDROID_OS_ABI_VERSION;
}

void blood_android_os_struct_sizes(uint32_t *call_meta_size, uint32_t *event_meta_size) {
    if (call_meta_size) *call_meta_size = (uint32_t)sizeof(BloodAndroidOsCallMeta);
    if (event_meta_size) *event_meta_size = (uint32_t)sizeof(BloodAndroidOsEventMeta);
}
