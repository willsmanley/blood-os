#define _POSIX_C_SOURCE 200809L

#include "linux_os_shim.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(__linux__)
#include <dlfcn.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

static_assert(sizeof(BloodLinuxOsCallMeta) == 16, "BloodLinuxOsCallMeta must be 16 bytes");

#define OVERFLOW_SLOTS 32u
#define MAX_WIRE_FIELD_BYTES (16u * 1024u * 1024u)
#define MAX_FRAME_BYTES (MAX_WIRE_FIELD_BYTES + 65536u)

typedef struct OverflowSlot {
    uint64_t token;
    uint8_t *data;
    uint32_t len;
} OverflowSlot;

static OverflowSlot g_overflow[OVERFLOW_SLOTS];
static uint64_t g_next_token = 1u;

#if defined(__linux__)
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static void shim_lock(void) { (void)pthread_mutex_lock(&g_lock); }
static void shim_unlock(void) { (void)pthread_mutex_unlock(&g_lock); }
#else
static void shim_lock(void) {}
static void shim_unlock(void) {}
#endif

// ============================================================================
// Overflow slab & binary wire helpers
// ============================================================================

static uint64_t stash_overflow_locked(const uint8_t *src, uint32_t len) {
    if (!src || len == 0u || len > MAX_FRAME_BYTES) return 0u;
    uint8_t *copy = (uint8_t *)malloc((size_t)len);
    if (!copy) return 0u;
    memcpy(copy, src, (size_t)len);

    uint32_t chosen = 0u;
    bool found_empty = false;
    uint64_t oldest = UINT64_MAX;
    for (uint32_t i = 0u; i < OVERFLOW_SLOTS; ++i) {
        if (g_overflow[i].token == 0u) {
            chosen = i;
            found_empty = true;
            break;
        }
        if (g_overflow[i].token < oldest) {
            oldest = g_overflow[i].token;
            chosen = i;
        }
    }
    if (!found_empty && g_overflow[chosen].data) {
        free(g_overflow[chosen].data);
    }
    uint64_t token = g_next_token++;
    if (token == 0u) token = g_next_token++;
    g_overflow[chosen].token = token;
    g_overflow[chosen].data = copy;
    g_overflow[chosen].len = len;
    return token;
}

static int32_t finish_response(
    int32_t status,
    const uint8_t *body,
    uint32_t body_len,
    uint8_t *out_ptr,
    size_t out_cap,
    BloodLinuxOsCallMeta *meta
) {
    meta->status = status;
    meta->payload_len = body_len;
    meta->overflow_token = 0u;
    if (body_len == 0u) {
        return status;
    }
    if (out_ptr && (size_t)body_len <= out_cap) {
        memcpy(out_ptr, body, (size_t)body_len);
        return status;
    }
    shim_lock();
    uint64_t token = stash_overflow_locked(body, body_len);
    shim_unlock();
    if (token == 0u) {
        meta->status = BLOOD_LINUX_OS_STATUS_HOST_ERROR;
        meta->payload_len = 0u;
        return BLOOD_LINUX_OS_STATUS_HOST_ERROR;
    }
    meta->overflow_token = token;
    return BLOOD_LINUX_OS_STATUS_MORE_DATA;
}

static int32_t finish_error(
    int32_t status,
    const char *msg,
    uint8_t *out_ptr,
    size_t out_cap,
    BloodLinuxOsCallMeta *meta
) {
    const uint8_t *p = (msg && msg[0] != '\0') ? (const uint8_t *)msg : nullptr;
    uint32_t len = p ? (uint32_t)strlen(msg) : 0u;
    return finish_response(status, p, len, out_ptr, out_cap, meta);
}

typedef struct WireBuf {
    uint8_t *data;
    size_t len;
    size_t cap;
    bool oom;
} WireBuf;

static void wb_free(WireBuf *wb) {
    free(wb->data);
    wb->data = nullptr;
    wb->len = 0u;
    wb->cap = 0u;
}

static bool wb_reserve(WireBuf *wb, size_t extra) {
    if (wb->oom) return false;
    if (extra > MAX_FRAME_BYTES || wb->len > MAX_FRAME_BYTES - extra) {
        wb->oom = true;
        return false;
    }
    size_t need = wb->len + extra;
    if (need <= wb->cap) return true;
    size_t next = wb->cap == 0u ? 64u : wb->cap * 2u;
    while (next < need) next *= 2u;
    uint8_t *p = (uint8_t *)realloc(wb->data, next);
    if (!p) {
        wb->oom = true;
        return false;
    }
    wb->data = p;
    wb->cap = next;
    return true;
}

static void wb_u8(WireBuf *wb, uint8_t v) {
    if (!wb_reserve(wb, 1u)) return;
    wb->data[wb->len++] = v;
}

static void wb_bool(WireBuf *wb, bool v) {
    wb_u8(wb, v ? 1u : 0u);
}

static void wb_u32(WireBuf *wb, uint32_t v) {
    if (!wb_reserve(wb, 4u)) return;
    wb->data[wb->len++] = (uint8_t)(v & 0xFFu);
    wb->data[wb->len++] = (uint8_t)((v >> 8u) & 0xFFu);
    wb->data[wb->len++] = (uint8_t)((v >> 16u) & 0xFFu);
    wb->data[wb->len++] = (uint8_t)((v >> 24u) & 0xFFu);
}

static void wb_u64(WireBuf *wb, uint64_t v) {
    if (!wb_reserve(wb, 8u)) return;
    for (unsigned s = 0u; s < 64u; s += 8u) {
        wb->data[wb->len++] = (uint8_t)((v >> s) & 0xFFu);
    }
}

static void wb_bytes(WireBuf *wb, const uint8_t *src, size_t n) {
    if (n > MAX_WIRE_FIELD_BYTES) {
        wb->oom = true;
        return;
    }
    wb_u32(wb, (uint32_t)n);
    if (n == 0u) return;
    if (!wb_reserve(wb, n)) return;
    memcpy(wb->data + wb->len, src, n);
    wb->len += n;
}

static void wb_str(WireBuf *wb, const char *s) {
    if (!s) {
        wb_u32(wb, 0u);
        return;
    }
    wb_bytes(wb, (const uint8_t *)s, strlen(s));
}

typedef struct WireCursor {
    const uint8_t *src;
    size_t len;
    size_t pos;
} WireCursor;

static bool wc_u8(WireCursor *c, uint8_t *out) {
    if (c->pos >= c->len) return false;
    *out = c->src[c->pos++];
    return true;
}

static bool wc_bool(WireCursor *c, bool *out) {
    uint8_t b = 0u;
    if (!wc_u8(c, &b) || (b != 0u && b != 1u)) return false;
    *out = (b == 1u);
    return true;
}

static bool wc_u32(WireCursor *c, uint32_t *out) {
    if (c->len - c->pos < 4u) return false;
    const uint8_t *p = c->src + c->pos;
    *out = (uint32_t)p[0]
        | ((uint32_t)p[1] << 8u)
        | ((uint32_t)p[2] << 16u)
        | ((uint32_t)p[3] << 24u);
    c->pos += 4u;
    return true;
}

static bool wc_i32(WireCursor *c, int32_t *out) {
    uint32_t v = 0u;
    if (!wc_u32(c, &v)) return false;
    *out = (int32_t)v;
    return true;
}

static bool wc_bytes_view(WireCursor *c, const uint8_t **ptr_out, uint32_t *len_out) {
    uint32_t n = 0u;
    if (!wc_u32(c, &n)) return false;
    if (n > MAX_WIRE_FIELD_BYTES || (size_t)n > c->len - c->pos) return false;
    *ptr_out = c->src + c->pos;
    *len_out = n;
    c->pos += (size_t)n;
    return true;
}

// Rejects embedded NUL bytes so C strings can never be silently truncated.
static char *wc_str_dup(WireCursor *c) {
    const uint8_t *p = nullptr;
    uint32_t n = 0u;
    if (!wc_bytes_view(c, &p, &n)) return nullptr;
    if (n > 0u && memchr(p, '\0', (size_t)n) != nullptr) return nullptr;
    char *s = (char *)malloc((size_t)n + 1u);
    if (!s) return nullptr;
    if (n > 0u) memcpy(s, p, (size_t)n);
    s[n] = '\0';
    return s;
}

static bool wc_finished(const WireCursor *c) {
    return c->pos == c->len;
}

#if defined(__linux__)

// ============================================================================
// Dynamic libdbus-1.so.3 loader (zero distro-specific header or link coupling)
// ============================================================================

#define DBUS_BUS_SESSION 0
#define DBUS_TYPE_INVALID 0
#define DBUS_TYPE_BYTE ((int)'y')
#define DBUS_TYPE_BOOLEAN ((int)'b')
#define DBUS_TYPE_INT32 ((int)'i')
#define DBUS_TYPE_UINT32 ((int)'u')
#define DBUS_TYPE_STRING ((int)'s')
#define DBUS_TYPE_OBJECT_PATH ((int)'o')
#define DBUS_TYPE_ARRAY ((int)'a')
#define DBUS_TYPE_STRUCT ((int)'r')
#define DBUS_TYPE_VARIANT ((int)'v')
#define DBUS_TYPE_DICT_ENTRY ((int)'e')

typedef uint32_t dbus_bool_t;
typedef struct DBusConnection DBusConnection;
typedef struct DBusMessage DBusMessage;

typedef struct DBusErrorCompat {
    const char *name;
    const char *message;
    unsigned int dummy1 : 1;
    unsigned int dummy2 : 1;
    unsigned int dummy3 : 1;
    unsigned int dummy4 : 1;
    unsigned int dummy5 : 1;
    void *padding1;
    uint64_t extra_pad[8];
} DBusErrorCompat;

typedef struct DBusMessageIterCompat {
    void *dummy1;
    void *dummy2;
    uint32_t dummy3;
    int dummy4;
    int dummy5;
    int dummy6;
    int dummy7;
    int dummy8;
    int dummy9;
    int dummy10;
    int dummy11;
    int pad1;
    void *pad2;
    void *pad3;
    uint64_t extra_pad[16];
} DBusMessageIterCompat;

typedef struct DbusApi {
    bool initialized;
    bool available;
    void *handle;
    DBusConnection *cached_session_bus;
    void (*error_init)(DBusErrorCompat *);
    void (*error_free)(DBusErrorCompat *);
    dbus_bool_t (*error_is_set)(const DBusErrorCompat *);
    DBusConnection *(*bus_get)(int, DBusErrorCompat *);
    void (*connection_unref)(DBusConnection *);
    DBusMessage *(*message_new_method_call)(const char *, const char *, const char *, const char *);
    void (*message_unref)(DBusMessage *);
    DBusMessage *(*connection_send_with_reply_and_block)(DBusConnection *, DBusMessage *, int, DBusErrorCompat *);
    void (*message_iter_init_append)(DBusMessage *, DBusMessageIterCompat *);
    dbus_bool_t (*message_iter_append_basic)(DBusMessageIterCompat *, int, const void *);
    dbus_bool_t (*message_iter_open_container)(DBusMessageIterCompat *, int, const char *, DBusMessageIterCompat *);
    dbus_bool_t (*message_iter_close_container)(DBusMessageIterCompat *, DBusMessageIterCompat *);
    dbus_bool_t (*message_iter_append_fixed_array)(DBusMessageIterCompat *, int, const void *, int);
    dbus_bool_t (*message_iter_init)(DBusMessage *, DBusMessageIterCompat *);
    int (*message_iter_get_arg_type)(DBusMessageIterCompat *);
    void (*message_iter_get_basic)(DBusMessageIterCompat *, void *);
    void (*message_iter_recurse)(DBusMessageIterCompat *, DBusMessageIterCompat *);
    dbus_bool_t (*message_iter_next)(DBusMessageIterCompat *);
    void (*message_iter_get_fixed_array)(DBusMessageIterCompat *, void *, int *);
} DbusApi;

static DbusApi g_dbus = {0};

static bool load_dbus_api(void) {
    shim_lock();
    if (g_dbus.initialized) {
        bool ok = g_dbus.available;
        shim_unlock();
        return ok;
    }
    g_dbus.initialized = true;
    void *h = dlopen("libdbus-1.so.3", RTLD_LAZY | RTLD_LOCAL);
    if (!h) {
        h = dlopen("libdbus-1.so", RTLD_LAZY | RTLD_LOCAL);
    }
    if (!h) {
        shim_unlock();
        return false;
    }

    // Cast through uintptr_t to satisfy strict ISO C23 -Werror.
    g_dbus.handle = h;
    g_dbus.error_init = (void (*)(DBusErrorCompat *))(uintptr_t)dlsym(h, "dbus_error_init");
    g_dbus.error_free = (void (*)(DBusErrorCompat *))(uintptr_t)dlsym(h, "dbus_error_free");
    g_dbus.error_is_set = (dbus_bool_t (*)(const DBusErrorCompat *))(uintptr_t)dlsym(h, "dbus_error_is_set");
    g_dbus.bus_get = (DBusConnection *(*)(int, DBusErrorCompat *))(uintptr_t)dlsym(h, "dbus_bus_get");
    g_dbus.connection_unref = (void (*)(DBusConnection *))(uintptr_t)dlsym(h, "dbus_connection_unref");
    g_dbus.message_new_method_call = (DBusMessage *(*)(const char *, const char *, const char *, const char *))(uintptr_t)dlsym(h, "dbus_message_new_method_call");
    g_dbus.message_unref = (void (*)(DBusMessage *))(uintptr_t)dlsym(h, "dbus_message_unref");
    g_dbus.connection_send_with_reply_and_block = (DBusMessage *(*)(DBusConnection *, DBusMessage *, int, DBusErrorCompat *))(uintptr_t)dlsym(h, "dbus_connection_send_with_reply_and_block");
    g_dbus.message_iter_init_append = (void (*)(DBusMessage *, DBusMessageIterCompat *))(uintptr_t)dlsym(h, "dbus_message_iter_init_append");
    g_dbus.message_iter_append_basic = (dbus_bool_t (*)(DBusMessageIterCompat *, int, const void *))(uintptr_t)dlsym(h, "dbus_message_iter_append_basic");
    g_dbus.message_iter_open_container = (dbus_bool_t (*)(DBusMessageIterCompat *, int, const char *, DBusMessageIterCompat *))(uintptr_t)dlsym(h, "dbus_message_iter_open_container");
    g_dbus.message_iter_close_container = (dbus_bool_t (*)(DBusMessageIterCompat *, DBusMessageIterCompat *))(uintptr_t)dlsym(h, "dbus_message_iter_close_container");
    g_dbus.message_iter_append_fixed_array = (dbus_bool_t (*)(DBusMessageIterCompat *, int, const void *, int))(uintptr_t)dlsym(h, "dbus_message_iter_append_fixed_array");
    g_dbus.message_iter_init = (dbus_bool_t (*)(DBusMessage *, DBusMessageIterCompat *))(uintptr_t)dlsym(h, "dbus_message_iter_init");
    g_dbus.message_iter_get_arg_type = (int (*)(DBusMessageIterCompat *))(uintptr_t)dlsym(h, "dbus_message_iter_get_arg_type");
    g_dbus.message_iter_get_basic = (void (*)(DBusMessageIterCompat *, void *))(uintptr_t)dlsym(h, "dbus_message_iter_get_basic");
    g_dbus.message_iter_recurse = (void (*)(DBusMessageIterCompat *, DBusMessageIterCompat *))(uintptr_t)dlsym(h, "dbus_message_iter_recurse");
    g_dbus.message_iter_next = (dbus_bool_t (*)(DBusMessageIterCompat *))(uintptr_t)dlsym(h, "dbus_message_iter_next");
    g_dbus.message_iter_get_fixed_array = (void (*)(DBusMessageIterCompat *, void *, int *))(uintptr_t)dlsym(h, "dbus_message_iter_get_fixed_array");

    g_dbus.available = g_dbus.error_init
        && g_dbus.error_free
        && g_dbus.error_is_set
        && g_dbus.bus_get
        && g_dbus.connection_unref
        && g_dbus.message_new_method_call
        && g_dbus.message_unref
        && g_dbus.connection_send_with_reply_and_block
        && g_dbus.message_iter_init_append
        && g_dbus.message_iter_append_basic
        && g_dbus.message_iter_open_container
        && g_dbus.message_iter_close_container
        && g_dbus.message_iter_append_fixed_array
        && g_dbus.message_iter_init
        && g_dbus.message_iter_get_arg_type
        && g_dbus.message_iter_get_basic
        && g_dbus.message_iter_recurse
        && g_dbus.message_iter_next
        && g_dbus.message_iter_get_fixed_array;

    bool ok = g_dbus.available;
    shim_unlock();
    return ok;
}

// Caches a single shared session bus connection to avoid leaking libdbus refcounts per call.
static DBusConnection *get_session_bus(void) {
    if (!load_dbus_api()) return nullptr;
    const char *addr = getenv("DBUS_SESSION_BUS_ADDRESS");
    if (!addr || addr[0] == '\0') return nullptr;

    shim_lock();
    if (g_dbus.cached_session_bus) {
        DBusConnection *c = g_dbus.cached_session_bus;
        shim_unlock();
        return c;
    }
    shim_unlock();

    DBusErrorCompat err = {0};
    g_dbus.error_init(&err);
    DBusConnection *conn = g_dbus.bus_get(DBUS_BUS_SESSION, &err);
    if (g_dbus.error_is_set(&err)) {
        g_dbus.error_free(&err);
        return nullptr;
    }
    if (!conn) return nullptr;

    shim_lock();
    if (!g_dbus.cached_session_bus) {
        g_dbus.cached_session_bus = conn;
    } else {
        g_dbus.connection_unref(conn);
        conn = g_dbus.cached_session_bus;
    }
    shim_unlock();
    return conn;
}

// ============================================================================
// Safe zero-shell subprocess runner (`fork` + `execvp`, SIGPIPE-safe)
// ============================================================================

static int run_cmd_capture(
    char *const argv[],
    const uint8_t *stdin_data,
    size_t stdin_len,
    uint8_t **stdout_out,
    size_t *stdout_len_out,
    size_t max_stdout
) {
    if (stdout_out) *stdout_out = nullptr;
    if (stdout_len_out) *stdout_len_out = 0u;

    int in_pipe[2] = {-1, -1};
    int out_pipe[2] = {-1, -1};
    if (stdin_data && pipe(in_pipe) != 0) return -1;
    if (stdout_out && pipe(out_pipe) != 0) {
        if (in_pipe[0] >= 0) { close(in_pipe[0]); close(in_pipe[1]); }
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        if (in_pipe[0] >= 0) { close(in_pipe[0]); close(in_pipe[1]); }
        if (out_pipe[0] >= 0) { close(out_pipe[0]); close(out_pipe[1]); }
        return -1;
    }
    if (pid == 0) {
        if (stdin_data) {
            (void)dup2(in_pipe[0], STDIN_FILENO);
            close(in_pipe[0]);
            close(in_pipe[1]);
        } else {
            int devnull = open("/dev/null", O_RDONLY);
            if (devnull >= 0) {
                (void)dup2(devnull, STDIN_FILENO);
                close(devnull);
            }
        }
        if (stdout_out) {
            (void)dup2(out_pipe[1], STDOUT_FILENO);
            close(out_pipe[0]);
            close(out_pipe[1]);
        } else {
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                (void)dup2(devnull, STDOUT_FILENO);
                close(devnull);
            }
        }
        int errnull = open("/dev/null", O_WRONLY);
        if (errnull >= 0) {
            (void)dup2(errnull, STDERR_FILENO);
            close(errnull);
        }
        execvp(argv[0], argv);
        _exit(127);
    }

    if (stdin_data) {
        close(in_pipe[0]);
        // Block SIGPIPE around pipe writes so missing/early-exiting child tools cannot kill the host.
        sigset_t pipe_set;
        sigset_t old_set;
        sigemptyset(&pipe_set);
        sigaddset(&pipe_set, SIGPIPE);
        bool masked = (pthread_sigmask(SIG_BLOCK, &pipe_set, &old_set) == 0);
        bool saw_epipe = false;

        size_t off = 0u;
        while (off < stdin_len) {
            ssize_t w = write(in_pipe[1], stdin_data + off, stdin_len - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                if (errno == EPIPE) saw_epipe = true;
                break;
            }
            off += (size_t)w;
        }
        close(in_pipe[1]);

        if (masked) {
            if (saw_epipe) {
                struct timespec zero_ts = { .tv_sec = 0, .tv_nsec = 0 };
                (void)sigtimedwait(&pipe_set, nullptr, &zero_ts);
            }
            (void)pthread_sigmask(SIG_SETMASK, &old_set, nullptr);
        }
    }

    uint8_t *buf = nullptr;
    size_t len = 0u;
    size_t cap = 0u;
    bool read_oom = false;
    if (stdout_out) {
        close(out_pipe[1]);
        uint8_t chunk[4096];
        for (;;) {
            ssize_t n = read(out_pipe[0], chunk, sizeof(chunk));
            if (n < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (n == 0) break;
            if (read_oom || len >= max_stdout) continue;
            size_t take = (size_t)n;
            if (take > max_stdout - len) take = max_stdout - len;
            if (len + take + 1u > cap) {
                size_t next = cap == 0u ? 4096u : cap * 2u;
                while (next < len + take + 1u) next *= 2u;
                uint8_t *grown = (uint8_t *)realloc(buf, next);
                if (!grown) {
                    read_oom = true;
                    continue;
                }
                buf = grown;
                cap = next;
            }
            memcpy(buf + len, chunk, take);
            len += take;
            buf[len] = '\0';
        }
        close(out_pipe[0]);
    }

    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            free(buf);
            return -1;
        }
    }
    if (read_oom || !WIFEXITED(status)) {
        free(buf);
        return -1;
    }
    int exit_code = WEXITSTATUS(status);
    if (exit_code == 0 && stdout_out) {
        *stdout_out = buf;
        if (stdout_len_out) *stdout_len_out = len;
    } else {
        free(buf);
    }
    return exit_code;
}

// ============================================================================
// Notification ID tracking (dynamic tag -> freedesktop notification u32)
// ============================================================================

#define MAX_TRACKED_NOTIFS 64u

typedef struct TrackedNotif {
    bool used;
    int32_t app_id;
    char *tag;
    uint32_t dbus_id;
} TrackedNotif;

static TrackedNotif g_notifs[MAX_TRACKED_NOTIFS];

static uint32_t lookup_notif_id_locked(int32_t app_id, const char *tag) {
    for (uint32_t i = 0u; i < MAX_TRACKED_NOTIFS; ++i) {
        if (g_notifs[i].used && g_notifs[i].app_id == app_id && g_notifs[i].tag && strcmp(g_notifs[i].tag, tag) == 0) {
            return g_notifs[i].dbus_id;
        }
    }
    return 0u;
}

static void store_notif_id_locked(int32_t app_id, const char *tag, uint32_t dbus_id) {
    for (uint32_t i = 0u; i < MAX_TRACKED_NOTIFS; ++i) {
        if (g_notifs[i].used && g_notifs[i].app_id == app_id && g_notifs[i].tag && strcmp(g_notifs[i].tag, tag) == 0) {
            g_notifs[i].dbus_id = dbus_id;
            return;
        }
    }
    char *dup = strdup(tag);
    if (!dup) return;
    for (uint32_t i = 0u; i < MAX_TRACKED_NOTIFS; ++i) {
        if (!g_notifs[i].used) {
            g_notifs[i].used = true;
            g_notifs[i].app_id = app_id;
            g_notifs[i].tag = dup;
            g_notifs[i].dbus_id = dbus_id;
            return;
        }
    }
    free(g_notifs[0].tag);
    g_notifs[0].used = true;
    g_notifs[0].app_id = app_id;
    g_notifs[0].tag = dup;
    g_notifs[0].dbus_id = dbus_id;
}

static uint32_t remove_notif_id_locked(int32_t app_id, const char *tag) {
    for (uint32_t i = 0u; i < MAX_TRACKED_NOTIFS; ++i) {
        if (g_notifs[i].used && g_notifs[i].app_id == app_id && g_notifs[i].tag && strcmp(g_notifs[i].tag, tag) == 0) {
            uint32_t id = g_notifs[i].dbus_id;
            free(g_notifs[i].tag);
            g_notifs[i].tag = nullptr;
            g_notifs[i].used = false;
            return id;
        }
    }
    return 0u;
}

// ============================================================================
// Freedesktop Secret Service (D-Bus `org.freedesktop.secrets`)
// ============================================================================

static bool append_dict_str_str(DBusMessageIterCompat *dict, const char *k, const char *v) {
    DBusMessageIterCompat entry = {0};
    if (!g_dbus.message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, nullptr, &entry)) return false;
    if (!g_dbus.message_iter_append_basic(&entry, DBUS_TYPE_STRING, &k)) return false;
    if (!g_dbus.message_iter_append_basic(&entry, DBUS_TYPE_STRING, &v)) return false;
    return g_dbus.message_iter_close_container(dict, &entry) != 0u;
}

static char *secret_open_plain_session(DBusConnection *bus) {
    DBusMessage *msg = g_dbus.message_new_method_call(
        "org.freedesktop.secrets",
        "/org/freedesktop/secrets",
        "org.freedesktop.Secret.Service",
        "OpenSession"
    );
    if (!msg) return nullptr;

    DBusMessageIterCompat iter = {0};
    DBusMessageIterCompat variant = {0};
    const char *algo = "plain";
    const char *empty = "";
    g_dbus.message_iter_init_append(msg, &iter);
    if (!g_dbus.message_iter_append_basic(&iter, DBUS_TYPE_STRING, &algo)
        || !g_dbus.message_iter_open_container(&iter, DBUS_TYPE_VARIANT, "s", &variant)
        || !g_dbus.message_iter_append_basic(&variant, DBUS_TYPE_STRING, &empty)
        || !g_dbus.message_iter_close_container(&iter, &variant)) {
        g_dbus.message_unref(msg);
        return nullptr;
    }

    DBusErrorCompat err = {0};
    g_dbus.error_init(&err);
    DBusMessage *reply = g_dbus.connection_send_with_reply_and_block(bus, msg, 5000, &err);
    g_dbus.message_unref(msg);
    if (!reply || g_dbus.error_is_set(&err)) {
        if (g_dbus.error_is_set(&err)) g_dbus.error_free(&err);
        if (reply) g_dbus.message_unref(reply);
        return nullptr;
    }

    char *session_path = nullptr;
    DBusMessageIterCompat riter = {0};
    if (g_dbus.message_iter_init(reply, &riter)) {
        if (g_dbus.message_iter_next(&riter) && g_dbus.message_iter_get_arg_type(&riter) == DBUS_TYPE_OBJECT_PATH) {
            const char *path = nullptr;
            g_dbus.message_iter_get_basic(&riter, &path);
            if (path) session_path = strdup(path);
        }
    }
    g_dbus.message_unref(reply);
    return session_path;
}

static void secret_close_session(DBusConnection *bus, const char *session_path) {
    if (!bus || !session_path) return;
    DBusMessage *msg = g_dbus.message_new_method_call(
        "org.freedesktop.secrets",
        session_path,
        "org.freedesktop.Secret.Session",
        "Close"
    );
    if (!msg) return;
    DBusErrorCompat err = {0};
    g_dbus.error_init(&err);
    DBusMessage *reply = g_dbus.connection_send_with_reply_and_block(bus, msg, 2000, &err);
    g_dbus.message_unref(msg);
    if (g_dbus.error_is_set(&err)) g_dbus.error_free(&err);
    if (reply) g_dbus.message_unref(reply);
}

// Inspects both `unlocked` and `locked` object path arrays returned by `SearchItems`.
static bool secret_search_item(
    DBusConnection *bus,
    const char *alias,
    char **unlocked_path_out,
    bool *locked_found_out
) {
    *unlocked_path_out = nullptr;
    *locked_found_out = false;

    DBusMessage *msg = g_dbus.message_new_method_call(
        "org.freedesktop.secrets",
        "/org/freedesktop/secrets",
        "org.freedesktop.Secret.Service",
        "SearchItems"
    );
    if (!msg) return false;

    DBusMessageIterCompat iter = {0};
    DBusMessageIterCompat dict = {0};
    g_dbus.message_iter_init_append(msg, &iter);
    if (!g_dbus.message_iter_open_container(&iter, DBUS_TYPE_ARRAY, "{ss}", &dict)
        || !append_dict_str_str(&dict, "application", "blood-os")
        || !append_dict_str_str(&dict, "alias", alias)
        || !g_dbus.message_iter_close_container(&iter, &dict)) {
        g_dbus.message_unref(msg);
        return false;
    }

    DBusErrorCompat err = {0};
    g_dbus.error_init(&err);
    DBusMessage *reply = g_dbus.connection_send_with_reply_and_block(bus, msg, 5000, &err);
    g_dbus.message_unref(msg);
    if (!reply || g_dbus.error_is_set(&err)) {
        if (g_dbus.error_is_set(&err)) g_dbus.error_free(&err);
        if (reply) g_dbus.message_unref(reply);
        return false;
    }

    DBusMessageIterCompat riter = {0};
    if (g_dbus.message_iter_init(reply, &riter) && g_dbus.message_iter_get_arg_type(&riter) == DBUS_TYPE_ARRAY) {
        DBusMessageIterCompat unlocked = {0};
        g_dbus.message_iter_recurse(&riter, &unlocked);
        if (g_dbus.message_iter_get_arg_type(&unlocked) == DBUS_TYPE_OBJECT_PATH) {
            const char *path = nullptr;
            g_dbus.message_iter_get_basic(&unlocked, &path);
            if (path) *unlocked_path_out = strdup(path);
        }
        if (!*unlocked_path_out
            && g_dbus.message_iter_next(&riter)
            && g_dbus.message_iter_get_arg_type(&riter) == DBUS_TYPE_ARRAY) {
            DBusMessageIterCompat locked = {0};
            g_dbus.message_iter_recurse(&riter, &locked);
            if (g_dbus.message_iter_get_arg_type(&locked) == DBUS_TYPE_OBJECT_PATH) {
                *locked_found_out = true;
            }
        }
    }
    g_dbus.message_unref(reply);
    return true;
}

static bool is_valid_keystore_alias_c(const char *alias) {
    if (!alias || alias[0] == '\0') return false;
    for (const unsigned char *p = (const unsigned char *)alias; *p != '\0'; ++p) {
        if (*p < 0x20u || *p == 0x7Fu) return false;
    }
    return true;
}

static int32_t handle_keystore_get(
    WireCursor *c,
    uint8_t *out_ptr,
    size_t out_cap,
    BloodLinuxOsCallMeta *meta
) {
    char *alias = wc_str_dup(c);
    if (!alias || !wc_finished(c) || !is_valid_keystore_alias_c(alias)) {
        free(alias);
        return finish_error(BLOOD_LINUX_OS_STATUS_INVALID_ARG, "invalid keystore alias", out_ptr, out_cap, meta);
    }
    DBusConnection *bus = get_session_bus();
    if (!bus) {
        free(alias);
        return finish_error(BLOOD_LINUX_OS_STATUS_UNAVAILABLE, "D-Bus session bus unavailable", out_ptr, out_cap, meta);
    }
    char *session = secret_open_plain_session(bus);
    if (!session) {
        free(alias);
        return finish_error(BLOOD_LINUX_OS_STATUS_UNAVAILABLE, "Freedesktop Secret Service unavailable", out_ptr, out_cap, meta);
    }

    char *item_path = nullptr;
    bool locked_found = false;
    bool searched = secret_search_item(bus, alias, &item_path, &locked_found);
    free(alias);
    if (!searched) {
        secret_close_session(bus, session);
        free(session);
        return finish_error(BLOOD_LINUX_OS_STATUS_HOST_ERROR, "Secret Service SearchItems failed", out_ptr, out_cap, meta);
    }
    if (locked_found) {
        secret_close_session(bus, session);
        free(session);
        return finish_error(BLOOD_LINUX_OS_STATUS_AUTH_FAILED, "Secret Service keyring is locked", out_ptr, out_cap, meta);
    }
    if (!item_path) {
        secret_close_session(bus, session);
        free(session);
        WireBuf wb = {0};
        wb_bool(&wb, false);
        int32_t rc = wb.oom
            ? finish_error(BLOOD_LINUX_OS_STATUS_HOST_ERROR, "out of memory", out_ptr, out_cap, meta)
            : finish_response(BLOOD_LINUX_OS_STATUS_OK, wb.data, (uint32_t)wb.len, out_ptr, out_cap, meta);
        wb_free(&wb);
        return rc;
    }

    DBusMessage *msg = g_dbus.message_new_method_call(
        "org.freedesktop.secrets",
        item_path,
        "org.freedesktop.Secret.Item",
        "GetSecret"
    );
    free(item_path);
    if (!msg) {
        secret_close_session(bus, session);
        free(session);
        return finish_error(BLOOD_LINUX_OS_STATUS_HOST_ERROR, "failed to allocate D-Bus message", out_ptr, out_cap, meta);
    }
    DBusMessageIterCompat iter = {0};
    g_dbus.message_iter_init_append(msg, &iter);
    const char *sess_cstr = session;
    if (!g_dbus.message_iter_append_basic(&iter, DBUS_TYPE_OBJECT_PATH, &sess_cstr)) {
        g_dbus.message_unref(msg);
        secret_close_session(bus, session);
        free(session);
        return finish_error(BLOOD_LINUX_OS_STATUS_HOST_ERROR, "out of memory encoding GetSecret", out_ptr, out_cap, meta);
    }

    DBusErrorCompat err = {0};
    g_dbus.error_init(&err);
    DBusMessage *reply = g_dbus.connection_send_with_reply_and_block(bus, msg, 5000, &err);
    g_dbus.message_unref(msg);
    secret_close_session(bus, session);
    free(session);

    if (!reply || g_dbus.error_is_set(&err)) {
        const char *emsg = g_dbus.error_is_set(&err) && err.message ? err.message : "Secret Service GetSecret failed";
        int32_t rc = finish_error(BLOOD_LINUX_OS_STATUS_HOST_ERROR, emsg, out_ptr, out_cap, meta);
        if (g_dbus.error_is_set(&err)) g_dbus.error_free(&err);
        if (reply) g_dbus.message_unref(reply);
        return rc;
    }

    WireBuf wb = {0};
    DBusMessageIterCompat riter = {0};
    bool ok = false;
    if (g_dbus.message_iter_init(reply, &riter) && g_dbus.message_iter_get_arg_type(&riter) == DBUS_TYPE_STRUCT) {
        DBusMessageIterCompat st = {0};
        g_dbus.message_iter_recurse(&riter, &st);
        if (g_dbus.message_iter_next(&st) && g_dbus.message_iter_next(&st)
            && g_dbus.message_iter_get_arg_type(&st) == DBUS_TYPE_ARRAY) {
            DBusMessageIterCompat bytes_it = {0};
            g_dbus.message_iter_recurse(&st, &bytes_it);
            const uint8_t *val_ptr = nullptr;
            int val_len = 0;
            g_dbus.message_iter_get_fixed_array(&bytes_it, &val_ptr, &val_len);
            if (val_len >= 0 && (uint32_t)val_len <= MAX_WIRE_FIELD_BYTES) {
                wb_bool(&wb, true);
                wb_bytes(&wb, val_ptr, (size_t)val_len);
                ok = !wb.oom;
            }
        }
    }
    g_dbus.message_unref(reply);
    int32_t rc = ok
        ? finish_response(BLOOD_LINUX_OS_STATUS_OK, wb.data, (uint32_t)wb.len, out_ptr, out_cap, meta)
        : finish_error(BLOOD_LINUX_OS_STATUS_HOST_ERROR, "unexpected Secret Service response", out_ptr, out_cap, meta);
    wb_free(&wb);
    return rc;
}

static int32_t handle_keystore_put(
    WireCursor *c,
    uint8_t *out_ptr,
    size_t out_cap,
    BloodLinuxOsCallMeta *meta
) {
    char *alias = wc_str_dup(c);
    const uint8_t *val_ptr = nullptr;
    uint32_t val_len = 0u;
    if (!alias || !is_valid_keystore_alias_c(alias) || !wc_bytes_view(c, &val_ptr, &val_len) || !wc_finished(c)) {
        free(alias);
        return finish_error(BLOOD_LINUX_OS_STATUS_INVALID_ARG, "invalid keystore put request", out_ptr, out_cap, meta);
    }
    DBusConnection *bus = get_session_bus();
    if (!bus) {
        free(alias);
        return finish_error(BLOOD_LINUX_OS_STATUS_UNAVAILABLE, "D-Bus session bus unavailable", out_ptr, out_cap, meta);
    }
    char *session = secret_open_plain_session(bus);
    if (!session) {
        free(alias);
        return finish_error(BLOOD_LINUX_OS_STATUS_UNAVAILABLE, "Freedesktop Secret Service unavailable", out_ptr, out_cap, meta);
    }

    DBusMessage *msg = g_dbus.message_new_method_call(
        "org.freedesktop.secrets",
        "/org/freedesktop/secrets/aliases/default",
        "org.freedesktop.Secret.Collection",
        "CreateItem"
    );
    if (!msg) {
        secret_close_session(bus, session);
        free(session);
        free(alias);
        return finish_error(BLOOD_LINUX_OS_STATUS_HOST_ERROR, "failed to build CreateItem message", out_ptr, out_cap, meta);
    }

    DBusMessageIterCompat iter = {0};
    DBusMessageIterCompat props = {0};
    DBusMessageIterCompat entry = {0};
    DBusMessageIterCompat var = {0};
    DBusMessageIterCompat attrs = {0};
    DBusMessageIterCompat sec = {0};
    DBusMessageIterCompat params_arr = {0};
    DBusMessageIterCompat val_arr = {0};
    g_dbus.message_iter_init_append(msg, &iter);

    const char *k_label = "org.freedesktop.Secret.Item.Label";
    const char *label_val = alias;
    const char *k_attrs = "org.freedesktop.Secret.Item.Attributes";
    const char *sess_cstr = session;
    const char *ctype = "application/octet-stream";
    const uint8_t dummy_byte = 0u;
    const uint8_t *safe_val = val_len > 0u ? val_ptr : &dummy_byte;
    dbus_bool_t replace = 1u;

    bool built = g_dbus.message_iter_open_container(&iter, DBUS_TYPE_ARRAY, "{sv}", &props) != 0u
        && g_dbus.message_iter_open_container(&props, DBUS_TYPE_DICT_ENTRY, nullptr, &entry) != 0u
        && g_dbus.message_iter_append_basic(&entry, DBUS_TYPE_STRING, &k_label) != 0u
        && g_dbus.message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "s", &var) != 0u
        && g_dbus.message_iter_append_basic(&var, DBUS_TYPE_STRING, &label_val) != 0u
        && g_dbus.message_iter_close_container(&entry, &var) != 0u
        && g_dbus.message_iter_close_container(&props, &entry) != 0u
        && g_dbus.message_iter_open_container(&props, DBUS_TYPE_DICT_ENTRY, nullptr, &entry) != 0u
        && g_dbus.message_iter_append_basic(&entry, DBUS_TYPE_STRING, &k_attrs) != 0u
        && g_dbus.message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "a{ss}", &var) != 0u
        && g_dbus.message_iter_open_container(&var, DBUS_TYPE_ARRAY, "{ss}", &attrs) != 0u
        && append_dict_str_str(&attrs, "application", "blood-os")
        && append_dict_str_str(&attrs, "alias", alias)
        && g_dbus.message_iter_close_container(&var, &attrs) != 0u
        && g_dbus.message_iter_close_container(&entry, &var) != 0u
        && g_dbus.message_iter_close_container(&props, &entry) != 0u
        && g_dbus.message_iter_close_container(&iter, &props) != 0u
        && g_dbus.message_iter_open_container(&iter, DBUS_TYPE_STRUCT, nullptr, &sec) != 0u
        && g_dbus.message_iter_append_basic(&sec, DBUS_TYPE_OBJECT_PATH, &sess_cstr) != 0u
        && g_dbus.message_iter_open_container(&sec, DBUS_TYPE_ARRAY, "y", &params_arr) != 0u
        && g_dbus.message_iter_close_container(&sec, &params_arr) != 0u
        && g_dbus.message_iter_open_container(&sec, DBUS_TYPE_ARRAY, "y", &val_arr) != 0u
        && g_dbus.message_iter_append_fixed_array(&val_arr, DBUS_TYPE_BYTE, &safe_val, (int)val_len) != 0u
        && g_dbus.message_iter_close_container(&sec, &val_arr) != 0u
        && g_dbus.message_iter_append_basic(&sec, DBUS_TYPE_STRING, &ctype) != 0u
        && g_dbus.message_iter_close_container(&iter, &sec) != 0u
        && g_dbus.message_iter_append_basic(&iter, DBUS_TYPE_BOOLEAN, &replace) != 0u;

    if (!built) {
        g_dbus.message_unref(msg);
        secret_close_session(bus, session);
        free(session);
        free(alias);
        return finish_error(BLOOD_LINUX_OS_STATUS_HOST_ERROR, "out of memory encoding CreateItem", out_ptr, out_cap, meta);
    }

    DBusErrorCompat err = {0};
    g_dbus.error_init(&err);
    DBusMessage *reply = g_dbus.connection_send_with_reply_and_block(bus, msg, 5000, &err);
    g_dbus.message_unref(msg);
    secret_close_session(bus, session);
    free(session);
    free(alias);

    if (!reply || g_dbus.error_is_set(&err)) {
        const char *emsg = g_dbus.error_is_set(&err) && err.message ? err.message : "Secret Service CreateItem failed";
        int32_t rc = finish_error(BLOOD_LINUX_OS_STATUS_HOST_ERROR, emsg, out_ptr, out_cap, meta);
        if (g_dbus.error_is_set(&err)) g_dbus.error_free(&err);
        if (reply) g_dbus.message_unref(reply);
        return rc;
    }

    // CreateItem replies with (o item, o prompt). If item == "/" or prompt != "/", keyring is locked.
    const char *created_item = nullptr;
    const char *prompt_path = nullptr;
    DBusMessageIterCompat riter = {0};
    if (g_dbus.message_iter_init(reply, &riter) && g_dbus.message_iter_get_arg_type(&riter) == DBUS_TYPE_OBJECT_PATH) {
        g_dbus.message_iter_get_basic(&riter, &created_item);
        if (g_dbus.message_iter_next(&riter) && g_dbus.message_iter_get_arg_type(&riter) == DBUS_TYPE_OBJECT_PATH) {
            g_dbus.message_iter_get_basic(&riter, &prompt_path);
        }
    }
    bool locked_or_prompt = !created_item
        || strcmp(created_item, "/") == 0
        || (prompt_path && strcmp(prompt_path, "/") != 0);
    g_dbus.message_unref(reply);

    if (locked_or_prompt) {
        return finish_error(BLOOD_LINUX_OS_STATUS_AUTH_FAILED, "Secret Service keyring is locked; unlock required", out_ptr, out_cap, meta);
    }
    return finish_response(BLOOD_LINUX_OS_STATUS_OK, nullptr, 0u, out_ptr, out_cap, meta);
}

static int32_t handle_keystore_delete(
    WireCursor *c,
    uint8_t *out_ptr,
    size_t out_cap,
    BloodLinuxOsCallMeta *meta
) {
    char *alias = wc_str_dup(c);
    if (!alias || !is_valid_keystore_alias_c(alias) || !wc_finished(c)) {
        free(alias);
        return finish_error(BLOOD_LINUX_OS_STATUS_INVALID_ARG, "invalid keystore alias", out_ptr, out_cap, meta);
    }
    DBusConnection *bus = get_session_bus();
    if (!bus) {
        free(alias);
        return finish_error(BLOOD_LINUX_OS_STATUS_UNAVAILABLE, "D-Bus session bus unavailable", out_ptr, out_cap, meta);
    }
    char *item_path = nullptr;
    bool locked_found = false;
    bool searched = secret_search_item(bus, alias, &item_path, &locked_found);
    free(alias);
    if (!searched) {
        return finish_error(BLOOD_LINUX_OS_STATUS_HOST_ERROR, "Secret Service SearchItems failed", out_ptr, out_cap, meta);
    }
    if (locked_found) {
        return finish_error(BLOOD_LINUX_OS_STATUS_AUTH_FAILED, "Secret Service keyring is locked", out_ptr, out_cap, meta);
    }
    if (!item_path) {
        uint8_t f = 0u;
        return finish_response(BLOOD_LINUX_OS_STATUS_OK, &f, 1u, out_ptr, out_cap, meta);
    }

    DBusMessage *msg = g_dbus.message_new_method_call(
        "org.freedesktop.secrets",
        item_path,
        "org.freedesktop.Secret.Item",
        "Delete"
    );
    free(item_path);
    if (!msg) {
        return finish_error(BLOOD_LINUX_OS_STATUS_HOST_ERROR, "failed to allocate Delete message", out_ptr, out_cap, meta);
    }
    DBusErrorCompat err = {0};
    g_dbus.error_init(&err);
    DBusMessage *reply = g_dbus.connection_send_with_reply_and_block(bus, msg, 5000, &err);
    g_dbus.message_unref(msg);
    if (!reply || g_dbus.error_is_set(&err)) {
        const char *emsg = g_dbus.error_is_set(&err) && err.message ? err.message : "Secret Service Delete failed";
        int32_t rc = finish_error(BLOOD_LINUX_OS_STATUS_HOST_ERROR, emsg, out_ptr, out_cap, meta);
        if (g_dbus.error_is_set(&err)) g_dbus.error_free(&err);
        if (reply) g_dbus.message_unref(reply);
        return rc;
    }

    // Item.Delete returns `o prompt`; if prompt != "/", deletion did not execute without interactive unlock.
    const char *prompt_path = nullptr;
    DBusMessageIterCompat riter = {0};
    if (g_dbus.message_iter_init(reply, &riter) && g_dbus.message_iter_get_arg_type(&riter) == DBUS_TYPE_OBJECT_PATH) {
        g_dbus.message_iter_get_basic(&riter, &prompt_path);
    }
    bool needs_prompt = prompt_path && strcmp(prompt_path, "/") != 0;
    g_dbus.message_unref(reply);
    if (needs_prompt) {
        return finish_error(BLOOD_LINUX_OS_STATUS_AUTH_FAILED, "Secret Service deletion requires keyring unlock", out_ptr, out_cap, meta);
    }
    uint8_t t = 1u;
    return finish_response(BLOOD_LINUX_OS_STATUS_OK, &t, 1u, out_ptr, out_cap, meta);
}

// ============================================================================
// Wayland / X11 Clipboard (`wl-paste`/`wl-copy` on Wayland, `xclip`/`xsel` on X11)
// ============================================================================

static int32_t handle_clipboard_get(
    WireCursor *c,
    uint8_t *out_ptr,
    size_t out_cap,
    BloodLinuxOsCallMeta *meta
) {
    if (!wc_finished(c)) {
        return finish_error(BLOOD_LINUX_OS_STATUS_INVALID_ARG, "unexpected clipboard get payload", out_ptr, out_cap, meta);
    }
    const char *wayland = getenv("WAYLAND_DISPLAY");
    const char *x11 = getenv("DISPLAY");
    uint8_t *data = nullptr;
    size_t len = 0u;
    int exit_code = -1;

    if (wayland && wayland[0] != '\0') {
        char *argv[] = {"wl-paste", "--no-newline", "--type", "text/plain;charset=utf-8", nullptr};
        exit_code = run_cmd_capture(argv, nullptr, 0u, &data, &len, MAX_WIRE_FIELD_BYTES);
    } else if (x11 && x11[0] != '\0') {
        char *argv[] = {"xclip", "-selection", "clipboard", "-o", nullptr};
        exit_code = run_cmd_capture(argv, nullptr, 0u, &data, &len, MAX_WIRE_FIELD_BYTES);
        if (exit_code == 127) {
            char *argv2[] = {"xsel", "--clipboard", "--output", nullptr};
            exit_code = run_cmd_capture(argv2, nullptr, 0u, &data, &len, MAX_WIRE_FIELD_BYTES);
        }
    } else {
        return finish_error(BLOOD_LINUX_OS_STATUS_UNAVAILABLE, "no WAYLAND_DISPLAY or DISPLAY session active", out_ptr, out_cap, meta);
    }

    if (exit_code == 127 || exit_code < 0) {
        free(data);
        return finish_error(BLOOD_LINUX_OS_STATUS_UNAVAILABLE, "clipboard utility (wl-paste/xclip/xsel) not installed", out_ptr, out_cap, meta);
    }

    WireBuf wb = {0};
    if (exit_code != 0 || !data || len == 0u) {
        wb_bool(&wb, false);
    } else {
        wb_bool(&wb, true);
        wb_bytes(&wb, data, len);
    }
    free(data);
    int32_t rc = wb.oom
        ? finish_error(BLOOD_LINUX_OS_STATUS_HOST_ERROR, "out of memory encoding clipboard text", out_ptr, out_cap, meta)
        : finish_response(BLOOD_LINUX_OS_STATUS_OK, wb.data, (uint32_t)wb.len, out_ptr, out_cap, meta);
    wb_free(&wb);
    return rc;
}

static int32_t handle_clipboard_set(
    WireCursor *c,
    uint8_t *out_ptr,
    size_t out_cap,
    BloodLinuxOsCallMeta *meta
) {
    const uint8_t *text_ptr = nullptr;
    uint32_t text_len = 0u;
    char *label = nullptr;
    bool sensitive = false;
    if (!wc_bytes_view(c, &text_ptr, &text_len) || !(label = wc_str_dup(c)) || !wc_bool(c, &sensitive) || !wc_finished(c)) {
        free(label);
        return finish_error(BLOOD_LINUX_OS_STATUS_INVALID_ARG, "invalid clipboard set request", out_ptr, out_cap, meta);
    }
    free(label);
    // Standard wl-copy / xclip / xsel CLI tools write a single MIME selection and do not
    // advertise multi-MIME password-manager concealment offers.
    (void)sensitive;

    const char *wayland = getenv("WAYLAND_DISPLAY");
    const char *x11 = getenv("DISPLAY");
    int exit_code = -1;
    if (wayland && wayland[0] != '\0') {
        char *argv[] = {"wl-copy", "--type", "text/plain;charset=utf-8", nullptr};
        exit_code = run_cmd_capture(argv, text_ptr, (size_t)text_len, nullptr, nullptr, 0u);
    } else if (x11 && x11[0] != '\0') {
        char *argv[] = {"xclip", "-selection", "clipboard", "-i", nullptr};
        exit_code = run_cmd_capture(argv, text_ptr, (size_t)text_len, nullptr, nullptr, 0u);
        if (exit_code == 127) {
            char *argv2[] = {"xsel", "--clipboard", "--input", nullptr};
            exit_code = run_cmd_capture(argv2, text_ptr, (size_t)text_len, nullptr, nullptr, 0u);
        }
    } else {
        return finish_error(BLOOD_LINUX_OS_STATUS_UNAVAILABLE, "no WAYLAND_DISPLAY or DISPLAY session active", out_ptr, out_cap, meta);
    }

    if (exit_code == 127 || exit_code < 0) {
        return finish_error(BLOOD_LINUX_OS_STATUS_UNAVAILABLE, "clipboard utility (wl-copy/xclip/xsel) not installed", out_ptr, out_cap, meta);
    }
    if (exit_code != 0) {
        return finish_error(BLOOD_LINUX_OS_STATUS_HOST_ERROR, "clipboard write failed", out_ptr, out_cap, meta);
    }
    return finish_response(BLOOD_LINUX_OS_STATUS_OK, nullptr, 0u, out_ptr, out_cap, meta);
}

static int32_t handle_clipboard_clear(
    WireCursor *c,
    uint8_t *out_ptr,
    size_t out_cap,
    BloodLinuxOsCallMeta *meta
) {
    if (!wc_finished(c)) {
        return finish_error(BLOOD_LINUX_OS_STATUS_INVALID_ARG, "unexpected clipboard clear payload", out_ptr, out_cap, meta);
    }
    const char *wayland = getenv("WAYLAND_DISPLAY");
    const char *x11 = getenv("DISPLAY");
    int exit_code = -1;
    if (wayland && wayland[0] != '\0') {
        char *argv[] = {"wl-copy", "--clear", nullptr};
        exit_code = run_cmd_capture(argv, nullptr, 0u, nullptr, nullptr, 0u);
    } else if (x11 && x11[0] != '\0') {
        const uint8_t empty = 0u;
        char *argv[] = {"xclip", "-selection", "clipboard", "-i", nullptr};
        exit_code = run_cmd_capture(argv, &empty, 0u, nullptr, nullptr, 0u);
        if (exit_code == 127) {
            char *argv2[] = {"xsel", "--clipboard", "--clear", nullptr};
            exit_code = run_cmd_capture(argv2, nullptr, 0u, nullptr, nullptr, 0u);
        }
    } else {
        return finish_error(BLOOD_LINUX_OS_STATUS_UNAVAILABLE, "no WAYLAND_DISPLAY or DISPLAY session active", out_ptr, out_cap, meta);
    }
    if (exit_code != 0) {
        return finish_error(BLOOD_LINUX_OS_STATUS_UNAVAILABLE, "clipboard clear unavailable", out_ptr, out_cap, meta);
    }
    return finish_response(BLOOD_LINUX_OS_STATUS_OK, nullptr, 0u, out_ptr, out_cap, meta);
}

// ============================================================================
// org.freedesktop.Notifications (D-Bus)
// ============================================================================

static int32_t handle_notif_post(
    WireCursor *c,
    uint8_t *out_ptr,
    size_t out_cap,
    BloodLinuxOsCallMeta *meta
) {
    int32_t app_id = 0;
    char *tag = nullptr;
    char *channel_id = nullptr;
    char *title = nullptr;
    char *body = nullptr;
    char *deep_link = nullptr;
    char *group_key = nullptr;
    bool ongoing = false;
    bool auto_cancel = true;
    uint32_t action_count = 0u;

    bool parsed = wc_i32(c, &app_id)
        && (tag = wc_str_dup(c)) != nullptr
        && (channel_id = wc_str_dup(c)) != nullptr
        && (title = wc_str_dup(c)) != nullptr
        && (body = wc_str_dup(c)) != nullptr
        && (deep_link = wc_str_dup(c)) != nullptr
        && (group_key = wc_str_dup(c)) != nullptr
        && wc_bool(c, &ongoing)
        && wc_bool(c, &auto_cancel)
        && wc_u32(c, &action_count)
        && action_count <= 32u;

    char *act_ids[32] = {0};
    char *act_titles[32] = {0};
    if (parsed) {
        for (uint32_t i = 0u; i < action_count; ++i) {
            act_ids[i] = wc_str_dup(c);
            act_titles[i] = wc_str_dup(c);
            char *act_link = wc_str_dup(c);
            if (!act_ids[i] || !act_titles[i] || !act_link) {
                free(act_link);
                parsed = false;
                break;
            }
            free(act_link);
        }
    }
    if (parsed && !wc_finished(c)) parsed = false;

    int32_t rc = BLOOD_LINUX_OS_STATUS_OK;
    if (!parsed) {
        rc = finish_error(BLOOD_LINUX_OS_STATUS_INVALID_ARG, "invalid notification post request", out_ptr, out_cap, meta);
        goto done;
    }

    DBusConnection *bus = get_session_bus();
    if (!bus) {
        rc = finish_error(BLOOD_LINUX_OS_STATUS_UNAVAILABLE, "D-Bus session bus unavailable", out_ptr, out_cap, meta);
        goto done;
    }

    DBusMessage *msg = g_dbus.message_new_method_call(
        "org.freedesktop.Notifications",
        "/org/freedesktop/Notifications",
        "org.freedesktop.Notifications",
        "Notify"
    );
    if (!msg) {
        rc = finish_error(BLOOD_LINUX_OS_STATUS_HOST_ERROR, "failed to allocate Notify message", out_ptr, out_cap, meta);
        goto done;
    }

    shim_lock();
    uint32_t replaces_id = lookup_notif_id_locked(app_id, tag);
    shim_unlock();

    const char *app_name = "blood-os";
    const char *app_icon = "";
    const char *summary = title;
    const char *body_str = body;
    int32_t expire_timeout = ongoing ? 0 : -1;

    DBusMessageIterCompat iter = {0};
    DBusMessageIterCompat actions_it = {0};
    DBusMessageIterCompat hints_it = {0};
    DBusMessageIterCompat ent = {0};
    DBusMessageIterCompat var = {0};
    const char *k_res = "resident";
    dbus_bool_t res_val = ongoing ? 1u : 0u;

    g_dbus.message_iter_init_append(msg, &iter);
    bool built = g_dbus.message_iter_append_basic(&iter, DBUS_TYPE_STRING, &app_name) != 0u
        && g_dbus.message_iter_append_basic(&iter, DBUS_TYPE_UINT32, &replaces_id) != 0u
        && g_dbus.message_iter_append_basic(&iter, DBUS_TYPE_STRING, &app_icon) != 0u
        && g_dbus.message_iter_append_basic(&iter, DBUS_TYPE_STRING, &summary) != 0u
        && g_dbus.message_iter_append_basic(&iter, DBUS_TYPE_STRING, &body_str) != 0u
        && g_dbus.message_iter_open_container(&iter, DBUS_TYPE_ARRAY, "s", &actions_it) != 0u;

    for (uint32_t i = 0u; built && i < action_count; ++i) {
        const char *aid = act_ids[i];
        const char *atitle = act_titles[i];
        built = g_dbus.message_iter_append_basic(&actions_it, DBUS_TYPE_STRING, &aid) != 0u
            && g_dbus.message_iter_append_basic(&actions_it, DBUS_TYPE_STRING, &atitle) != 0u;
    }
    if (built) {
        built = g_dbus.message_iter_close_container(&iter, &actions_it) != 0u
            && g_dbus.message_iter_open_container(&iter, DBUS_TYPE_ARRAY, "{sv}", &hints_it) != 0u
            && g_dbus.message_iter_open_container(&hints_it, DBUS_TYPE_DICT_ENTRY, nullptr, &ent) != 0u
            && g_dbus.message_iter_append_basic(&ent, DBUS_TYPE_STRING, &k_res) != 0u
            && g_dbus.message_iter_open_container(&ent, DBUS_TYPE_VARIANT, "b", &var) != 0u
            && g_dbus.message_iter_append_basic(&var, DBUS_TYPE_BOOLEAN, &res_val) != 0u
            && g_dbus.message_iter_close_container(&ent, &var) != 0u
            && g_dbus.message_iter_close_container(&hints_it, &ent) != 0u
            && g_dbus.message_iter_close_container(&iter, &hints_it) != 0u
            && g_dbus.message_iter_append_basic(&iter, DBUS_TYPE_INT32, &expire_timeout) != 0u;
    }

    if (!built) {
        g_dbus.message_unref(msg);
        rc = finish_error(BLOOD_LINUX_OS_STATUS_HOST_ERROR, "out of memory encoding Notify", out_ptr, out_cap, meta);
        goto done;
    }

    DBusErrorCompat err = {0};
    g_dbus.error_init(&err);
    DBusMessage *reply = g_dbus.connection_send_with_reply_and_block(bus, msg, 5000, &err);
    g_dbus.message_unref(msg);
    if (!reply || g_dbus.error_is_set(&err)) {
        const char *emsg = g_dbus.error_is_set(&err) && err.message ? err.message : "org.freedesktop.Notifications.Notify failed";
        rc = finish_error(BLOOD_LINUX_OS_STATUS_UNAVAILABLE, emsg, out_ptr, out_cap, meta);
        if (g_dbus.error_is_set(&err)) g_dbus.error_free(&err);
        if (reply) g_dbus.message_unref(reply);
        goto done;
    }

    DBusMessageIterCompat riter = {0};
    if (g_dbus.message_iter_init(reply, &riter) && g_dbus.message_iter_get_arg_type(&riter) == DBUS_TYPE_UINT32) {
        uint32_t new_id = 0u;
        g_dbus.message_iter_get_basic(&riter, &new_id);
        if (new_id != 0u) {
            shim_lock();
            store_notif_id_locked(app_id, tag, new_id);
            shim_unlock();
        }
    }
    g_dbus.message_unref(reply);
    rc = finish_response(BLOOD_LINUX_OS_STATUS_OK, nullptr, 0u, out_ptr, out_cap, meta);

done:
    for (uint32_t i = 0u; i < action_count && i < 32u; ++i) {
        free(act_ids[i]);
        free(act_titles[i]);
    }
    free(tag);
    free(channel_id);
    free(title);
    free(body);
    free(deep_link);
    free(group_key);
    return rc;
}

static void close_dbus_notification(DBusConnection *bus, uint32_t dbus_id) {
    if (!bus || dbus_id == 0u) return;
    DBusMessage *msg = g_dbus.message_new_method_call(
        "org.freedesktop.Notifications",
        "/org/freedesktop/Notifications",
        "org.freedesktop.Notifications",
        "CloseNotification"
    );
    if (!msg) return;
    DBusMessageIterCompat iter = {0};
    g_dbus.message_iter_init_append(msg, &iter);
    if (!g_dbus.message_iter_append_basic(&iter, DBUS_TYPE_UINT32, &dbus_id)) {
        g_dbus.message_unref(msg);
        return;
    }
    DBusErrorCompat err = {0};
    g_dbus.error_init(&err);
    DBusMessage *reply = g_dbus.connection_send_with_reply_and_block(bus, msg, 3000, &err);
    g_dbus.message_unref(msg);
    if (g_dbus.error_is_set(&err)) g_dbus.error_free(&err);
    if (reply) g_dbus.message_unref(reply);
}

static int32_t handle_notif_cancel(
    WireCursor *c,
    uint8_t *out_ptr,
    size_t out_cap,
    BloodLinuxOsCallMeta *meta
) {
    int32_t app_id = 0;
    char *tag = nullptr;
    if (!wc_i32(c, &app_id) || !(tag = wc_str_dup(c)) || !wc_finished(c)) {
        free(tag);
        return finish_error(BLOOD_LINUX_OS_STATUS_INVALID_ARG, "invalid notification cancel request", out_ptr, out_cap, meta);
    }
    shim_lock();
    uint32_t dbus_id = remove_notif_id_locked(app_id, tag);
    shim_unlock();
    free(tag);

    DBusConnection *bus = get_session_bus();
    if (bus && dbus_id != 0u) {
        close_dbus_notification(bus, dbus_id);
    }
    return finish_response(BLOOD_LINUX_OS_STATUS_OK, nullptr, 0u, out_ptr, out_cap, meta);
}

static int32_t handle_notif_cancel_all(
    WireCursor *c,
    uint8_t *out_ptr,
    size_t out_cap,
    BloodLinuxOsCallMeta *meta
) {
    if (!wc_finished(c)) {
        return finish_error(BLOOD_LINUX_OS_STATUS_INVALID_ARG, "unexpected cancel_all payload", out_ptr, out_cap, meta);
    }
    uint32_t ids[MAX_TRACKED_NOTIFS];
    uint32_t n = 0u;
    shim_lock();
    for (uint32_t i = 0u; i < MAX_TRACKED_NOTIFS; ++i) {
        if (g_notifs[i].used) {
            ids[n++] = g_notifs[i].dbus_id;
            free(g_notifs[i].tag);
            g_notifs[i].tag = nullptr;
            g_notifs[i].used = false;
        }
    }
    shim_unlock();

    DBusConnection *bus = get_session_bus();
    if (bus) {
        for (uint32_t i = 0u; i < n; ++i) {
            close_dbus_notification(bus, ids[i]);
        }
    }
    return finish_response(BLOOD_LINUX_OS_STATUS_OK, nullptr, 0u, out_ptr, out_cap, meta);
}

// ============================================================================
// XDG OpenURI Portal / xdg-open & zenity File Chooser
// ============================================================================

static bool is_allowed_url_scheme(const char *url) {
    if (!url || url[0] == '\0') return false;
    const char *colon = strchr(url, ':');
    if (!colon || colon == url) return false;
    size_t n = (size_t)(colon - url);
    if (n > 16u) return false;
    char lower[17];
    for (size_t i = 0u; i < n; ++i) {
        unsigned char ch = (unsigned char)url[i];
        if (ch >= 0x80u) return false;
        lower[i] = (char)tolower(ch);
    }
    lower[n] = '\0';
    return strcmp(lower, "http") == 0
        || strcmp(lower, "https") == 0
        || strcmp(lower, "mailto") == 0
        || strcmp(lower, "tel") == 0
        || strcmp(lower, "geo") == 0
        || strcmp(lower, "sms") == 0;
}

static char *encode_file_uri(const char *filepath) {
    static const char HEX[] = "0123456789ABCDEF";
    size_t in_len = strlen(filepath);
    if (in_len > (SIZE_MAX - 8u) / 3u) return nullptr;
    char *out = (char *)malloc(7u + in_len * 3u + 1u);
    if (!out) return nullptr;
    memcpy(out, "file://", 7u);
    size_t pos = 7u;
    for (size_t i = 0u; i < in_len; ++i) {
        unsigned char b = (unsigned char)filepath[i];
        bool unreserved = (b >= 'A' && b <= 'Z')
            || (b >= 'a' && b <= 'z')
            || (b >= '0' && b <= '9')
            || b == '-' || b == '.' || b == '_' || b == '~' || b == '/';
        if (unreserved) {
            out[pos++] = (char)b;
        } else {
            out[pos++] = '%';
            out[pos++] = HEX[(b >> 4u) & 0x0Fu];
            out[pos++] = HEX[b & 0x0Fu];
        }
    }
    out[pos] = '\0';
    return out;
}

static int32_t handle_sys_open_url(
    WireCursor *c,
    uint8_t *out_ptr,
    size_t out_cap,
    BloodLinuxOsCallMeta *meta
) {
    char *url = wc_str_dup(c);
    if (!url || !wc_finished(c) || !is_allowed_url_scheme(url)) {
        free(url);
        return finish_error(BLOOD_LINUX_OS_STATUS_INVALID_ARG, "disallowed or malformed URL", out_ptr, out_cap, meta);
    }

    DBusConnection *bus = get_session_bus();
    if (bus) {
        DBusMessage *msg = g_dbus.message_new_method_call(
            "org.freedesktop.portal.Desktop",
            "/org/freedesktop/portal/desktop",
            "org.freedesktop.portal.OpenURI",
            "OpenURI"
        );
        if (msg) {
            DBusMessageIterCompat iter = {0};
            DBusMessageIterCompat opts = {0};
            const char *parent = "";
            const char *uri = url;
            g_dbus.message_iter_init_append(msg, &iter);
            bool built = g_dbus.message_iter_append_basic(&iter, DBUS_TYPE_STRING, &parent) != 0u
                && g_dbus.message_iter_append_basic(&iter, DBUS_TYPE_STRING, &uri) != 0u
                && g_dbus.message_iter_open_container(&iter, DBUS_TYPE_ARRAY, "{sv}", &opts) != 0u
                && g_dbus.message_iter_close_container(&iter, &opts) != 0u;
            if (built) {
                DBusErrorCompat err = {0};
                g_dbus.error_init(&err);
                DBusMessage *reply = g_dbus.connection_send_with_reply_and_block(bus, msg, 5000, &err);
                g_dbus.message_unref(msg);
                if (reply && !g_dbus.error_is_set(&err)) {
                    g_dbus.message_unref(reply);
                    free(url);
                    return finish_response(BLOOD_LINUX_OS_STATUS_OK, nullptr, 0u, out_ptr, out_cap, meta);
                }
                if (g_dbus.error_is_set(&err)) g_dbus.error_free(&err);
                if (reply) g_dbus.message_unref(reply);
            } else {
                g_dbus.message_unref(msg);
            }
        }
    }

    char *argv[] = {"xdg-open", url, nullptr};
    int rc = run_cmd_capture(argv, nullptr, 0u, nullptr, nullptr, 0u);
    free(url);
    if (rc != 0) {
        return finish_error(BLOOD_LINUX_OS_STATUS_UNAVAILABLE, "OpenURI portal and xdg-open unavailable", out_ptr, out_cap, meta);
    }
    return finish_response(BLOOD_LINUX_OS_STATUS_OK, nullptr, 0u, out_ptr, out_cap, meta);
}

static int32_t handle_sys_pick_file_or_photo(
    WireCursor *c,
    bool is_file,
    uint8_t *out_ptr,
    size_t out_cap,
    BloodLinuxOsCallMeta *meta
) {
    char *title = nullptr;
    uint32_t mime_count = 0u;
    uint32_t max_bytes = 0u;
    bool include_bytes = true;

    if (is_file) {
        title = wc_str_dup(c);
        if (!title || !wc_u32(c, &mime_count) || mime_count > 64u) {
            free(title);
            return finish_error(BLOOD_LINUX_OS_STATUS_INVALID_ARG, "invalid file picker request", out_ptr, out_cap, meta);
        }
        for (uint32_t i = 0u; i < mime_count; ++i) {
            char *mt = wc_str_dup(c);
            if (!mt) {
                free(title);
                return finish_error(BLOOD_LINUX_OS_STATUS_INVALID_ARG, "invalid mime_type entry", out_ptr, out_cap, meta);
            }
            free(mt);
        }
    }
    if (!wc_u32(c, &max_bytes) || !wc_bool(c, &include_bytes) || !wc_finished(c)) {
        free(title);
        return finish_error(BLOOD_LINUX_OS_STATUS_INVALID_ARG, "invalid picker options", out_ptr, out_cap, meta);
    }

    const char *dialog_title = (title && title[0] != '\0') ? title : (is_file ? "Open File" : "Choose Image");
    uint8_t *path_bytes = nullptr;
    size_t path_len = 0u;

    int exit_code = -1;
    if (getenv("WAYLAND_DISPLAY") || getenv("DISPLAY")) {
        char *argv[] = {"zenity", "--file-selection", "--title", (char *)dialog_title, nullptr};
        exit_code = run_cmd_capture(argv, nullptr, 0u, &path_bytes, &path_len, 4096u);
    }
    free(title);

    if (exit_code == 127 || exit_code < 0) {
        free(path_bytes);
        return finish_error(BLOOD_LINUX_OS_STATUS_UNAVAILABLE, "desktop file chooser (zenity) unavailable", out_ptr, out_cap, meta);
    }
    if (exit_code != 0 || !path_bytes || path_len == 0u) {
        free(path_bytes);
        uint8_t none = 0u;
        return finish_response(BLOOD_LINUX_OS_STATUS_OK, &none, 1u, out_ptr, out_cap, meta);
    }

    while (path_len > 0u && (path_bytes[path_len - 1u] == '\n' || path_bytes[path_len - 1u] == '\r')) {
        path_bytes[--path_len] = '\0';
    }
    const char *filepath = (const char *)path_bytes;
    const char *base = strrchr(filepath, '/');
    const char *display_name = base ? (base + 1) : filepath;

    struct stat st = {0};
    uint64_t file_size = 0u;
    if (stat(filepath, &st) == 0 && st.st_size >= 0) {
        file_size = (uint64_t)st.st_size;
    }

    uint8_t *file_buf = nullptr;
    size_t read_len = 0u;
    if (include_bytes && max_bytes > 0u) {
        size_t cap_read = max_bytes > (MAX_WIRE_FIELD_BYTES - 4096u)
            ? (MAX_WIRE_FIELD_BYTES - 4096u)
            : (size_t)max_bytes;
        FILE *fp = fopen(filepath, "rb");
        if (!fp) {
            free(path_bytes);
            return finish_error(BLOOD_LINUX_OS_STATUS_HOST_ERROR, "failed to open picked file", out_ptr, out_cap, meta);
        }
        file_buf = (uint8_t *)malloc(cap_read);
        if (!file_buf) {
            fclose(fp);
            free(path_bytes);
            return finish_error(BLOOD_LINUX_OS_STATUS_HOST_ERROR, "out of memory reading picked file", out_ptr, out_cap, meta);
        }
        read_len = fread(file_buf, 1u, cap_read, fp);
        bool io_err = ferror(fp) != 0;
        fclose(fp);
        if (io_err) {
            free(file_buf);
            free(path_bytes);
            return finish_error(BLOOD_LINUX_OS_STATUS_HOST_ERROR, "I/O error reading picked file", out_ptr, out_cap, meta);
        }
    }

    char *uri = encode_file_uri(filepath);
    if (!uri) {
        free(file_buf);
        free(path_bytes);
        return finish_error(BLOOD_LINUX_OS_STATUS_HOST_ERROR, "out of memory encoding file URI", out_ptr, out_cap, meta);
    }

    WireBuf wb = {0};
    wb_bool(&wb, true);
    wb_str(&wb, uri);
    wb_str(&wb, is_file ? "application/octet-stream" : "image/*");
    wb_str(&wb, display_name);
    if (is_file) {
        wb_u64(&wb, file_size);
    }
    wb_bytes(&wb, file_buf, read_len);

    free(uri);
    free(file_buf);
    free(path_bytes);

    int32_t rc = wb.oom
        ? finish_error(BLOOD_LINUX_OS_STATUS_HOST_ERROR, "failed to encode picked file", out_ptr, out_cap, meta)
        : finish_response(BLOOD_LINUX_OS_STATUS_OK, wb.data, (uint32_t)wb.len, out_ptr, out_cap, meta);
    wb_free(&wb);
    return rc;
}

// ============================================================================
// PipeWire / PulseAudio device routes (`pactl`)
// ============================================================================

static uint8_t classify_linux_audio_kind(const char *name) {
    if (!name) return 0u;
    if (strstr(name, "bluez") || strstr(name, "bluetooth")) return 6u; // BluetoothA2dp
    if (strstr(name, "usb") || strstr(name, "USB")) return 8u;         // UsbAudio
    if (strstr(name, "hdmi") || strstr(name, "HDMI")) return 9u;       // Hdmi
    if (strstr(name, "headset")) return 3u;                            // WiredHeadset
    if (strstr(name, "headphone")) return 4u;                          // WiredHeadphones
    return 2u;                                                         // BuiltInSpeaker
}

static uint32_t classify_linux_audio_route(const char *name) {
    uint8_t kind = classify_linux_audio_kind(name);
    if (kind == 5u || kind == 6u || kind == 7u) return 2u; // Bluetooth
    if (kind == 3u || kind == 4u || kind == 8u) return 4u; // WiredHeadset
    return 8u;                                             // Speaker
}

static int32_t handle_audio_list_devices(
    WireCursor *c,
    uint8_t *out_ptr,
    size_t out_cap,
    BloodLinuxOsCallMeta *meta
) {
    if (!wc_finished(c)) {
        return finish_error(BLOOD_LINUX_OS_STATUS_INVALID_ARG, "unexpected list_devices payload", out_ptr, out_cap, meta);
    }

    uint8_t *def_sink = nullptr;
    size_t def_len = 0u;
    char *def_argv[] = {"pactl", "get-default-sink", nullptr};
    (void)run_cmd_capture(def_argv, nullptr, 0u, &def_sink, &def_len, 1024u);
    if (def_sink) {
        while (def_len > 0u && (def_sink[def_len - 1u] == '\n' || def_sink[def_len - 1u] == '\r')) {
            def_sink[--def_len] = '\0';
        }
    }

    uint8_t *sinks = nullptr;
    size_t sinks_len = 0u;
    char *list_argv[] = {"pactl", "list", "short", "sinks", nullptr};
    int exit_code = run_cmd_capture(list_argv, nullptr, 0u, &sinks, &sinks_len, 262144u);
    if (exit_code != 0) {
        free(def_sink);
        free(sinks);
        return finish_error(BLOOD_LINUX_OS_STATUS_UNAVAILABLE, "PipeWire/PulseAudio (pactl) unavailable", out_ptr, out_cap, meta);
    }

    WireBuf items = {0};
    uint32_t count = 0u;
    if (sinks && sinks_len > 0u) {
        char *cursor = (char *)sinks;
        while (*cursor != '\0' && count < 256u && !items.oom) {
            char *nl = strchr(cursor, '\n');
            if (nl) *nl = '\0';
            char *tab1 = strchr(cursor, '\t');
            if (tab1) {
                *tab1 = '\0';
                char *name = tab1 + 1;
                char *tab2 = strchr(name, '\t');
                if (tab2) *tab2 = '\0';
                bool is_active = def_sink && strcmp((const char *)def_sink, name) == 0;
                wb_str(&items, cursor);
                wb_str(&items, name);
                wb_u8(&items, classify_linux_audio_kind(name));
                wb_bool(&items, true);
                wb_bool(&items, false);
                wb_bool(&items, is_active);
                count++;
            }
            if (!nl) break;
            cursor = nl + 1;
        }
    }
    free(def_sink);
    free(sinks);

    if (items.oom) {
        wb_free(&items);
        return finish_error(BLOOD_LINUX_OS_STATUS_HOST_ERROR, "out of memory encoding audio devices", out_ptr, out_cap, meta);
    }

    WireBuf out = {0};
    wb_u32(&out, count);
    if (items.len > 0u && wb_reserve(&out, items.len)) {
        memcpy(out.data + out.len, items.data, items.len);
        out.len += items.len;
    }
    wb_free(&items);

    int32_t rc = out.oom
        ? finish_error(BLOOD_LINUX_OS_STATUS_HOST_ERROR, "out of memory encoding audio device list", out_ptr, out_cap, meta)
        : finish_response(BLOOD_LINUX_OS_STATUS_OK, out.data, (uint32_t)out.len, out_ptr, out_cap, meta);
    wb_free(&out);
    return rc;
}

static int32_t handle_audio_active_route(
    WireCursor *c,
    uint8_t *out_ptr,
    size_t out_cap,
    BloodLinuxOsCallMeta *meta
) {
    if (!wc_finished(c)) {
        return finish_error(BLOOD_LINUX_OS_STATUS_INVALID_ARG, "unexpected active_route payload", out_ptr, out_cap, meta);
    }
    uint8_t *def_sink = nullptr;
    size_t def_len = 0u;
    char *def_argv[] = {"pactl", "get-default-sink", nullptr};
    int exit_code = run_cmd_capture(def_argv, nullptr, 0u, &def_sink, &def_len, 1024u);
    if (exit_code != 0 || !def_sink) {
        free(def_sink);
        return finish_error(BLOOD_LINUX_OS_STATUS_UNAVAILABLE, "PipeWire/PulseAudio (pactl) unavailable", out_ptr, out_cap, meta);
    }
    while (def_len > 0u && (def_sink[def_len - 1u] == '\n' || def_sink[def_len - 1u] == '\r')) {
        def_sink[--def_len] = '\0';
    }
    uint32_t mask = classify_linux_audio_route((const char *)def_sink);
    free(def_sink);
    WireBuf wb = {0};
    wb_u32(&wb, mask);
    int32_t rc = wb.oom
        ? finish_error(BLOOD_LINUX_OS_STATUS_HOST_ERROR, "out of memory encoding audio route", out_ptr, out_cap, meta)
        : finish_response(BLOOD_LINUX_OS_STATUS_OK, wb.data, (uint32_t)wb.len, out_ptr, out_cap, meta);
    wb_free(&wb);
    return rc;
}

static int32_t handle_audio_set_route(
    WireCursor *c,
    uint8_t *out_ptr,
    size_t out_cap,
    BloodLinuxOsCallMeta *meta
) {
    uint32_t desired_mask = 0u;
    if (!wc_u32(c, &desired_mask) || desired_mask == 0u || !wc_finished(c)) {
        return finish_error(BLOOD_LINUX_OS_STATUS_INVALID_ARG, "invalid audio route mask", out_ptr, out_cap, meta);
    }

    uint8_t *sinks = nullptr;
    size_t sinks_len = 0u;
    char *list_argv[] = {"pactl", "list", "short", "sinks", nullptr};
    int exit_code = run_cmd_capture(list_argv, nullptr, 0u, &sinks, &sinks_len, 262144u);
    if (exit_code != 0 || !sinks) {
        free(sinks);
        return finish_error(BLOOD_LINUX_OS_STATUS_UNAVAILABLE, "PipeWire/PulseAudio (pactl) unavailable", out_ptr, out_cap, meta);
    }

    char *chosen = nullptr;
    char *cursor = (char *)sinks;
    while (*cursor != '\0') {
        char *nl = strchr(cursor, '\n');
        if (nl) *nl = '\0';
        char *tab1 = strchr(cursor, '\t');
        if (tab1) {
            char *name = tab1 + 1;
            char *tab2 = strchr(name, '\t');
            if (tab2) *tab2 = '\0';
            if (classify_linux_audio_route(name) == desired_mask) {
                chosen = strdup(name);
                break;
            }
        }
        if (!nl) break;
        cursor = nl + 1;
    }
    free(sinks);

    if (!chosen) {
        return finish_error(BLOOD_LINUX_OS_STATUS_UNAVAILABLE, "no matching PipeWire/PulseAudio sink found", out_ptr, out_cap, meta);
    }
    char *set_argv[] = {"pactl", "set-default-sink", "--", chosen, nullptr};
    int set_rc = run_cmd_capture(set_argv, nullptr, 0u, nullptr, nullptr, 0u);
    free(chosen);
    if (set_rc != 0) {
        return finish_error(BLOOD_LINUX_OS_STATUS_HOST_ERROR, "pactl set-default-sink failed", out_ptr, out_cap, meta);
    }
    return finish_response(BLOOD_LINUX_OS_STATUS_OK, nullptr, 0u, out_ptr, out_cap, meta);
}

#endif // defined(__linux__)

// ============================================================================
// Public C23 entry points
// ============================================================================

uint8_t blood_linux_os_has_session_bus(void) {
#if defined(__linux__)
    return get_session_bus() != nullptr ? 1u : 0u;
#else
    return 0u;
#endif
}

int32_t blood_linux_os_invoke(
    uint32_t opcode,
    const uint8_t *req_ptr,
    size_t req_len,
    uint8_t *out_ptr,
    size_t out_cap,
    BloodLinuxOsCallMeta *meta
) {
    if (!meta) return BLOOD_LINUX_OS_STATUS_INVALID_ARG;
    meta->status = BLOOD_LINUX_OS_STATUS_UNAVAILABLE;
    meta->payload_len = 0u;
    meta->overflow_token = 0u;

    if (req_len > MAX_FRAME_BYTES || (req_len > 0u && !req_ptr)) {
        return finish_error(BLOOD_LINUX_OS_STATUS_INVALID_ARG, "invalid request buffer", out_ptr, out_cap, meta);
    }

#if defined(__linux__)
    WireCursor cur = { .src = req_ptr, .len = req_len, .pos = 0u };
    switch (opcode) {
        case BLOOD_LINUX_OP_KEYSTORE_GET:
            return handle_keystore_get(&cur, out_ptr, out_cap, meta);
        case BLOOD_LINUX_OP_KEYSTORE_PUT:
            return handle_keystore_put(&cur, out_ptr, out_cap, meta);
        case BLOOD_LINUX_OP_KEYSTORE_DELETE:
            return handle_keystore_delete(&cur, out_ptr, out_cap, meta);
        case BLOOD_LINUX_OP_CLIPBOARD_GET:
            return handle_clipboard_get(&cur, out_ptr, out_cap, meta);
        case BLOOD_LINUX_OP_CLIPBOARD_SET:
            return handle_clipboard_set(&cur, out_ptr, out_cap, meta);
        case BLOOD_LINUX_OP_CLIPBOARD_CLEAR:
            return handle_clipboard_clear(&cur, out_ptr, out_cap, meta);
        case BLOOD_LINUX_OP_NOTIF_CREATE_CHANNEL:
            if (!wc_finished(&cur)) {
                return finish_error(BLOOD_LINUX_OS_STATUS_INVALID_ARG, "unexpected create_channel payload", out_ptr, out_cap, meta);
            }
            return finish_response(BLOOD_LINUX_OS_STATUS_OK, nullptr, 0u, out_ptr, out_cap, meta);
        case BLOOD_LINUX_OP_NOTIF_POST:
            return handle_notif_post(&cur, out_ptr, out_cap, meta);
        case BLOOD_LINUX_OP_NOTIF_CANCEL:
            return handle_notif_cancel(&cur, out_ptr, out_cap, meta);
        case BLOOD_LINUX_OP_NOTIF_CANCEL_ALL:
            return handle_notif_cancel_all(&cur, out_ptr, out_cap, meta);
        case BLOOD_LINUX_OP_SYS_OPEN_URL:
            return handle_sys_open_url(&cur, out_ptr, out_cap, meta);
        case BLOOD_LINUX_OP_SYS_PICK_PHOTO:
            return handle_sys_pick_file_or_photo(&cur, false, out_ptr, out_cap, meta);
        case BLOOD_LINUX_OP_SYS_PICK_FILE:
            return handle_sys_pick_file_or_photo(&cur, true, out_ptr, out_cap, meta);
        case BLOOD_LINUX_OP_AUDIO_LIST_DEVICES:
            return handle_audio_list_devices(&cur, out_ptr, out_cap, meta);
        case BLOOD_LINUX_OP_AUDIO_ACTIVE_ROUTE:
            return handle_audio_active_route(&cur, out_ptr, out_cap, meta);
        case BLOOD_LINUX_OP_AUDIO_SET_ROUTE:
            return handle_audio_set_route(&cur, out_ptr, out_cap, meta);
        default:
            return finish_error(BLOOD_LINUX_OS_STATUS_UNAVAILABLE, "unsupported Linux desktop opcode", out_ptr, out_cap, meta);
    }
#else
    (void)opcode;
    return finish_error(BLOOD_LINUX_OS_STATUS_UNAVAILABLE, "os.linux requires a Linux host", out_ptr, out_cap, meta);
#endif
}

int32_t blood_linux_os_take_overflow(
    uint64_t token,
    uint8_t *out_ptr,
    size_t out_cap
) {
    if (token == 0u || !out_ptr) return BLOOD_LINUX_OS_STATUS_INVALID_ARG;
    uint8_t *found_data = nullptr;
    uint32_t found_len = 0u;

    shim_lock();
    for (uint32_t i = 0u; i < OVERFLOW_SLOTS; ++i) {
        if (g_overflow[i].token == token) {
            if ((size_t)g_overflow[i].len > out_cap) {
                shim_unlock();
                return BLOOD_LINUX_OS_STATUS_INVALID_ARG;
            }
            found_data = g_overflow[i].data;
            found_len = g_overflow[i].len;
            g_overflow[i].token = 0u;
            g_overflow[i].data = nullptr;
            g_overflow[i].len = 0u;
            break;
        }
    }
    shim_unlock();

    if (!found_data) return BLOOD_LINUX_OS_STATUS_INVALID_ARG;
    if (found_len > 0u) memcpy(out_ptr, found_data, (size_t)found_len);
    free(found_data);
    return BLOOD_LINUX_OS_STATUS_OK;
}

int32_t blood_linux_os_echo_payload(
    const uint8_t *req_ptr,
    size_t req_len,
    uint8_t *out_ptr,
    size_t out_cap,
    BloodLinuxOsCallMeta *meta
) {
    if (!meta) return BLOOD_LINUX_OS_STATUS_INVALID_ARG;
    if (req_len > MAX_FRAME_BYTES || (req_len > 0u && !req_ptr)) {
        return finish_error(BLOOD_LINUX_OS_STATUS_INVALID_ARG, "invalid echo payload", out_ptr, out_cap, meta);
    }
    return finish_response(BLOOD_LINUX_OS_STATUS_OK, req_ptr, (uint32_t)req_len, out_ptr, out_cap, meta);
}

uint32_t blood_linux_os_abi_version(void) {
    return BLOOD_LINUX_OS_ABI_VERSION;
}

void blood_linux_os_struct_sizes(uint32_t *call_meta_size) {
    if (call_meta_size) *call_meta_size = (uint32_t)sizeof(BloodLinuxOsCallMeta);
}
