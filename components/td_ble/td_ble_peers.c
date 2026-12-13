#include "td_ble_peers.h"
#include <string.h>

/* Wire layout (little-endian):
 *   Header (8 bytes): magic "TDBP" (4), version (1), flags (1: bit0=receiver_on), count (1), reserved (1).
 *   Entries (count * 32 bytes): addr_type (1), addr_val (6), kind (1), flags (1: bit0=authenticated),
 *                               name (23, ASCII 0x20..0x7E, NUL-padded).
 *   Trailer (4 bytes): IEEE 802.3 CRC-32 over header + entries. */
#define PEERS_MAGIC_0      ((uint8_t)'T')
#define PEERS_MAGIC_1      ((uint8_t)'D')
#define PEERS_MAGIC_2      ((uint8_t)'B')
#define PEERS_MAGIC_3      ((uint8_t)'P')
#define PEERS_VERSION      1U
#define PEERS_HDR_SIZE     8U
#define PEERS_NAME_WIRE    (TD_BLE_PEER_NAME_MAX - 1U)
#define PEERS_ENTRY_SIZE   (9U + PEERS_NAME_WIRE)
#define PEERS_CRC_SIZE     4U
#define PEERS_WIRE_MAX     (PEERS_HDR_SIZE + TD_BLE_HID_PEERS_MAX * PEERS_ENTRY_SIZE + PEERS_CRC_SIZE)

_Static_assert(TD_BLE_HID_PEERS_MAX < TD_BLE_MAX_BONDS,
               "HID peers must reserve bond slots for the phone controller");
_Static_assert(PEERS_ENTRY_SIZE == 32U, "expected 32-byte wire peer record");
_Static_assert(PEERS_WIRE_MAX == 204U, "expected 204-byte maximum wire blob");
_Static_assert(PEERS_WIRE_MAX <= TD_BLE_PEERS_BLOB_MAX,
               "maximum wire blob exceeds TD_BLE_PEERS_BLOB_MAX");

static const uint8_t k_addr_type_norm[4] = {
    TD_BLE_ADDR_PUBLIC,
    TD_BLE_ADDR_RANDOM,
    TD_BLE_ADDR_PUBLIC,
    TD_BLE_ADDR_RANDOM,
};

static const struct {
    const char *name;
    uint8_t type;
} k_addr_type_names[] = {
    {"pub", TD_BLE_ADDR_PUBLIC},
    {"rnd", TD_BLE_ADDR_RANDOM},
};

static const char *const k_peer_kind_names[] = {
    [TD_BLE_PEER_UNKNOWN] = "-",
    [TD_BLE_PEER_KBD]     = "kbd",
    [TD_BLE_PEER_MOUSE]   = "mouse",
    [TD_BLE_PEER_COMBO]   = "combo",
};

static uint32_t crc32_ieee(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc >> 1) ^ (0xEDB88320U & (0U - (crc & 1U)));
        }
    }
    return ~crc;
}

static void write_le32(uint8_t out[4], uint32_t v)
{
    out[0] = (uint8_t)(v & 0xFFU);
    out[1] = (uint8_t)((v >> 8) & 0xFFU);
    out[2] = (uint8_t)((v >> 16) & 0xFFU);
    out[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static uint32_t read_le32(const uint8_t in[4])
{
    return (uint32_t)in[0]
         | ((uint32_t)in[1] << 8)
         | ((uint32_t)in[2] << 16)
         | ((uint32_t)in[3] << 24);
}

static int hex_nibble(char ch)
{
    if (ch >= '0' && ch <= '9') { return ch - '0'; }
    if (ch >= 'a' && ch <= 'f') { return ch - 'a' + 10; }
    if (ch >= 'A' && ch <= 'F') { return ch - 'A' + 10; }
    return -1;
}

/* ---- Address and peer formatting helpers ---- */

uint8_t td_ble_addr_norm_type(uint8_t raw_type)
{
    return raw_type < sizeof(k_addr_type_norm) ? k_addr_type_norm[raw_type] : TD_BLE_ADDR_INVALID;
}

bool td_ble_addr_equal(const td_ble_addr_t *a, const td_ble_addr_t *b)
{
    if (!a || !b) { return false; }
    uint8_t ta = td_ble_addr_norm_type(a->type);
    uint8_t tb = td_ble_addr_norm_type(b->type);
    if (ta == TD_BLE_ADDR_INVALID || ta != tb) { return false; }
    return memcmp(a->val, b->val, sizeof(a->val)) == 0;
}

void td_ble_addr_format(const td_ble_addr_t *a, char out[18])
{
    static const char hex[] = "0123456789abcdef";
    static const uint8_t zero[6] = {0};
    if (!out) { return; }
    const uint8_t *v = a ? a->val : zero;
    size_t p = 0;
    for (int i = 5; i >= 0; i--) {
        if (i != 5) { out[p++] = ':'; }
        out[p++] = hex[(v[i] >> 4) & 0x0FU];
        out[p++] = hex[v[i] & 0x0FU];
    }
    out[p] = '\0';
}

bool td_ble_addr_parse(const char *text, uint8_t val[6])
{
    if (!text || !val) { return false; }
    uint8_t tmp[6];
    size_t pos = 0;
    for (int i = 0; i < 6; i++) {
        if (i > 0) {
            if (text[pos] != ':') { return false; }
            pos++;
        }
        int hi = hex_nibble(text[pos]);
        if (hi < 0) { return false; }
        pos++;
        int lo = hex_nibble(text[pos]);
        if (lo < 0) { return false; }
        pos++;
        tmp[5 - i] = (uint8_t)((hi << 4) | lo);
    }
    if (text[pos] != '\0') { return false; }
    memcpy(val, tmp, sizeof(tmp));
    return true;
}

const char *td_ble_addr_type_name(uint8_t type)
{
    uint8_t norm = td_ble_addr_norm_type(type);
    for (size_t i = 0; i < sizeof(k_addr_type_names) / sizeof(k_addr_type_names[0]); i++) {
        if (k_addr_type_names[i].type == norm) { return k_addr_type_names[i].name; }
    }
    return "?";
}

bool td_ble_addr_type_parse(const char *text, uint8_t *out)
{
    if (!text || !out) { return false; }
    for (size_t i = 0; i < sizeof(k_addr_type_names) / sizeof(k_addr_type_names[0]); i++) {
        if (strcmp(text, k_addr_type_names[i].name) == 0) {
            *out = k_addr_type_names[i].type;
            return true;
        }
    }
    return false;
}

const char *td_ble_peer_kind_name(uint8_t kind)
{
    if (kind < sizeof(k_peer_kind_names) / sizeof(k_peer_kind_names[0])) {
        return k_peer_kind_names[kind];
    }
    return "-";
}

void td_ble_peer_clean_name(const char *in, size_t in_len, char out[TD_BLE_PEER_NAME_MAX])
{
    if (!out) { return; }
    size_t len = 0;
    if (in) {
        for (size_t i = 0; i < in_len && len < TD_BLE_PEER_NAME_MAX - 1U; i++) {
            uint8_t c = (uint8_t)in[i];
            if (c == '\0') { break; }
            if (c == '\r' || c == '\n') { continue; }
            char ch = (c >= 0x20U && c <= 0x7EU) ? (char)c : '?';
            if (len == 0 && ch == ' ') { continue; }
            out[len++] = ch;
        }
    }
    while (len > 0 && out[len - 1U] == ' ') { len--; }
    memset(out + len, 0, TD_BLE_PEER_NAME_MAX - len);
}

/* ---- Peer table operations ---- */

void td_ble_peers_init(td_ble_peer_table_t *t)
{
    if (!t) { return; }
    memset(t, 0, sizeof(*t));
}

int td_ble_peers_find(const td_ble_peer_table_t *t, const td_ble_addr_t *addr)
{
    if (!t || !addr) { return -1; }
    uint8_t n = t->count <= TD_BLE_HID_PEERS_MAX ? t->count : TD_BLE_HID_PEERS_MAX;
    for (uint8_t i = 0; i < n; i++) {
        if (td_ble_addr_equal(&t->peers[i].addr, addr)) { return (int)i; }
    }
    return -1;
}

bool td_ble_peers_upsert(td_ble_peer_table_t *t, const td_ble_peer_t *peer)
{
    if (!t || !peer || t->count > TD_BLE_HID_PEERS_MAX) { return false; }
    uint8_t norm_type = td_ble_addr_norm_type(peer->addr.type);
    if (norm_type == TD_BLE_ADDR_INVALID || peer->kind > TD_BLE_PEER_COMBO) { return false; }

    td_ble_peer_t clean;
    memset(&clean, 0, sizeof(clean));
    clean.addr.type = norm_type;
    memcpy(clean.addr.val, peer->addr.val, sizeof(clean.addr.val));
    clean.kind = peer->kind;
    clean.authenticated = peer->authenticated;
    td_ble_peer_clean_name(peer->name, sizeof(peer->name), clean.name);

    int idx = td_ble_peers_find(t, &clean.addr);
    if (idx >= 0) {
        t->peers[idx] = clean;
        return true;
    }
    if (t->count >= TD_BLE_HID_PEERS_MAX) { return false; }
    t->peers[t->count++] = clean;
    return true;
}

bool td_ble_peers_remove(td_ble_peer_table_t *t, const td_ble_addr_t *addr)
{
    if (!t || !addr || t->count > TD_BLE_HID_PEERS_MAX) { return false; }
    int idx = td_ble_peers_find(t, addr);
    if (idx < 0) { return false; }
    size_t pos = (size_t)idx;
    if (pos + 1U < t->count) {
        memmove(&t->peers[pos], &t->peers[pos + 1U],
                (t->count - pos - 1U) * sizeof(t->peers[0]));
    }
    t->count--;
    memset(&t->peers[t->count], 0, sizeof(t->peers[0]));
    return true;
}

/* ---- Deterministic versioned NVS blob codec ---- */

size_t td_ble_peers_encode(const td_ble_peer_table_t *t, uint8_t *out, size_t cap)
{
    if (!t || !out || t->count > TD_BLE_HID_PEERS_MAX) { return 0; }
    size_t total = PEERS_HDR_SIZE + (size_t)t->count * PEERS_ENTRY_SIZE + PEERS_CRC_SIZE;
    if (cap < total) { return 0; }

    /* Validate all peers and reject duplicates before writing to out. */
    td_ble_addr_t seen[TD_BLE_HID_PEERS_MAX];
    for (uint8_t i = 0; i < t->count; i++) {
        uint8_t norm_type = td_ble_addr_norm_type(t->peers[i].addr.type);
        if (norm_type == TD_BLE_ADDR_INVALID || t->peers[i].kind > TD_BLE_PEER_COMBO) { return 0; }
        seen[i].type = norm_type;
        memcpy(seen[i].val, t->peers[i].addr.val, sizeof(seen[i].val));
        for (uint8_t j = 0; j < i; j++) {
            if (td_ble_addr_equal(&seen[j], &seen[i])) { return 0; }
        }
    }

    out[0] = PEERS_MAGIC_0;
    out[1] = PEERS_MAGIC_1;
    out[2] = PEERS_MAGIC_2;
    out[3] = PEERS_MAGIC_3;
    out[4] = PEERS_VERSION;
    out[5] = t->receiver_on ? 0x01U : 0x00U;
    out[6] = t->count;
    out[7] = 0x00U;

    for (uint8_t i = 0; i < t->count; i++) {
        uint8_t *e = out + PEERS_HDR_SIZE + (size_t)i * PEERS_ENTRY_SIZE;
        char clean_name[TD_BLE_PEER_NAME_MAX];
        td_ble_peer_clean_name(t->peers[i].name, sizeof(t->peers[i].name), clean_name);
        e[0] = seen[i].type;
        memcpy(e + 1, seen[i].val, sizeof(seen[i].val));
        e[7] = t->peers[i].kind;
        e[8] = t->peers[i].authenticated ? 0x01U : 0x00U;
        memcpy(e + 9, clean_name, PEERS_NAME_WIRE);
    }

    uint32_t crc = crc32_ieee(out, total - PEERS_CRC_SIZE);
    write_le32(out + total - PEERS_CRC_SIZE, crc);
    return total;
}

static bool valid_wire_name(const uint8_t raw[PEERS_NAME_WIRE])
{
    size_t len = 0;
    while (len < PEERS_NAME_WIRE && raw[len] != 0x00U) {
        if (raw[len] < 0x20U || raw[len] > 0x7EU) { return false; }
        len++;
    }
    if (len > 0 && (raw[0] == ' ' || raw[len - 1U] == ' ')) { return false; }
    for (size_t i = len; i < PEERS_NAME_WIRE; i++) {
        if (raw[i] != 0x00U) { return false; }
    }
    return true;
}

bool td_ble_peers_decode(const uint8_t *data, size_t len, td_ble_peer_table_t *out)
{
    if (!out) { return false; }
    td_ble_peers_init(out);
    if (!data || len < PEERS_HDR_SIZE + PEERS_CRC_SIZE || len > PEERS_WIRE_MAX) { return false; }
    if (data[0] != PEERS_MAGIC_0 || data[1] != PEERS_MAGIC_1 ||
        data[2] != PEERS_MAGIC_2 || data[3] != PEERS_MAGIC_3) { return false; }
    if (data[4] != PEERS_VERSION) { return false; }
    if ((data[5] & ~0x01U) != 0U) { return false; }
    uint8_t count = data[6];
    if (count > TD_BLE_HID_PEERS_MAX || data[7] != 0x00U) { return false; }

    size_t expected = PEERS_HDR_SIZE + (size_t)count * PEERS_ENTRY_SIZE + PEERS_CRC_SIZE;
    if (len != expected) { return false; }
    uint32_t want_crc = read_le32(data + expected - PEERS_CRC_SIZE);
    if (crc32_ieee(data, expected - PEERS_CRC_SIZE) != want_crc) { return false; }

    td_ble_peer_table_t tmp;
    td_ble_peers_init(&tmp);
    tmp.receiver_on = (data[5] & 0x01U) != 0U;

    for (uint8_t i = 0; i < count; i++) {
        const uint8_t *e = data + PEERS_HDR_SIZE + (size_t)i * PEERS_ENTRY_SIZE;
        if (e[0] != TD_BLE_ADDR_PUBLIC && e[0] != TD_BLE_ADDR_RANDOM) { return false; }
        if (e[7] > TD_BLE_PEER_COMBO || (e[8] & ~0x01U) != 0U) { return false; }
        if (!valid_wire_name(e + 9)) { return false; }

        td_ble_peer_t p;
        memset(&p, 0, sizeof(p));
        p.addr.type = e[0];
        memcpy(p.addr.val, e + 1, sizeof(p.addr.val));
        p.kind = e[7];
        p.authenticated = (e[8] & 0x01U) != 0U;
        memcpy(p.name, e + 9, PEERS_NAME_WIRE);
        p.name[PEERS_NAME_WIRE] = '\0';

        if (td_ble_peers_find(&tmp, &p.addr) >= 0) { return false; }
        tmp.peers[tmp.count++] = p;
    }

    *out = tmp;
    return true;
}

/* ---- Bond-slot eviction policy ---- */

bool td_ble_peers_pick_evict(const td_ble_peer_table_t *hid_peers,
                             const td_ble_addr_t *bonded_oldest_first, size_t bonded_count,
                             bool incoming_is_hid, size_t *evict_index)
{
    if (incoming_is_hid || !hid_peers || !bonded_oldest_first || !evict_index || bonded_count == 0) {
        return false;
    }
    for (size_t i = 0; i < bonded_count; i++) {
        if (td_ble_peers_find(hid_peers, &bonded_oldest_first[i]) < 0) {
            *evict_index = i;
            return true;
        }
    }
    return false;
}

/* ---- Scan-result list helpers ---- */

void td_ble_scan_init(td_ble_scan_list_t *list)
{
    if (!list) { return; }
    memset(list, 0, sizeof(*list));
}

int td_ble_scan_find(const td_ble_scan_list_t *list, const td_ble_addr_t *addr)
{
    if (!list || !addr) { return -1; }
    uint8_t n = list->count <= TD_BLE_SCAN_MAX ? list->count : TD_BLE_SCAN_MAX;
    for (uint8_t i = 0; i < n; i++) {
        if (td_ble_addr_equal(&list->devs[i].addr, addr)) { return (int)i; }
    }
    return -1;
}

int td_ble_scan_find_val(const td_ble_scan_list_t *list, const uint8_t val[6])
{
    if (!list || !val) { return -1; }
    uint8_t n = list->count <= TD_BLE_SCAN_MAX ? list->count : TD_BLE_SCAN_MAX;
    for (uint8_t i = 0; i < n; i++) {
        if (memcmp(list->devs[i].addr.val, val, sizeof(list->devs[i].addr.val)) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static bool scan_better(const td_ble_scan_dev_t *a, const td_ble_scan_dev_t *b)
{
    if (a->is_hid != b->is_hid) { return a->is_hid; }
    return a->rssi > b->rssi;
}

static void scan_sort(td_ble_scan_list_t *list)
{
    for (size_t i = 1; i < list->count; i++) {
        td_ble_scan_dev_t cur = list->devs[i];
        size_t j = i;
        while (j > 0 && scan_better(&cur, &list->devs[j - 1U])) {
            list->devs[j] = list->devs[j - 1U];
            j--;
        }
        list->devs[j] = cur;
    }
}

void td_ble_scan_merge(td_ble_scan_list_t *list, const td_ble_addr_t *addr,
                       int8_t rssi, uint8_t kind, bool is_hid,
                       const char *name, size_t name_len)
{
    if (!list || !addr || list->count > TD_BLE_SCAN_MAX) { return; }
    uint8_t norm_type = td_ble_addr_norm_type(addr->type);
    if (norm_type == TD_BLE_ADDR_INVALID) { return; }
    uint8_t clean_kind = kind <= TD_BLE_PEER_COMBO ? kind : TD_BLE_PEER_UNKNOWN;

    td_ble_scan_dev_t incoming;
    memset(&incoming, 0, sizeof(incoming));
    incoming.addr.type = norm_type;
    memcpy(incoming.addr.val, addr->val, sizeof(incoming.addr.val));
    incoming.rssi = rssi;
    incoming.kind = clean_kind;
    incoming.is_hid = is_hid;
    td_ble_peer_clean_name(name, name_len, incoming.name);

    int idx = td_ble_scan_find(list, &incoming.addr);
    if (idx >= 0) {
        td_ble_scan_dev_t *d = &list->devs[idx];
        d->rssi = rssi;
        if (is_hid) { d->is_hid = true; }
        /* KBD (1) | MOUSE (2) == COMBO (3); UNKNOWN (0) never downgrades a known kind. */
        d->kind |= clean_kind;
        if (incoming.name[0] != '\0' &&
            (d->name[0] == '\0' || strlen(incoming.name) >= strlen(d->name))) {
            memcpy(d->name, incoming.name, sizeof(d->name));
        }
        scan_sort(list);
        return;
    }

    if (list->count < TD_BLE_SCAN_MAX) {
        list->devs[list->count++] = incoming;
        scan_sort(list);
        return;
    }

    size_t worst = 0;
    for (size_t i = 1; i < TD_BLE_SCAN_MAX; i++) {
        if (scan_better(&list->devs[worst], &list->devs[i])) { worst = i; }
    }
    if (scan_better(&incoming, &list->devs[worst])) {
        list->devs[worst] = incoming;
        scan_sort(list);
    }
}
