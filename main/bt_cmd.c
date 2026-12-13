/* Pure-C parser, reply formatter, and ops dispatcher for the `bt` BLE HID command family.
 * References: Bluetooth HOGP 1.0, HIDS 1.0, USB HID 1.11. */
#include "bt_cmd.h"

#include <stdio.h>
#include <string.h>

#if defined(__has_include)
#if __has_include("sdkconfig.h")
#include "sdkconfig.h"
#endif
#endif

#define BT_GENERAL_USAGE \
    "bt, bt scan|found|peers, bt pair <addr> [pub|rnd], bt connect|forget <addr>, " \
    "bt disconnect <addr>|all, or bt receiver on|off|dry"

_Static_assert(sizeof("error expected " BT_GENERAL_USAGE) - 1U <= BT_CMD_LINE_MAX,
               "general bt usage line must fit in BT_CMD_LINE_MAX");

/* ---- Word splitting & pure subcommand parsers ---- */

/* Split arg into at most max single-space-separated words (no leading, double, or trailing spaces). */
static size_t split_words(const char *arg, const char *w[], size_t wl[], size_t max)
{
    size_t n = 0;
    for (const char *p = arg; *p;) {
        size_t len = strcspn(p, " ");
        if (!len || n == max) { return 0; }
        w[n] = p;
        wl[n++] = len;
        p += len;
        if (*p == ' ' && !*++p) { return 0; }
    }
    return n;
}

static bool parse_addr_word(const char *word, size_t len, uint8_t val[6])
{
    if (len != 17U) { return false; }
    char buf[18];
    memcpy(buf, word, 17U);
    buf[17] = '\0';
    return td_ble_addr_parse(buf, val);
}

static bool parse_none(const char *rest, bt_cmd_t *out)
{
    (void)out;
    return !rest || !rest[0];
}

static bool parse_pair(const char *rest, bt_cmd_t *out)
{
    const char *w[2];
    size_t wl[2];
    size_t n = split_words(rest, w, wl, 2);
    if (n != 1U && n != 2U) { return false; }
    if (!parse_addr_word(w[0], wl[0], out->addr.val)) { return false; }
    out->addr.type = TD_BLE_ADDR_INVALID;
    if (n == 2U) {
        if (wl[1] >= 8U) { return false; }
        char type_word[8];
        memcpy(type_word, w[1], wl[1]);
        type_word[wl[1]] = '\0';
        if (!td_ble_addr_type_parse(type_word, &out->addr.type)) { return false; }
    }
    return true;
}

static bool parse_addr_only(const char *rest, bt_cmd_t *out)
{
    const char *w[1];
    size_t wl[1];
    if (split_words(rest, w, wl, 1) != 1U) { return false; }
    if (!parse_addr_word(w[0], wl[0], out->addr.val)) { return false; }
    out->addr.type = TD_BLE_ADDR_INVALID;
    return true;
}

static bool parse_disconnect(const char *rest, bt_cmd_t *out)
{
    const char *w[1];
    size_t wl[1];
    if (split_words(rest, w, wl, 1) != 1U) { return false; }
    if (wl[0] == 3U && memcmp(w[0], "all", 3U) == 0) {
        out->all = true;
        return true;
    }
    if (!parse_addr_word(w[0], wl[0], out->addr.val)) { return false; }
    out->addr.type = TD_BLE_ADDR_INVALID;
    out->all = false;
    return true;
}

static const struct {
    const char *name;
    td_ble_hid_rx_mode_t mode;
} k_rx_arg_modes[] = {
    {"on", TD_BLE_HID_RX_ON},
    {"off", TD_BLE_HID_RX_OFF},
    {"dry", TD_BLE_HID_RX_DRY},
};

static bool parse_receiver(const char *rest, bt_cmd_t *out)
{
    const char *w[1];
    size_t wl[1];
    if (split_words(rest, w, wl, 1) != 1U) { return false; }
    for (size_t i = 0; i < sizeof(k_rx_arg_modes) / sizeof(k_rx_arg_modes[0]); i++) {
        if (strlen(k_rx_arg_modes[i].name) == wl[0] &&
            memcmp(k_rx_arg_modes[i].name, w[0], wl[0]) == 0) {
            out->rx_mode = k_rx_arg_modes[i].mode;
            return true;
        }
    }
    return false;
}

typedef struct {
    const char *name;
    bt_cmd_kind_t kind;
    const char *usage;
    bool (*parse)(const char *rest, bt_cmd_t *out);
} bt_sub_def_t;

static const bt_sub_def_t k_bt_subs[] = {
    {"scan",       BT_CMD_SCAN,       "bt scan",                  parse_none},
    {"found",      BT_CMD_FOUND,      "bt found",                 parse_none},
    {"pair",       BT_CMD_PAIR,       "bt pair <addr> [pub|rnd]", parse_pair},
    {"connect",    BT_CMD_CONNECT,    "bt connect <addr>",        parse_addr_only},
    {"disconnect", BT_CMD_DISCONNECT, "bt disconnect <addr>|all", parse_disconnect},
    {"forget",     BT_CMD_FORGET,     "bt forget <addr>",         parse_addr_only},
    {"peers",      BT_CMD_PEERS,      "bt peers",                 parse_none},
    {"receiver",   BT_CMD_RECEIVER,   "bt receiver on|off|dry",   parse_receiver},
};

static const bt_sub_def_t *find_sub(const char *word, size_t len)
{
    if (!word || !len) { return NULL; }
    for (size_t i = 0; i < sizeof(k_bt_subs) / sizeof(k_bt_subs[0]); i++) {
        if (strlen(k_bt_subs[i].name) == len && memcmp(k_bt_subs[i].name, word, len) == 0) {
            return &k_bt_subs[i];
        }
    }
    return NULL;
}

const char *bt_cmd_usage(void) { return BT_GENERAL_USAGE; }

bt_parse_err_t bt_cmd_parse_sub(const char *sub, const char *arg, bt_cmd_t *out, const char **usage)
{
    if (out) {
        memset(out, 0, sizeof(*out));
        out->addr.type = TD_BLE_ADDR_INVALID;
    }
    if (usage) { *usage = BT_GENERAL_USAGE; }
    if (!sub || !sub[0]) {
        if (!arg || !arg[0]) {
            if (out) { out->kind = BT_CMD_STATUS; }
            return BT_PARSE_OK;
        }
        return BT_PARSE_UNKNOWN;
    }
    const bt_sub_def_t *def = find_sub(sub, strlen(sub));
    if (!def) { return BT_PARSE_UNKNOWN; }
    if (usage) { *usage = def->usage; }
    bt_cmd_t parsed;
    memset(&parsed, 0, sizeof(parsed));
    parsed.kind = def->kind;
    parsed.addr.type = TD_BLE_ADDR_INVALID;
    if (!def->parse(arg ? arg : "", &parsed)) { return BT_PARSE_USAGE; }
    if (out) { *out = parsed; }
    return BT_PARSE_OK;
}

bt_parse_err_t bt_cmd_parse(const char *arg, bt_cmd_t *out, const char **usage)
{
    if (out) {
        memset(out, 0, sizeof(*out));
        out->addr.type = TD_BLE_ADDR_INVALID;
    }
    if (usage) { *usage = BT_GENERAL_USAGE; }
    if (!arg || !arg[0]) {
        if (out) { out->kind = BT_CMD_STATUS; }
        return BT_PARSE_OK;
    }
    size_t len = strcspn(arg, " ");
    const bt_sub_def_t *def = find_sub(arg, len);
    if (!def) { return BT_PARSE_UNKNOWN; }
    if (usage) { *usage = def->usage; }
    if (arg[len] == ' ') {
        if (!arg[len + 1U]) { return BT_PARSE_USAGE; }  /* trailing space after subcommand */
        return bt_cmd_parse_sub(def->name, arg + len + 1U, out, usage);
    }
    return bt_cmd_parse_sub(def->name, "", out, usage);
}

/* ---- Pure reply formatters (every line <= BT_CMD_LINE_MAX bytes) ---- */

static size_t line_cap(size_t n)
{
    if (!n) { return 0; }
    return (n - 1U) < BT_CMD_LINE_MAX ? (n - 1U) : BT_CMD_LINE_MAX;
}

static void append_clean_name(char *out, size_t n, int head_len, const char *raw_name, size_t raw_len)
{
    if (!n) { return; }
    size_t cap = line_cap(n);
    if (head_len < 0) {
        out[0] = '\0';
        return;
    }
    if ((size_t)head_len >= cap) {
        out[cap] = '\0';
        return;
    }
    char clean[TD_BLE_PEER_NAME_MAX];
    td_ble_peer_clean_name(raw_name, raw_len, clean);
    size_t room = cap - (size_t)head_len;
    size_t keep = strlen(clean);
    if (keep > room) { keep = room; }
    memcpy(out + head_len, clean, keep);
    out[(size_t)head_len + keep] = '\0';
}

void bt_cmd_format_status(const td_ble_hid_status_t *st, uint8_t peer_count, char *out, size_t n)
{
    if (!n) { return; }
    td_ble_hid_status_t zero;
    if (!st) {
        memset(&zero, 0, sizeof(zero));
        st = &zero;
    }
    size_t cap = line_cap(n);
    snprintf(out, cap + 1U,
             "bt receiver=%s scanning=%u pairing=%u peers=%u connected=%u ready=%u",
             td_ble_hid_rx_mode_name(st->rx_mode),
             st->scanning ? 1U : 0U,
             st->pairing_active ? 1U : 0U,
             (unsigned)peer_count,
             (unsigned)st->connected_count,
             (unsigned)st->ready_count);
}

void bt_cmd_format_counters(const td_ble_hid_status_t *st, char *out, size_t n)
{
    if (!n) { return; }
    td_ble_hid_status_t zero;
    if (!st) {
        memset(&zero, 0, sizeof(zero));
        st = &zero;
    }
    size_t cap = line_cap(n);
    snprintf(out, cap + 1U,
             "bt counters decoded=%lu forwarded=%lu dry=%lu kbd_blocked=%lu parse_fail=%lu",
             (unsigned long)st->reports_decoded,
             (unsigned long)st->reports_forwarded,
             (unsigned long)st->reports_dry,
             (unsigned long)st->kbd_blocked,
             (unsigned long)st->parse_failures);
}

void bt_cmd_format_found_head(const td_ble_hid_status_t *st, const td_ble_scan_list_t *scan, char *out, size_t n)
{
    if (!n) { return; }
    size_t cap = line_cap(n);
    unsigned count = scan ? (scan->count <= TD_BLE_SCAN_MAX ? scan->count : TD_BLE_SCAN_MAX) : 0U;
    snprintf(out, cap + 1U, "bt found scanning=%u count=%u",
             (st && st->scanning) ? 1U : 0U, count);
}

void bt_cmd_format_dev(const td_ble_scan_dev_t *dev, const td_ble_peer_table_t *peers, char *out, size_t n)
{
    if (!n) { return; }
    if (!dev) {
        out[0] = '\0';
        return;
    }
    size_t cap = line_cap(n);
    char addr_str[18];
    td_ble_addr_format(&dev->addr, addr_str);
    unsigned bonded = (peers && td_ble_peers_find(peers, &dev->addr) >= 0) ? 1U : 0U;
    int head = snprintf(out, cap + 1U,
                        "bt dev addr=%s type=%s rssi=%d kind=%s bonded=%u name=",
                        addr_str,
                        td_ble_addr_type_name(dev->addr.type),
                        (int)dev->rssi,
                        td_ble_peer_kind_name(dev->kind),
                        bonded);
    append_clean_name(out, n, head, dev->name, sizeof(dev->name));
}

void bt_cmd_format_peers_head(const td_ble_peer_table_t *peers, char *out, size_t n)
{
    if (!n) { return; }
    size_t cap = line_cap(n);
    unsigned count = peers ? (peers->count <= TD_BLE_HID_PEERS_MAX ? peers->count : TD_BLE_HID_PEERS_MAX) : 0U;
    snprintf(out, cap + 1U, "bt peers count=%u max=%u", count, (unsigned)TD_BLE_HID_PEERS_MAX);
}

const char *bt_cmd_peer_state(const td_ble_hid_status_t *st, const td_ble_addr_t *addr,
                              const td_ble_hid_slot_status_t **slot_out)
{
    if (slot_out) { *slot_out = NULL; }
    if (!st || !addr) { return "offline"; }
    for (size_t i = 0; i < TD_HOGP_SLOTS; i++) {
        const td_ble_hid_slot_status_t *slot = &st->slots[i];
        if (slot->connected && td_ble_addr_equal(&slot->addr, addr)) {
            if (slot_out) { *slot_out = slot; }
            if (slot->ready) { return "ready"; }
            if (slot->encrypted) { return "discovering"; }
            return "securing";
        }
    }
    if (st->pairing_active && td_ble_addr_equal(&st->pairing_addr, addr)) {
        return "connecting";
    }
    return "offline";
}

void bt_cmd_format_peer(const td_ble_peer_t *peer, const td_ble_hid_status_t *st, char *out, size_t n)
{
    if (!n) { return; }
    if (!peer) {
        out[0] = '\0';
        return;
    }
    size_t cap = line_cap(n);
    char addr_str[18];
    td_ble_addr_format(&peer->addr, addr_str);
    const td_ble_hid_slot_status_t *slot = NULL;
    const char *state = bt_cmd_peer_state(st, &peer->addr, &slot);
    uint8_t kind = (slot && slot->kind != TD_BLE_PEER_UNKNOWN) ? slot->kind : peer->kind;
    unsigned auth = (slot ? slot->authenticated : peer->authenticated) ? 1U : 0U;
    /* td_ble_hid_slot_status_t does not currently track per-peer kbd_blocked (only global st->kbd_blocked). */
    unsigned long blocked = 0UL;
    int head = snprintf(out, cap + 1U,
                        "bt peer addr=%s type=%s state=%s kind=%s auth=%u blocked=%lu name=",
                        addr_str,
                        td_ble_addr_type_name(peer->addr.type),
                        state,
                        td_ble_peer_kind_name(kind),
                        auth,
                        blocked);
    const char *raw_name = (slot && slot->name[0] != '\0') ? slot->name : peer->name;
    append_clean_name(out, n, head, raw_name, TD_BLE_PEER_NAME_MAX);
}

void bt_cmd_format_reply(const char *prefix, esp_err_t err, const char *detail, char *out, size_t n)
{
    if (!n) { return; }
    size_t cap = line_cap(n);
    if (err == ESP_OK || !detail || !detail[0]) {
        snprintf(out, cap + 1U, "%s %s", prefix ? prefix : "bt", esp_err_to_name(err));
        return;
    }
    snprintf(out, cap + 1U, "%s %s detail=%s", prefix ? prefix : "bt", esp_err_to_name(err), detail);
}

/* ---- Side-effect dispatcher ---- */

static int find_peer_by_val(const td_ble_peer_table_t *peers, const uint8_t val[6])
{
    uint8_t n = peers->count <= TD_BLE_HID_PEERS_MAX ? peers->count : TD_BLE_HID_PEERS_MAX;
    for (uint8_t i = 0; i < n; i++) {
        if (memcmp(peers->peers[i].addr.val, val, sizeof(peers->peers[i].addr.val)) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static int find_slot_by_val(const td_ble_hid_status_t *st, const uint8_t val[6])
{
    for (size_t i = 0; i < TD_HOGP_SLOTS; i++) {
        if (st->slots[i].connected && memcmp(st->slots[i].addr.val, val, sizeof(st->slots[i].addr.val)) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static void emit_usage_err(const char *usage, bt_cmd_emit_fn emit, void *ctx)
{
    char line[BT_CMD_LINE_MAX + 1U];
    snprintf(line, sizeof(line), "error expected %s", usage ? usage : BT_GENERAL_USAGE);
    emit(ctx, line);
}

static void exec_parsed(const bt_cmd_ops_t *ops, const bt_cmd_t *cmd, bt_cmd_emit_fn emit, void *ctx)
{
    char line[BT_CMD_LINE_MAX + 1U];
    td_ble_hid_status_t st;
    memset(&st, 0, sizeof(st));
    if (ops && ops->status) { ops->status(&st); }

    switch (cmd->kind) {
    case BT_CMD_STATUS: {
        td_ble_peer_table_t peers;
        td_ble_peers_init(&peers);
        if (ops && ops->peers) { ops->peers(&peers, NULL); }
        bt_cmd_format_status(&st, peers.count, line, sizeof(line));
        emit(ctx, line);
        bt_cmd_format_counters(&st, line, sizeof(line));
        emit(ctx, line);
        return;
    }

    case BT_CMD_SCAN: {
        esp_err_t err = (ops && ops->scan_start) ? ops->scan_start() : ESP_ERR_INVALID_STATE;
        const char *detail = NULL;
        if (err != ESP_OK) {
            if (!st.started) { detail = "BLE not started"; }
            else if (st.pairing_active) { detail = "pairing in progress"; }
            else if (err == ESP_ERR_TIMEOUT) { detail = "BLE command queue full"; }
            else { detail = "scan not allowed"; }
        }
        bt_cmd_format_reply("bt scan", err, detail, line, sizeof(line));
        emit(ctx, line);
        return;
    }

    case BT_CMD_FOUND: {
        td_ble_scan_list_t scan;
        td_ble_peer_table_t peers;
        td_ble_scan_init(&scan);
        td_ble_peers_init(&peers);
        if (ops && ops->scan_results) { ops->scan_results(&scan); }
        if (ops && ops->peers) { ops->peers(&peers, NULL); }
        bt_cmd_format_found_head(&st, &scan, line, sizeof(line));
        emit(ctx, line);
        uint8_t count = scan.count <= TD_BLE_SCAN_MAX ? scan.count : TD_BLE_SCAN_MAX;
        for (uint8_t i = 0; i < count; i++) {
            bt_cmd_format_dev(&scan.devs[i], &peers, line, sizeof(line));
            emit(ctx, line);
        }
        return;
    }

    case BT_CMD_PAIR: {
        td_ble_addr_t target = cmd->addr;
        esp_err_t err;
        const char *detail = NULL;
        if (target.type == TD_BLE_ADDR_INVALID) {
            /* The type comes from the known HID peer table, else the scan cache; neither is refused here, before pairing. */
            td_ble_peer_table_t peers;
            td_ble_scan_list_t scan;
            td_ble_peers_init(&peers);
            td_ble_scan_init(&scan);
            if (ops && ops->peers) { ops->peers(&peers, NULL); }
            if (ops && ops->scan_results) { ops->scan_results(&scan); }
            int pidx = find_peer_by_val(&peers, target.val);
            int sidx = td_ble_scan_find_val(&scan, target.val);
            if (pidx >= 0) { target = peers.peers[pidx].addr; }
            else if (sidx >= 0) { target = scan.devs[sidx].addr; }
        }
        if (target.type == TD_BLE_ADDR_INVALID) {
            err = ESP_ERR_INVALID_ARG;
            detail = "address type unknown: run bt scan first";
        } else {
            err = (ops && ops->pair) ? ops->pair(&target) : ESP_ERR_INVALID_STATE;
            if (err != ESP_OK) {
                if (!st.started) { detail = "BLE not started"; }
                else if (err == ESP_ERR_NO_MEM) { detail = "HID peer table full"; }
                else if (err == ESP_ERR_INVALID_ARG) { detail = "invalid address"; }
                else if (err == ESP_ERR_TIMEOUT) { detail = "BLE command queue full"; }
                else if (st.pairing_active) { detail = "pairing in progress"; }
                else if (st.connected_count >= TD_HOGP_SLOTS) { detail = "no free HID slot"; }
                else { detail = "pair not allowed"; }
            }
        }
        bt_cmd_format_reply("bt pair", err, detail, line, sizeof(line));
        emit(ctx, line);
        return;
    }

    case BT_CMD_CONNECT: {
        td_ble_peer_table_t peers;
        bool online[TD_BLE_HID_PEERS_MAX] = {0};
        td_ble_peers_init(&peers);
        if (ops && ops->peers) { ops->peers(&peers, online); }
        esp_err_t err;
        const char *detail = NULL;
        int idx = find_peer_by_val(&peers, cmd->addr.val);
        if (!st.started) {
            err = ESP_ERR_INVALID_STATE;
            detail = "BLE not started";
        } else if (idx < 0) {
            err = ESP_ERR_NOT_FOUND;
            detail = "not a known HID peer";
        } else if (online[idx]) {
            err = ESP_ERR_INVALID_STATE;
            detail = "peer already connected";
        } else {
            err = (ops && ops->connect) ? ops->connect(&peers.peers[idx].addr) : ESP_ERR_NOT_SUPPORTED;
            if (err != ESP_OK) {
                if (err == ESP_ERR_NOT_FOUND) { detail = "not a known HID peer"; }
                else if (err == ESP_ERR_TIMEOUT) { detail = "BLE command queue full"; }
                else if (st.pairing_active) { detail = "pairing in progress"; }
                else if (st.connected_count >= TD_HOGP_SLOTS) { detail = "no free HID slot"; }
                else { detail = "connect not allowed"; }
            }
        }
        bt_cmd_format_reply("bt connect", err, detail, line, sizeof(line));
        emit(ctx, line);
        return;
    }

    case BT_CMD_DISCONNECT: {
        esp_err_t err;
        const char *detail = NULL;
        if (!st.started) {
            err = ESP_ERR_INVALID_STATE;
            detail = "BLE not started";
        } else if (cmd->all) {
            /* td_ble_hid_disconnect(NULL) is ESP_OK with no peer connected; a pending pairing is cancelled as well. */
            if (!ops || !ops->disconnect) {
                err = ESP_ERR_NOT_SUPPORTED;
                detail = "disconnect not supported by td_ble_hid";
            } else {
                err = ops->disconnect(NULL);
                if (err == ESP_OK && st.pairing_active && ops->pair_cancel) { err = ops->pair_cancel(); }
                if (err != ESP_OK) { detail = err == ESP_ERR_TIMEOUT ? "BLE command queue full" : "disconnect failed"; }
            }
        } else {
            int sidx = find_slot_by_val(&st, cmd->addr.val);
            if (sidx >= 0) {
                if (ops && ops->disconnect) {
                    err = ops->disconnect(&st.slots[sidx].addr);
                    if (err != ESP_OK) { detail = err == ESP_ERR_TIMEOUT ? "BLE command queue full" : "disconnect failed"; }
                } else {
                    err = ESP_ERR_NOT_SUPPORTED;
                    detail = "disconnect not supported by td_ble_hid";
                }
            } else if (st.pairing_active &&
                       memcmp(st.pairing_addr.val, cmd->addr.val, sizeof(cmd->addr.val)) == 0 &&
                       ops && ops->pair_cancel) {
                err = ops->pair_cancel();
                if (err != ESP_OK) { detail = err == ESP_ERR_TIMEOUT ? "BLE command queue full" : "cancel failed"; }
            } else {
                err = ESP_ERR_NOT_FOUND;
                detail = "peer not connected";
            }
        }
        bt_cmd_format_reply("bt disconnect", err, detail, line, sizeof(line));
        emit(ctx, line);
        return;
    }

    case BT_CMD_FORGET: {
        esp_err_t err;
        const char *detail = NULL;
        if (!st.started) {
            err = ESP_ERR_INVALID_STATE;
            detail = "BLE not started";
        } else {
            err = (ops && ops->forget) ? ops->forget(&cmd->addr) : ESP_ERR_INVALID_STATE;
            if (err == ESP_ERR_NOT_FOUND) { detail = "not a known HID peer"; }
            else if (err == ESP_ERR_TIMEOUT) { detail = "BLE command queue full"; }
            else if (err != ESP_OK) { detail = "forget failed"; }
        }
        bt_cmd_format_reply("bt forget", err, detail, line, sizeof(line));
        emit(ctx, line);
        return;
    }

    case BT_CMD_PEERS: {
        td_ble_peer_table_t peers;
        td_ble_peers_init(&peers);
        if (ops && ops->peers) { ops->peers(&peers, NULL); }
        bt_cmd_format_peers_head(&peers, line, sizeof(line));
        emit(ctx, line);
        uint8_t count = peers.count <= TD_BLE_HID_PEERS_MAX ? peers.count : TD_BLE_HID_PEERS_MAX;
        for (uint8_t i = 0; i < count; i++) {
            bt_cmd_format_peer(&peers.peers[i], &st, line, sizeof(line));
            emit(ctx, line);
        }
        return;
    }

    case BT_CMD_RECEIVER: {
        esp_err_t err = (ops && ops->set_receiver) ? ops->set_receiver(cmd->rx_mode) : ESP_ERR_INVALID_STATE;
        const char *detail = NULL;
        if (err != ESP_OK) {
            if (!st.started) { detail = "BLE not started"; }
            else if (st.rx_mode == TD_BLE_HID_RX_PAUSED && cmd->rx_mode == TD_BLE_HID_RX_DRY) {
                detail = "receiver is paused; use on or off";
            } else if (err == ESP_ERR_TIMEOUT) {
                detail = "BLE command queue full";
            } else {
                detail = "invalid state";
            }
        }
        char prefix[24];
        snprintf(prefix, sizeof(prefix), "bt receiver %s", td_ble_hid_rx_mode_name(cmd->rx_mode));
        bt_cmd_format_reply(prefix, err, detail, line, sizeof(line));
        emit(ctx, line);
        return;
    }
    }
}

void bt_cmd_exec_with(const bt_cmd_ops_t *ops, const char *arg, bt_cmd_emit_fn emit, void *ctx)
{
    if (!emit) { return; }
    bt_cmd_t cmd;
    const char *usage = NULL;
    if (bt_cmd_parse(arg, &cmd, &usage) != BT_PARSE_OK) {
        emit_usage_err(usage, emit, ctx);
        return;
    }
    exec_parsed(ops, &cmd, emit, ctx);
}

void bt_cmd_exec_sub_with(const bt_cmd_ops_t *ops, const char *sub, const char *arg,
                          bt_cmd_emit_fn emit, void *ctx)
{
    if (!emit) { return; }
    bt_cmd_t cmd;
    const char *usage = NULL;
    if (bt_cmd_parse_sub(sub, arg, &cmd, &usage) != BT_PARSE_OK) {
        emit_usage_err(usage, emit, ctx);
        return;
    }
    exec_parsed(ops, &cmd, emit, ctx);
}

#if defined(CONFIG_BT_NIMBLE_ENABLED) && CONFIG_BT_NIMBLE_ENABLED
static const bt_cmd_ops_t k_ble_hid_ops = {
    .status = td_ble_hid_status,
    .peers = td_ble_hid_peers,
    .scan_results = td_ble_hid_scan_results,
    .scan_start = td_ble_hid_scan_start,
    .pair = td_ble_hid_pair,
    .pair_cancel = td_ble_hid_pair_cancel,
    .forget = td_ble_hid_forget,
    .set_receiver = td_ble_hid_set_receiver,
    .connect = td_ble_hid_connect,
    .disconnect = td_ble_hid_disconnect,
};

void bt_cmd_exec(const char *arg, bt_cmd_emit_fn emit, void *ctx)
{
    bt_cmd_exec_with(&k_ble_hid_ops, arg, emit, ctx);
}

void bt_cmd_exec_sub(const char *sub, const char *arg, bt_cmd_emit_fn emit, void *ctx)
{
    bt_cmd_exec_sub_with(&k_ble_hid_ops, sub, arg, emit, ctx);
}
#endif
