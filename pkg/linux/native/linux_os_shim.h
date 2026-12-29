#ifndef BLOOD_LINUX_OS_SHIM_H
#define BLOOD_LINUX_OS_SHIM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Binary wire protocol version shared between Blood `os.linux` and the C23 Linux shim.
#define BLOOD_LINUX_OS_ABI_VERSION 1u

// Status codes matching pkg/os/error.blood.
#define BLOOD_LINUX_OS_STATUS_OK                 0
#define BLOOD_LINUX_OS_STATUS_NOT_ATTACHED      -1
#define BLOOD_LINUX_OS_STATUS_PERMISSION_DENIED -2
#define BLOOD_LINUX_OS_STATUS_UNAVAILABLE       -3
#define BLOOD_LINUX_OS_STATUS_INVALID_ARG       -4
#define BLOOD_LINUX_OS_STATUS_CANCELLED         -5
#define BLOOD_LINUX_OS_STATUS_HOST_ERROR        -6
#define BLOOD_LINUX_OS_STATUS_AUTH_FAILED       -7
#define BLOOD_LINUX_OS_STATUS_MORE_DATA          1
#define BLOOD_LINUX_OS_STATUS_EMPTY              2

// Opcodes matching pkg/linux/*.blood.
#define BLOOD_LINUX_OP_KEYSTORE_GET          0x0101u
#define BLOOD_LINUX_OP_KEYSTORE_PUT          0x0102u
#define BLOOD_LINUX_OP_KEYSTORE_DELETE       0x0103u

#define BLOOD_LINUX_OP_CLIPBOARD_GET         0x0201u
#define BLOOD_LINUX_OP_CLIPBOARD_SET         0x0202u
#define BLOOD_LINUX_OP_CLIPBOARD_CLEAR       0x0203u

#define BLOOD_LINUX_OP_NOTIF_CREATE_CHANNEL  0x0301u
#define BLOOD_LINUX_OP_NOTIF_POST            0x0302u
#define BLOOD_LINUX_OP_NOTIF_CANCEL          0x0303u
#define BLOOD_LINUX_OP_NOTIF_CANCEL_ALL      0x0304u

#define BLOOD_LINUX_OP_SYS_OPEN_URL          0x0403u
#define BLOOD_LINUX_OP_SYS_PICK_PHOTO        0x0404u
#define BLOOD_LINUX_OP_SYS_PICK_FILE         0x0407u

#define BLOOD_LINUX_OP_AUDIO_LIST_DEVICES    0x0803u
#define BLOOD_LINUX_OP_AUDIO_ACTIVE_ROUTE    0x0804u
#define BLOOD_LINUX_OP_AUDIO_SET_ROUTE       0x0805u

// Exact 16-byte C ABI call metadata matching Blood `NativeCallMeta`.
typedef struct BloodLinuxOsCallMeta {
    int32_t status;
    uint32_t payload_len;
    uint64_t overflow_token;
} BloodLinuxOsCallMeta;

// Probes whether a Linux D-Bus session bus (`libdbus-1.so.3` + `DBUS_SESSION_BUS_ADDRESS`) is reachable.
uint8_t blood_linux_os_has_session_bus(void);

// Dispatches a binary-framed Linux desktop request (Secret Service, Clipboard, Notifications,
// XDG Portals, or PipeWire/PulseAudio).
int32_t blood_linux_os_invoke(
    uint32_t opcode,
    const uint8_t *req_ptr,
    size_t req_len,
    uint8_t *out_ptr,
    size_t out_cap,
    BloodLinuxOsCallMeta *meta
);

// Copies and frees a retained overflow buffer produced by blood_linux_os_invoke().
int32_t blood_linux_os_take_overflow(
    uint64_t token,
    uint8_t *out_ptr,
    size_t out_cap
);

// Echoes payload through the exact fast-path + overflow buffer slab for offline C23 ABI testing.
int32_t blood_linux_os_echo_payload(
    const uint8_t *req_ptr,
    size_t req_len,
    uint8_t *out_ptr,
    size_t out_cap,
    BloodLinuxOsCallMeta *meta
);

// Returns BLOOD_LINUX_OS_ABI_VERSION.
uint32_t blood_linux_os_abi_version(void);

// Writes sizeof(BloodLinuxOsCallMeta) for ABI verification.
void blood_linux_os_struct_sizes(uint32_t *call_meta_size);

#ifdef __cplusplus
}
#endif

#endif // BLOOD_LINUX_OS_SHIM_H
