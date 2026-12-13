/* Pure-C BLE HID peer registry, versioned NVS blob codec, address helpers, bond eviction policy,
 * and scan-result merger. No NimBLE or ESP-IDF headers; host-tested under ASan/UBSan. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TD_BLE_HID_PEERS_MAX   6U    /* leaves TD_BLE_MAX_BONDS - TD_BLE_HID_PEERS_MAX = 2 bond slots for phone */
#define TD_BLE_MAX_BONDS       8U    /* matches CONFIG_BT_NIMBLE_MAX_BONDS */
#define TD_BLE_PEER_NAME_MAX   24U   /* bytes including terminating NUL (up to 23 printable ASCII chars) */
#define TD_BLE_PEERS_BLOB_MAX  256U  /* upper bound on serialized NVS blob size (exact max is 204 bytes) */
#define TD_BLE_ADDR_INVALID    0xFFU
#define TD_BLE_SCAN_MAX        16U

typedef enum {
    TD_BLE_ADDR_PUBLIC = 0,
    TD_BLE_ADDR_RANDOM = 1,
} td_ble_addr_type_t;

typedef enum {
    TD_BLE_PEER_UNKNOWN = 0,
    TD_BLE_PEER_KBD     = 1,
    TD_BLE_PEER_MOUSE   = 2,
    TD_BLE_PEER_COMBO   = 3,
} td_ble_peer_kind_t;

typedef struct {
    uint8_t type;    /* canonical: TD_BLE_ADDR_PUBLIC (0) or TD_BLE_ADDR_RANDOM (1) */
    uint8_t val[6];  /* little-endian: val[5] is MSB printed first, matching NimBLE ble_addr_t */
} td_ble_addr_t;

typedef struct {
    td_ble_addr_t addr;
    uint8_t kind;    /* td_ble_peer_kind_t */
    bool authenticated;
    char name[TD_BLE_PEER_NAME_MAX];
} td_ble_peer_t;

typedef struct {
    bool receiver_on;
    uint8_t count;
    td_ble_peer_t peers[TD_BLE_HID_PEERS_MAX];
} td_ble_peer_table_t;

typedef struct {
    td_ble_addr_t addr;
    int8_t rssi;
    uint8_t kind;    /* td_ble_peer_kind_t */
    bool is_hid;
    char name[TD_BLE_PEER_NAME_MAX];
} td_ble_scan_dev_t;

typedef struct {
    uint8_t count;
    td_ble_scan_dev_t devs[TD_BLE_SCAN_MAX];
} td_ble_scan_list_t;

/* ---- Address and peer formatting helpers ---- */

/* Maps NimBLE address types 0,2 -> PUBLIC (0), 1,3 -> RANDOM (1), anything else -> TD_BLE_ADDR_INVALID (0xFF). */
uint8_t td_ble_addr_norm_type(uint8_t raw_type);

/* Compares two addresses after normalizing their types; returns false if either pointer is NULL or type is invalid. */
bool td_ble_addr_equal(const td_ble_addr_t *a, const td_ble_addr_t *b);

/* Formats a->val[5..0] as lowercase "aa:bb:cc:dd:ee:ff" + NUL. */
void td_ble_addr_format(const td_ble_addr_t *a, char out[18]);

/* Strictly parses 17-char "xx:xx:xx:xx:xx:xx" (upper or lower hex) into val[5..0]; leaves val untouched on failure. */
bool td_ble_addr_parse(const char *text, uint8_t val[6]);

/* Returns "pub", "rnd", or "?" (accepts raw NimBLE types 0..3 via normalization). */
const char *td_ble_addr_type_name(uint8_t type);

/* Parses exact "pub" -> TD_BLE_ADDR_PUBLIC or "rnd" -> TD_BLE_ADDR_RANDOM. */
bool td_ble_addr_type_parse(const char *text, uint8_t *out);

/* Returns "kbd", "mouse", "combo", or "-". */
const char *td_ble_peer_kind_name(uint8_t kind);

/* Produces a reply-safe ASCII name: stops at NUL, strips CR/LF and leading/trailing spaces,
 * replaces other control/non-ASCII bytes with '?', truncates to TD_BLE_PEER_NAME_MAX - 1 chars + NUL.
 * Safe to call in place (in == out). */
void td_ble_peer_clean_name(const char *in, size_t in_len, char out[TD_BLE_PEER_NAME_MAX]);

/* ---- Peer table operations ---- */

void td_ble_peers_init(td_ble_peer_table_t *t);

/* Index in [0, t->count) or -1 if absent; normalizes address types before comparing. */
int td_ble_peers_find(const td_ble_peer_table_t *t, const td_ble_addr_t *addr);

/* Updates matching peer in place or appends if room; normalizes addr type and cleans name.
 * Returns false if invalid arguments/type/kind or table is full. */
bool td_ble_peers_upsert(td_ble_peer_table_t *t, const td_ble_peer_t *peer);

/* Removes matching peer and compacts preserving order; returns false if not present. */
bool td_ble_peers_remove(td_ble_peer_table_t *t, const td_ble_addr_t *addr);

/* ---- Deterministic versioned NVS blob codec ---- */

/* Encodes t into out[0..cap) with magic, version, and CRC-32; returns bytes written or 0 on error/short buffer. */
size_t td_ble_peers_encode(const td_ble_peer_table_t *t, uint8_t *out, size_t cap);

/* Verifies magic, version, length, bounds, field validity, uniqueness, and CRC-32.
 * On any failure zeroes *out (empty, receiver_on = false) and returns false. */
bool td_ble_peers_decode(const uint8_t *data, size_t len, td_ble_peer_table_t *out);

/* ---- Bond-slot eviction policy (used by NimBLE store_status_cb) ---- */

/* Decides which existing bond in bonded_oldest_first[0..bonded_count) may be evicted on store overflow.
 * - If incoming_is_hid is true: NEVER evicts any bond (returns false; caller rejects with BLE_HS_ESTORE_CAP).
 * - If incoming_is_hid is false (phone pairing): NEVER evicts any address present in hid_peers; selects the
 *   oldest bond not in hid_peers and sets *evict_index. Returns false if none can be evicted. */
bool td_ble_peers_pick_evict(const td_ble_peer_table_t *hid_peers,
                             const td_ble_addr_t *bonded_oldest_first, size_t bonded_count,
                             bool incoming_is_hid, size_t *evict_index);

/* ---- Scan-result list helpers ---- */

void td_ble_scan_init(td_ble_scan_list_t *list);

/* Finds an entry matching normalized (type, val), or -1 if absent. */
int td_ble_scan_find(const td_ble_scan_list_t *list, const td_ble_addr_t *addr);

/* Finds an entry by its 6-byte address regardless of address type (e.g. for `bt pair <addr>`), or -1 if absent. */
int td_ble_scan_find_val(const td_ble_scan_list_t *list, const uint8_t val[6]);

/* Merges an ADV or SCAN_RSP observation into list (keeping HID entries before non-HID, then descending RSSI).
 * Upgrades kind/is_hid and merges non-empty names across packets from the same address.
 * When full, HID replaces the weakest non-HID; otherwise replaces the weakest entry in the same class only if stronger. */
void td_ble_scan_merge(td_ble_scan_list_t *list, const td_ble_addr_t *addr,
                       int8_t rssi, uint8_t kind, bool is_hid,
                       const char *name, size_t name_len);
