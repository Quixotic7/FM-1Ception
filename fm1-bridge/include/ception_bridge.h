/* FM-1CeptionBridge — on-flash vault and Ception SysEx (keep in sync with crates/fm1-bridge). */
#pragma once

#include <stdint.h>

#define CEPTION_BRIDGE_IDENTITY "FM-1_902"
#define CEPTION_BRIDGE_USB_NAME "FM-1CeptionBridge"

#define CEPTION_VAULT_BASE      0x093000u
#define CEPTION_VAULT_SECTORS   32u
#define CEPTION_VAULT_END       (CEPTION_VAULT_BASE + CEPTION_VAULT_SECTORS * 4096u)

#define CEPTION_MAGIC           0x43504252u /* "CPBR" little-endian in .magic field */

#define CEPTION_HDR_SIZE        64u
#define CEPTION_SESSION_OFF     64u
#define CEPTION_BRIDGE_PKG_OFF  128u
#define CEPTION_BRIDGE_PKG_MAX  (96u * 1024u)
#define CEPTION_GUEST_META_OFF  (CEPTION_BRIDGE_PKG_OFF + CEPTION_BRIDGE_PKG_MAX)

enum ception_restore_policy {
    CEPTION_POLICY_STICKY_GUEST = 0,
    CEPTION_POLICY_COLD_BOOT_HOME = 1,
    CEPTION_POLICY_USB_HOME = 2,
};

enum ception_session_state {
    CEPTION_SESSION_IDLE = 0,
    CEPTION_SESSION_GUEST_ACTIVE = 1,
    CEPTION_SESSION_RESTORE_PENDING = 2,
};

enum ception_op {
    CEPTION_OP_HELLO = 0x01,
    CEPTION_OP_GET_SESSION = 0x02,
    CEPTION_OP_SET_POLICY = 0x03,
    CEPTION_OP_STAGE_GUEST = 0x10,
    CEPTION_OP_COMMIT_SOFT_BOOT = 0x11,
    CEPTION_OP_ABORT = 0x12,
    CEPTION_OP_PANEL_EVENT = 0x20,
    CEPTION_OP_RESTORE_BRIDGE = 0x30,
};

#pragma pack(push, 1)
struct ception_vault_header {
    uint32_t magic;
    uint8_t version;
    uint8_t policy;
    uint8_t _pad[2];
    uint32_t bridge_pkg_len;
    uint16_t bridge_pkg_crc;
    uint16_t header_crc;
    uint8_t _rsv[48];
};

struct ception_session {
    uint8_t state;
    uint8_t _pad;
    uint16_t guest_pkg_crc;
    uint32_t soft_boot_count;
    char guest_identity[27];
    uint8_t _rsv[27];
};
#pragma pack(pop)