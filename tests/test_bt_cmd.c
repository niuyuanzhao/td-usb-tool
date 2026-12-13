/* Host tests for main/bt_cmd.c, main/hid_cmd.c (receiver state, pause-policy table, non-blocking sink),
 * and `bt` command #done echoes (main/commands.c). Built under ASan/UBSan with -Werror. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "bt_cmd.h"
#include "commands.h"
#include "hid_cmd.h"
#include "td_ble_hid_policy.h"
#include "td_ble_peers.h"
#include "td_usb_hid.h"

const char *esp_err_to_name(esp_err_t err)
{
    switch (err) {
    case ESP_OK:                return "ESP_OK";
    case ESP_FAIL:              return "ESP_FAIL";
    case ESP_ERR_NO_MEM:        return "ESP_ERR_NO_MEM";
    case ESP_ERR_INVALID_ARG:   return "ESP_ERR_INVALID_ARG";
    case ESP_ERR_INVALID_STATE: return "ESP_ERR_INVALID_STATE";
    case ESP_ERR_INVALID_SIZE:  return "ESP_ERR_INVALID_SIZE";
    case ESP_ERR_NOT_FOUND:     return "ESP_ERR_NOT_FOUND";
    case ESP_ERR_NOT_SUPPORTED: return "ESP_ERR_NOT_SUPPORTED";
    case ESP_ERR_TIMEOUT:       return "ESP_ERR_TIMEOUT";
    case ESP_ERR_INVALID_CRC:   return "ESP_ERR_INVALID_CRC";
    default:                    return "ESP_ERR_UNKNOWN";
    }
}

static td_ble_addr_t make_addr(uint8_t type, uint8_t b5, uint8_t b4, uint8_t b3, uint8_t b2, uint8_t b1, uint8_t b0)
{
    td_ble_addr_t a = {.type = type, .val = {b0, b1, b2, b3, b4, b5}};
    return a;
}

/* ---- 1. Argument parsing for every `bt` subcommand ---- */

static void test_parse(void)
{
    bt_cmd_t cmd;
    const char *usage = NULL;

    /* Bare `bt` -> status. */
    assert(bt_cmd_parse("", &cmd, &usage) == BT_PARSE_OK && cmd.kind == BT_CMD_STATUS);
    assert(bt_cmd_parse(NULL, &cmd, &usage) == BT_PARSE_OK && cmd.kind == BT_CMD_STATUS);

    /* Zero-arg subcommands. */
    assert(bt_cmd_parse("scan", &cmd, &usage) == BT_PARSE_OK && cmd.kind == BT_CMD_SCAN);
    assert(bt_cmd_parse("found", &cmd, &usage) == BT_PARSE_OK && cmd.kind == BT_CMD_FOUND);
    assert(bt_cmd_parse("peers", &cmd, &usage) == BT_PARSE_OK && cmd.kind == BT_CMD_PEERS);

    /* `bt pair <addr> [pub|rnd]`. */
    const uint8_t want_val[6] = {0xFF, 0xEE, 0xDD, 0xCC, 0xBB, 0xAA};
    assert(bt_cmd_parse("pair aa:bb:cc:dd:ee:ff", &cmd, &usage) == BT_PARSE_OK &&
           cmd.kind == BT_CMD_PAIR && cmd.addr.type == TD_BLE_ADDR_INVALID &&
           memcmp(cmd.addr.val, want_val, 6) == 0);
    assert(bt_cmd_parse("pair AA:Bb:CC:dd:EE:ff pub", &cmd, &usage) == BT_PARSE_OK &&
           cmd.kind == BT_CMD_PAIR && cmd.addr.type == TD_BLE_ADDR_PUBLIC &&
           memcmp(cmd.addr.val, want_val, 6) == 0);
    assert(bt_cmd_parse("pair aa:bb:cc:dd:ee:ff rnd", &cmd, &usage) == BT_PARSE_OK &&
           cmd.kind == BT_CMD_PAIR && cmd.addr.type == TD_BLE_ADDR_RANDOM &&
           memcmp(cmd.addr.val, want_val, 6) == 0);

    /* `bt connect <addr>` and `bt forget <addr>`. */
    assert(bt_cmd_parse("connect aa:bb:cc:dd:ee:ff", &cmd, &usage) == BT_PARSE_OK &&
           cmd.kind == BT_CMD_CONNECT && cmd.addr.type == TD_BLE_ADDR_INVALID &&
           memcmp(cmd.addr.val, want_val, 6) == 0);
    assert(bt_cmd_parse("forget AA:BB:CC:DD:EE:FF", &cmd, &usage) == BT_PARSE_OK &&
           cmd.kind == BT_CMD_FORGET && cmd.addr.type == TD_BLE_ADDR_INVALID &&
           memcmp(cmd.addr.val, want_val, 6) == 0);

    /* `bt disconnect <addr>|all`. */
    assert(bt_cmd_parse("disconnect all", &cmd, &usage) == BT_PARSE_OK &&
           cmd.kind == BT_CMD_DISCONNECT && cmd.all);
    assert(bt_cmd_parse("disconnect aa:bb:cc:dd:ee:ff", &cmd, &usage) == BT_PARSE_OK &&
           cmd.kind == BT_CMD_DISCONNECT && !cmd.all && cmd.addr.type == TD_BLE_ADDR_INVALID &&
           memcmp(cmd.addr.val, want_val, 6) == 0);

    /* `bt receiver on|off|dry`. */
    assert(bt_cmd_parse("receiver on", &cmd, &usage) == BT_PARSE_OK &&
           cmd.kind == BT_CMD_RECEIVER && cmd.rx_mode == TD_BLE_HID_RX_ON);
    assert(bt_cmd_parse("receiver off", &cmd, &usage) == BT_PARSE_OK &&
           cmd.kind == BT_CMD_RECEIVER && cmd.rx_mode == TD_BLE_HID_RX_OFF);
    assert(bt_cmd_parse("receiver dry", &cmd, &usage) == BT_PARSE_OK &&
           cmd.kind == BT_CMD_RECEIVER && cmd.rx_mode == TD_BLE_HID_RX_DRY);

    /* Invalid usages on known subcommands: missing addr, bad addr, bad type word, extra words, bad spacing. */
    static const struct { const char *arg; const char *want_usage; } bad_usage[] = {
        {"scan extra",                          "bt scan"},
        {"scan ",                               "bt scan"},
        {"found 1",                             "bt found"},
        {"found ",                              "bt found"},
        {"peers 6",                             "bt peers"},
        {"peers ",                              "bt peers"},
        {"pair",                                "bt pair <addr> [pub|rnd]"},
        {"pair ",                               "bt pair <addr> [pub|rnd]"},
        {"pair aa:bb:cc:dd:ee",                 "bt pair <addr> [pub|rnd]"},
        {"pair gg:bb:cc:dd:ee:ff",              "bt pair <addr> [pub|rnd]"},
        {"pair aa-bb-cc-dd-ee-ff",              "bt pair <addr> [pub|rnd]"},
        {"pair aa:bb:cc:dd:ee:ff0",             "bt pair <addr> [pub|rnd]"},
        {"pair aa:bb:cc:dd:ee:ff PUB",          "bt pair <addr> [pub|rnd]"},
        {"pair aa:bb:cc:dd:ee:ff public",       "bt pair <addr> [pub|rnd]"},
        {"pair aa:bb:cc:dd:ee:ff random",       "bt pair <addr> [pub|rnd]"},
        {"pair aa:bb:cc:dd:ee:ff 0",            "bt pair <addr> [pub|rnd]"},
        {"pair aa:bb:cc:dd:ee:ff pub extra",    "bt pair <addr> [pub|rnd]"},
        {"pair aa:bb:cc:dd:ee:ff ",             "bt pair <addr> [pub|rnd]"},
        {"pair  aa:bb:cc:dd:ee:ff",             "bt pair <addr> [pub|rnd]"},
        {"connect",                             "bt connect <addr>"},
        {"connect bad",                         "bt connect <addr>"},
        {"connect aa:bb:cc:dd:ee:ff pub",       "bt connect <addr>"},
        {"connect aa:bb:cc:dd:ee:ff ",          "bt connect <addr>"},
        {"disconnect",                          "bt disconnect <addr>|all"},
        {"disconnect ALL",                      "bt disconnect <addr>|all"},
        {"disconnect all extra",                "bt disconnect <addr>|all"},
        {"disconnect aa:bb:cc:dd:ee:ff extra",  "bt disconnect <addr>|all"},
        {"disconnect 11:22:33",                 "bt disconnect <addr>|all"},
        {"forget",                              "bt forget <addr>"},
        {"forget all",                          "bt forget <addr>"},
        {"forget aa:bb:cc:dd:ee:ff pub",        "bt forget <addr>"},
        {"forget 11:22:33:44:55:zz",            "bt forget <addr>"},
        {"receiver",                            "bt receiver on|off|dry"},
        {"receiver paused",                     "bt receiver on|off|dry"},
        {"receiver ON",                         "bt receiver on|off|dry"},
        {"receiver on extra",                   "bt receiver on|off|dry"},
        {"receiver on ",                        "bt receiver on|off|dry"},
        {"receiver auto",                       "bt receiver on|off|dry"},
    };
    for (size_t i = 0; i < sizeof(bad_usage) / sizeof(bad_usage[0]); i++) {
        usage = NULL;
        assert(bt_cmd_parse(bad_usage[i].arg, &cmd, &usage) == BT_PARSE_USAGE);
        assert(usage && strcmp(usage, bad_usage[i].want_usage) == 0);
    }

    /* Unknown subcommands and leading spaces. */
    static const char *const unknowns[] = {"bogus", "bogus arg", " scan", "bt", "unpair aa:bb:cc:dd:ee:ff"};
    for (size_t i = 0; i < sizeof(unknowns) / sizeof(unknowns[0]); i++) {
        usage = NULL;
        assert(bt_cmd_parse(unknowns[i], &cmd, &usage) == BT_PARSE_UNKNOWN);
        assert(usage && strcmp(usage, bt_cmd_usage()) == 0);
    }

    /* Pre-split subcommand API (main.c run_sub path). */
    assert(bt_cmd_parse_sub("", "", &cmd, &usage) == BT_PARSE_OK && cmd.kind == BT_CMD_STATUS);
    assert(bt_cmd_parse_sub("pair", "aa:bb:cc:dd:ee:ff rnd", &cmd, &usage) == BT_PARSE_OK &&
           cmd.kind == BT_CMD_PAIR && cmd.addr.type == TD_BLE_ADDR_RANDOM);
    assert(bt_cmd_parse_sub("scan", "x", &cmd, &usage) == BT_PARSE_USAGE);
    assert(bt_cmd_parse_sub("nope", "", &cmd, &usage) == BT_PARSE_UNKNOWN);

    puts("PASS bt_cmd parse: every valid/invalid subcommand, addr/type/extra/missing/unknown");
}

/* ---- 2. Reply formatting, truncation, <= 158 bytes, and passkey exclusion ---- */

static void assert_line_safe(const char *line)
{
    assert(line != NULL);
    assert(strlen(line) <= BT_CMD_LINE_MAX);
    assert(!strchr(line, '\r') && !strchr(line, '\n'));
    assert(!strstr(line, "847291"));
    assert(!strstr(line, "SecretPassPeer"));
}

static void test_formatting(void)
{
    td_ble_hid_status_t st;
    memset(&st, 0, sizeof(st));
    st.started = true;
    st.rx_mode = TD_BLE_HID_RX_PAUSED;
    st.scanning = true;
    st.pairing_active = true;
    st.connected_count = 2;
    st.ready_count = 1;
    st.reports_decoded = 4294967295U;
    st.reports_forwarded = 123456789U;
    st.reports_dry = 42U;
    st.kbd_blocked = 7U;
    st.parse_failures = 3U;
    /* Populate screen-only passkey fields: must NEVER appear in any formatted output. */
    st.hid_passkey_active = true;
    st.hid_passkey = 847291U;
    snprintf(st.hid_passkey_peer, sizeof(st.hid_passkey_peer), "SecretPassPeer");

    char line[256];
    bt_cmd_format_status(&st, 6, line, sizeof(line));
    assert_line_safe(line);
    assert(strcmp(line, "bt receiver=paused scanning=1 pairing=1 peers=6 connected=2 ready=1") == 0);

    st.rx_mode = TD_BLE_HID_RX_OFF;
    st.scanning = false;
    st.pairing_active = false;
    bt_cmd_format_status(&st, 0, line, sizeof(line));
    assert_line_safe(line);
    assert(strcmp(line, "bt receiver=off scanning=0 pairing=0 peers=0 connected=2 ready=1") == 0);

    bt_cmd_format_counters(&st, line, sizeof(line));
    assert_line_safe(line);
    assert(strcmp(line, "bt counters decoded=4294967295 forwarded=123456789 dry=42 kbd_blocked=7 parse_fail=3") == 0);

    /* `bt found` header and `bt dev` lines (bonded detection with ID-type alias, dirty name, truncation). */
    td_ble_peer_table_t peers;
    td_ble_peers_init(&peers);
    td_ble_peer_t p0 = {
        .addr = make_addr(TD_BLE_ADDR_RANDOM, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0x01),
        .kind = TD_BLE_PEER_KBD,
        .authenticated = true,
        .name = "HHKB Hybrid",
    };
    assert(td_ble_peers_upsert(&peers, &p0));

    td_ble_scan_list_t scan;
    td_ble_scan_init(&scan);
    td_ble_addr_t d0_addr = make_addr(3, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0x01);  /* RANDOM_ID alias */
    td_ble_addr_t d1_addr = make_addr(TD_BLE_ADDR_PUBLIC, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66);
    td_ble_scan_merge(&scan, &d0_addr, -58, TD_BLE_PEER_KBD, true, "  Key\r\nchron\tK3 ", 16);
    td_ble_scan_merge(&scan, &d1_addr, -92, TD_BLE_PEER_UNKNOWN, false, NULL, 0);

    st.scanning = true;
    bt_cmd_format_found_head(&st, &scan, line, sizeof(line));
    assert_line_safe(line);
    assert(strcmp(line, "bt found scanning=1 count=2") == 0);

    bt_cmd_format_dev(&scan.devs[0], &peers, line, sizeof(line));
    assert_line_safe(line);
    assert(strcmp(line, "bt dev addr=aa:bb:cc:dd:ee:01 type=rnd rssi=-58 kind=kbd bonded=1 name=Keychron?K3") == 0);

    bt_cmd_format_dev(&scan.devs[1], &peers, line, sizeof(line));
    assert_line_safe(line);
    assert(strcmp(line, "bt dev addr=11:22:33:44:55:66 type=pub rssi=-92 kind=- bonded=0 name=") == 0);

    /* Name is LAST and truncated cleanly to buffer capacity without corrupting earlier fields. */
    td_ble_scan_dev_t long_dev = scan.devs[0];
    memcpy(long_dev.name, "0123456789ABCDEFGHIJKLM", TD_BLE_PEER_NAME_MAX);  /* 23 chars + NUL */
    char tight[80];
    bt_cmd_format_dev(&long_dev, &peers, tight, sizeof(tight));
    assert(strlen(tight) == sizeof(tight) - 1U);
    assert(strcmp(tight, "bt dev addr=aa:bb:cc:dd:ee:01 type=rnd rssi=-58 kind=kbd bonded=1 name=01234567") == 0);

    /* `bt peers` header and all 5 peer states (ready, discovering, securing, connecting, offline). */
    td_ble_peer_t p1 = {.addr = make_addr(TD_BLE_ADDR_PUBLIC, 0x10, 0, 0, 0, 0, 1), .kind = TD_BLE_PEER_MOUSE,
                        .authenticated = false, .name = "Mouse-Disc"};
    td_ble_peer_t p2 = {.addr = make_addr(TD_BLE_ADDR_RANDOM, 0x20, 0, 0, 0, 0, 2), .kind = TD_BLE_PEER_COMBO,
                        .authenticated = true, .name = "Combo-Sec"};
    td_ble_peer_t p3 = {.addr = make_addr(TD_BLE_ADDR_PUBLIC, 0x30, 0, 0, 0, 0, 3), .kind = TD_BLE_PEER_KBD,
                        .authenticated = true, .name = "Kbd-Conn"};
    td_ble_peer_t p4 = {.addr = make_addr(TD_BLE_ADDR_RANDOM, 0x40, 0, 0, 0, 0, 4), .kind = TD_BLE_PEER_UNKNOWN,
                        .authenticated = false, .name = "Off\r\nLine\xC3\xA9"};
    assert(td_ble_peers_upsert(&peers, &p1));
    assert(td_ble_peers_upsert(&peers, &p2));
    assert(td_ble_peers_upsert(&peers, &p3));
    assert(td_ble_peers_upsert(&peers, &p4));

    bt_cmd_format_peers_head(&peers, line, sizeof(line));
    assert_line_safe(line);
    assert(strcmp(line, "bt peers count=5 max=6") == 0);

    /* Slot 0: p0 ready; Slot 1: p1 discovering (connected + encrypted + !ready); pairing_addr: p3 connecting. */
    st.slots[0] = (td_ble_hid_slot_status_t){
        .connected = true, .ready = true, .encrypted = true, .authenticated = true,
        .kind = TD_BLE_PEER_KBD, .addr = p0.addr, .name = "HHKB Hybrid",
    };
    st.slots[1] = (td_ble_hid_slot_status_t){
        .connected = true, .ready = false, .encrypted = true, .authenticated = false,
        .kind = TD_BLE_PEER_MOUSE, .addr = p1.addr, .name = "Mouse-Disc",
    };
    st.pairing_active = true;
    st.pairing_addr = p3.addr;

    bt_cmd_format_peer(&peers.peers[0], &st, line, sizeof(line));
    assert_line_safe(line);
    assert(strcmp(line, "bt peer addr=aa:bb:cc:dd:ee:01 type=rnd state=ready kind=kbd auth=1 blocked=0 name=HHKB Hybrid") == 0);

    bt_cmd_format_peer(&peers.peers[1], &st, line, sizeof(line));
    assert_line_safe(line);
    assert(strcmp(line, "bt peer addr=10:00:00:00:00:01 type=pub state=discovering kind=mouse auth=0 blocked=0 name=Mouse-Disc") == 0);

    bt_cmd_format_peer(&peers.peers[3], &st, line, sizeof(line));
    assert_line_safe(line);
    assert(strcmp(line, "bt peer addr=30:00:00:00:00:03 type=pub state=connecting kind=kbd auth=1 blocked=0 name=Kbd-Conn") == 0);

    bt_cmd_format_peer(&peers.peers[4], &st, line, sizeof(line));
    assert_line_safe(line);
    assert(strcmp(line, "bt peer addr=40:00:00:00:00:04 type=rnd state=offline kind=- auth=0 blocked=0 name=OffLine??") == 0);

    /* Switch slot 1 to p2 securing (connected + !encrypted). */
    st.slots[1] = (td_ble_hid_slot_status_t){
        .connected = true, .ready = false, .encrypted = false, .authenticated = false,
        .kind = TD_BLE_PEER_COMBO, .addr = p2.addr, .name = "Combo-Sec",
    };
    bt_cmd_format_peer(&peers.peers[2], &st, line, sizeof(line));
    assert_line_safe(line);
    assert(strcmp(line, "bt peer addr=20:00:00:00:00:02 type=rnd state=securing kind=combo auth=0 blocked=0 name=Combo-Sec") == 0);

    /* Verify peer name truncation when buffer is tight, and hard <= BT_CMD_LINE_MAX cap on overlong details. */
    char peer_tight[91];
    bt_cmd_format_peer(&peers.peers[0], &st, peer_tight, sizeof(peer_tight));
    assert(strlen(peer_tight) == sizeof(peer_tight) - 1U);
    assert(strcmp(peer_tight, "bt peer addr=aa:bb:cc:dd:ee:01 type=rnd state=ready kind=kbd auth=1 blocked=0 name=HHKB Hy") == 0);

    char huge_detail[220];
    memset(huge_detail, 'x', sizeof(huge_detail) - 1U);
    huge_detail[sizeof(huge_detail) - 1U] = '\0';
    bt_cmd_format_reply("bt scan", ESP_ERR_INVALID_STATE, huge_detail, line, sizeof(line));
    assert(strlen(line) == BT_CMD_LINE_MAX);
    assert_line_safe(line);

    puts("PASS bt_cmd format: exact lines, <=158 B cap, name last/sanitized/truncated, no passkey leak");
}

/* ---- 3. End-to-end execution against fake td_ble_hid ops ---- */

typedef struct {
    td_ble_hid_status_t st;
    td_ble_peer_table_t peers;
    td_ble_scan_list_t scan;
    esp_err_t scan_rc;
    esp_err_t pair_rc;
    esp_err_t cancel_rc;
    esp_err_t disc_rc;
    esp_err_t connect_rc;
    td_ble_addr_t last_pair_addr;
    td_ble_addr_t last_forget_addr;
    td_ble_addr_t last_connect_addr;
    bool connect_called;
    bool pair_called;
    bool cancel_called;
    bool disc_called;
    bool disc_was_all;
    char lines[24][BT_CMD_LINE_MAX + 1U];
    size_t line_count;
} fake_ble_t;

static fake_ble_t *g_fake;

static void f_status(td_ble_hid_status_t *out) { *out = g_fake->st; }
static void f_peers(td_ble_peer_table_t *out, bool online[TD_BLE_HID_PEERS_MAX])
{
    *out = g_fake->peers;
    if (online) {
        for (size_t i = 0; i < TD_BLE_HID_PEERS_MAX; i++) {
            online[i] = false;
            if (i < out->count) {
                for (size_t s = 0; s < TD_HOGP_SLOTS; s++) {
                    if (g_fake->st.slots[s].connected &&
                        td_ble_addr_equal(&g_fake->st.slots[s].addr, &out->peers[i].addr)) {
                        online[i] = true;
                        break;
                    }
                }
            }
        }
    }
}
static void f_scan_results(td_ble_scan_list_t *out) { *out = g_fake->scan; }
static esp_err_t f_scan_start(void)
{
    if (!g_fake->st.started || g_fake->st.pairing_active) { return ESP_ERR_INVALID_STATE; }
    return g_fake->scan_rc;
}
static esp_err_t f_pair(const td_ble_addr_t *addr)
{
    g_fake->pair_called = true;
    g_fake->last_pair_addr = *addr;
    if (!g_fake->st.started || g_fake->st.pairing_active || g_fake->st.connected_count >= TD_HOGP_SLOTS) {
        return ESP_ERR_INVALID_STATE;
    }
    return g_fake->pair_rc;
}
static esp_err_t f_pair_cancel(void) { g_fake->cancel_called = true; return g_fake->cancel_rc; }
static esp_err_t f_forget(const td_ble_addr_t *addr)
{
    g_fake->last_forget_addr = *addr;
    for (uint8_t i = 0; i < g_fake->peers.count; i++) {
        if (memcmp(g_fake->peers.peers[i].addr.val, addr->val, 6) == 0) {
            return ESP_OK;
        }
    }
    return ESP_ERR_NOT_FOUND;
}
static esp_err_t f_set_receiver(td_ble_hid_rx_mode_t mode)
{
    if (!g_fake->st.started) { return ESP_ERR_INVALID_STATE; }
    td_ble_hid_rx_mode_t next;
    if (!td_ble_hid_policy_rx_transition(g_fake->st.rx_mode, mode, &next)) {
        return ESP_ERR_INVALID_STATE;
    }
    g_fake->st.rx_mode = next;
    return ESP_OK;
}
static esp_err_t f_disconnect(const td_ble_addr_t *addr)
{
    g_fake->disc_called = true;
    g_fake->disc_was_all = (addr == NULL);
    return g_fake->disc_rc;
}
static esp_err_t f_connect(const td_ble_addr_t *addr)
{
    g_fake->connect_called = true;
    g_fake->last_connect_addr = *addr;
    if (!g_fake->st.started || g_fake->st.pairing_active || g_fake->st.connected_count >= TD_HOGP_SLOTS) {
        return ESP_ERR_INVALID_STATE;
    }
    return g_fake->connect_rc;
}

static void capture_line(void *ctx, const char *line)
{
    fake_ble_t *f = ctx;
    assert_line_safe(line);
    assert(f->line_count < sizeof(f->lines) / sizeof(f->lines[0]));
    strncpy(f->lines[f->line_count], line, BT_CMD_LINE_MAX);
    f->lines[f->line_count][BT_CMD_LINE_MAX] = '\0';
    f->line_count++;
}

static void run_bt(fake_ble_t *f, const bt_cmd_ops_t *ops, const char *arg)
{
    f->line_count = 0;
    f->pair_called = false;
    f->cancel_called = false;
    f->disc_called = false;
    f->connect_called = false;
    bt_cmd_exec_with(ops, arg, capture_line, f);
    assert(f->line_count > 0);
}

static void test_exec(void)
{
    fake_ble_t f;
    memset(&f, 0, sizeof(f));
    g_fake = &f;
    f.st.started = true;
    f.st.rx_mode = TD_BLE_HID_RX_OFF;
    f.st.hid_passkey_active = true;
    f.st.hid_passkey = 847291U;
    snprintf(f.st.hid_passkey_peer, sizeof(f.st.hid_passkey_peer), "SecretPassPeer");

    td_ble_peer_t known_off = {
        .addr = make_addr(TD_BLE_ADDR_RANDOM, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0x01),
        .kind = TD_BLE_PEER_KBD,
        .authenticated = true,
        .name = "MyKbd",
    };
    td_ble_peer_t known_on = {
        .addr = make_addr(TD_BLE_ADDR_PUBLIC, 0x11, 0x22, 0x33, 0x44, 0x55, 0x02),
        .kind = TD_BLE_PEER_MOUSE,
        .authenticated = false,
        .name = "MyMouse",
    };
    assert(td_ble_peers_upsert(&f.peers, &known_off));
    assert(td_ble_peers_upsert(&f.peers, &known_on));
    f.st.connected_count = 1;
    f.st.ready_count = 1;
    f.st.slots[0] = (td_ble_hid_slot_status_t){
        .connected = true, .ready = true, .encrypted = true, .authenticated = false,
        .kind = TD_BLE_PEER_MOUSE, .addr = known_on.addr, .name = "MyMouse",
    };
    td_ble_scan_merge(&f.scan, &known_off.addr, -50, TD_BLE_PEER_KBD, true, "MyKbd", 5);

    bt_cmd_ops_t ops = {
        .status = f_status, .peers = f_peers, .scan_results = f_scan_results,
        .scan_start = f_scan_start, .pair = f_pair, .pair_cancel = f_pair_cancel,
        .forget = f_forget, .set_receiver = f_set_receiver, .connect = f_connect, .disconnect = NULL,
    };

    /* `bt` -> 2 lines. */
    run_bt(&f, &ops, "");
    assert(f.line_count == 2);
    assert(strcmp(f.lines[0], "bt receiver=off scanning=0 pairing=0 peers=2 connected=1 ready=1") == 0);
    assert(strcmp(f.lines[1], "bt counters decoded=0 forwarded=0 dry=0 kbd_blocked=0 parse_fail=0") == 0);

    /* `bt scan` OK and refused while pairing. */
    run_bt(&f, &ops, "scan");
    assert(f.line_count == 1 && strcmp(f.lines[0], "bt scan ESP_OK") == 0);
    f.st.pairing_active = true;
    run_bt(&f, &ops, "scan");
    assert(strcmp(f.lines[0], "bt scan ESP_ERR_INVALID_STATE detail=pairing in progress") == 0);
    f.st.pairing_active = false;

    /* `bt found` */
    run_bt(&f, &ops, "found");
    assert(f.line_count == 2);
    assert(strcmp(f.lines[0], "bt found scanning=0 count=1") == 0);
    assert(strcmp(f.lines[1], "bt dev addr=aa:bb:cc:dd:ee:01 type=rnd rssi=-50 kind=kbd bonded=1 name=MyKbd") == 0);

    /* `bt pair` without a type takes it from the peer table or the scan cache; neither -> refused before pairing. */
    run_bt(&f, &ops, "pair 01:02:03:04:05:06");
    assert(!f.pair_called && strcmp(f.lines[0], "bt pair ESP_ERR_INVALID_ARG detail=address type unknown: run bt scan first") == 0);
    td_ble_addr_t scanned = make_addr(TD_BLE_ADDR_RANDOM, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06);
    td_ble_scan_merge(&f.scan, &scanned, -60, TD_BLE_PEER_UNKNOWN, false, NULL, 0);
    run_bt(&f, &ops, "pair 01:02:03:04:05:06");
    assert(f.pair_called && f.last_pair_addr.type == TD_BLE_ADDR_RANDOM);
    assert(strcmp(f.lines[0], "bt pair ESP_OK") == 0);
    run_bt(&f, &ops, "pair 01:02:03:04:05:06 pub");
    assert(f.pair_called && f.last_pair_addr.type == TD_BLE_ADDR_PUBLIC);
    assert(strcmp(f.lines[0], "bt pair ESP_OK") == 0);

    /* `bt connect`: known offline -> ops.connect with the canonical RANDOM type; already online or unknown -> no call. */
    run_bt(&f, &ops, "connect aa:bb:cc:dd:ee:01");
    assert(f.connect_called && f.last_connect_addr.type == TD_BLE_ADDR_RANDOM);
    assert(strcmp(f.lines[0], "bt connect ESP_OK") == 0);
    run_bt(&f, &ops, "connect 11:22:33:44:55:02");
    assert(!f.connect_called && strcmp(f.lines[0], "bt connect ESP_ERR_INVALID_STATE detail=peer already connected") == 0);
    run_bt(&f, &ops, "connect 99:99:99:99:99:99");
    assert(!f.connect_called && strcmp(f.lines[0], "bt connect ESP_ERR_NOT_FOUND detail=not a known HID peer") == 0);

    /* `bt forget`: known HID peer -> OK; unknown/phone bond -> ESP_ERR_NOT_FOUND detail=not a known HID peer. */
    run_bt(&f, &ops, "forget aa:bb:cc:dd:ee:01");
    assert(strcmp(f.lines[0], "bt forget ESP_OK") == 0);
    run_bt(&f, &ops, "forget 99:88:77:66:55:44");
    assert(strcmp(f.lines[0], "bt forget ESP_ERR_NOT_FOUND detail=not a known HID peer") == 0);

    /* `bt disconnect`: connected slot with disconnect==NULL -> NOT_SUPPORTED; with disconnect hook -> OK; not connected -> NOT_FOUND. */
    run_bt(&f, &ops, "disconnect 11:22:33:44:55:02");
    assert(strcmp(f.lines[0], "bt disconnect ESP_ERR_NOT_SUPPORTED detail=disconnect not supported by td_ble_hid") == 0);
    run_bt(&f, &ops, "disconnect aa:bb:cc:dd:ee:01");
    assert(strcmp(f.lines[0], "bt disconnect ESP_ERR_NOT_FOUND detail=peer not connected") == 0);
    ops.disconnect = f_disconnect;
    run_bt(&f, &ops, "disconnect all");
    assert(f.disc_called && f.disc_was_all && strcmp(f.lines[0], "bt disconnect ESP_OK") == 0);
    run_bt(&f, &ops, "disconnect 11:22:33:44:55:02");
    assert(f.disc_called && !f.disc_was_all && strcmp(f.lines[0], "bt disconnect ESP_OK") == 0);
    ops.disconnect = NULL;
    /* Cancel in-progress pairing when nothing is connected. */
    f.st.connected_count = 0;
    f.st.slots[0].connected = false;
    f.st.pairing_active = true;
    f.st.pairing_addr = known_off.addr;
    run_bt(&f, &ops, "disconnect aa:bb:cc:dd:ee:01");
    assert(f.cancel_called && strcmp(f.lines[0], "bt disconnect ESP_OK") == 0);
    f.st.pairing_active = false;
    ops.disconnect = f_disconnect;
    run_bt(&f, &ops, "disconnect all");
    assert(f.disc_called && f.disc_was_all && strcmp(f.lines[0], "bt disconnect ESP_OK") == 0);
    f.st.pairing_active = true;
    run_bt(&f, &ops, "disconnect all");
    assert(f.disc_called && f.cancel_called && strcmp(f.lines[0], "bt disconnect ESP_OK") == 0);
    f.st.pairing_active = false;
    ops.disconnect = NULL;
    run_bt(&f, &ops, "disconnect all");
    assert(strcmp(f.lines[0], "bt disconnect ESP_ERR_NOT_SUPPORTED detail=disconnect not supported by td_ble_hid") == 0);

    /* `bt peers` */
    run_bt(&f, &ops, "peers");
    assert(f.line_count == 3);
    assert(strcmp(f.lines[0], "bt peers count=2 max=6") == 0);
    assert(strcmp(f.lines[1], "bt peer addr=aa:bb:cc:dd:ee:01 type=rnd state=offline kind=kbd auth=1 blocked=0 name=MyKbd") == 0);
    assert(strcmp(f.lines[2], "bt peer addr=11:22:33:44:55:02 type=pub state=offline kind=mouse auth=0 blocked=0 name=MyMouse") == 0);

    /* `bt receiver on|off|dry` and PAUSED policy (dry refused while paused; on/off clear paused). */
    run_bt(&f, &ops, "receiver on");
    assert(strcmp(f.lines[0], "bt receiver on ESP_OK") == 0 && f.st.rx_mode == TD_BLE_HID_RX_ON);
    f.st.rx_mode = TD_BLE_HID_RX_PAUSED;
    run_bt(&f, &ops, "receiver dry");
    assert(strcmp(f.lines[0], "bt receiver dry ESP_ERR_INVALID_STATE detail=receiver is paused; use on or off") == 0);
    assert(f.st.rx_mode == TD_BLE_HID_RX_PAUSED);
    run_bt(&f, &ops, "receiver on");
    assert(strcmp(f.lines[0], "bt receiver on ESP_OK") == 0 && f.st.rx_mode == TD_BLE_HID_RX_ON);
    run_bt(&f, &ops, "receiver dry");
    assert(strcmp(f.lines[0], "bt receiver dry ESP_OK") == 0 && f.st.rx_mode == TD_BLE_HID_RX_DRY);
    run_bt(&f, &ops, "receiver off");
    assert(strcmp(f.lines[0], "bt receiver off ESP_OK") == 0 && f.st.rx_mode == TD_BLE_HID_RX_OFF);

    /* Usage errors return "error expected <usage>". */
    run_bt(&f, &ops, "bogus");
    assert(strncmp(f.lines[0], "error expected ", 15) == 0);
    run_bt(&f, &ops, "pair bad");
    assert(strcmp(f.lines[0], "error expected bt pair <addr> [pub|rnd]") == 0);

    puts("PASS bt_cmd exec: all subcommands, error details, PAUSED policy, phone bond protection");
}

/* ---- 4. HID state=receiver and pause-policy table ---- */

static void test_pause_policy(void)
{
    assert(strcmp(hid_state_name(HID_STATE_IDLE), "idle") == 0);
    assert(strcmp(hid_state_name(HID_STATE_RUNNING), "running") == 0);
    assert(strcmp(hid_state_name(HID_STATE_LIVE), "live") == 0);
    assert(strcmp(hid_state_name(HID_STATE_RECEIVER), "receiver") == 0);

    hid_status_t hs = {.state = HID_STATE_RECEIVER, .script = "", .line = 0, .result = "-", .detail = ""};
    char line[160];
    hid_status_line(&hs, line, sizeof(line));
    assert(strcmp(line, "hid state=receiver script=- line=0 result=- detail=-") == 0);

    /* Exhaustive pause-policy table verification for every td_hid_stop_t value and out-of-range values. */
    static const struct { int why; bool pauses; } policy[] = {
        {TD_HID_STOP_NONE,     false},
        {TD_HID_STOP_COMMAND,  true},
        {TD_HID_STOP_FINISHED, false},
        {TD_HID_STOP_LINK,     true},
        {TD_HID_STOP_USB,      true},
        {TD_HID_STOP_TIMEOUT,  false},
        {TD_HID_STOP_BUTTON,   true},
        {TD_HID_STOP_FAULT,    true},
        {-1,                   true},  /* unknown: fail-closed */
        {TD_HID_STOP_FAULT + 1, true},
        {99,                   true},
    };
    for (size_t i = 0; i < sizeof(policy) / sizeof(policy[0]); i++) {
        assert(hid_stop_pauses_receiver(policy[i].why) == policy[i].pauses);
    }

    puts("PASS pause policy: every td_hid_stop_t verified, FINISHED keeps receiver, stops pause, state=receiver");
}

/* ---- 5. Non-blocking sink-to-queue behaviour and drop accounting ---- */

#define FAKE_Q_CAP 4U
typedef struct {
    td_hid_report_t items[FAKE_Q_CAP];
    size_t head;
    size_t count;
    uint32_t calls;
} fake_q_t;

static bool fake_q_enqueue(const td_hid_report_t *r, void *ctx)
{
    fake_q_t *q = ctx;
    q->calls++;
    if (q->count >= FAKE_Q_CAP) { return false; }
    q->items[(q->head + q->count) % FAKE_Q_CAP] = *r;
    q->count++;
    return true;
}

static bool fake_q_dequeue(fake_q_t *q, td_hid_report_t *out)
{
    if (q->count == 0U) { return false; }
    *out = q->items[q->head];
    q->head = (q->head + 1U) % FAKE_Q_CAP;
    q->count--;
    return true;
}

static void test_sink_to_queue(void)
{
    fake_q_t q;
    memset(&q, 0, sizeof(q));
    hid_rx_sink_stats_t stats = {0};

    /* Fill queue to capacity while HID_STATE_IDLE: non-blocking enqueue accepts 4, drops 2 as full. */
    for (uint8_t i = 0; i < 6; i++) {
        td_hid_report_t r = {.kind = TD_HID_KEYBOARD, .u.kbd = {.mods = 0, .keys = {(uint8_t)(0x04U + i)}}};
        bool ok = hid_rx_sink_push(HID_STATE_IDLE, &r, fake_q_enqueue, &q, &stats);
        assert(ok == (i < FAKE_Q_CAP));
    }
    assert(q.count == FAKE_Q_CAP && q.calls == 6U);
    assert(stats.queued == 4U && stats.dropped_full == 2U && stats.dropped_busy == 0U);

    /* Drain 2 items in FIFO order and enqueue 2 more while HID_STATE_RECEIVER. */
    td_hid_report_t out;
    assert(fake_q_dequeue(&q, &out) && out.kind == TD_HID_KEYBOARD && out.u.kbd.keys[0] == 0x04U);
    assert(fake_q_dequeue(&q, &out) && out.kind == TD_HID_KEYBOARD && out.u.kbd.keys[0] == 0x05U);
    td_hid_report_t m = {.kind = TD_HID_MOUSE, .u.mouse = {.buttons = TD_HID_BUTTON_LEFT, .dx = 10, .dy = -5}};
    assert(hid_rx_sink_push(HID_STATE_RECEIVER, &m, fake_q_enqueue, &q, &stats));
    assert(hid_rx_sink_push(HID_STATE_RECEIVER, &m, fake_q_enqueue, &q, &stats));
    assert(!hid_rx_sink_push(HID_STATE_RECEIVER, &m, fake_q_enqueue, &q, &stats));
    assert(stats.queued == 6U && stats.dropped_full == 3U && stats.dropped_busy == 0U);

    /* Drain queue so room is available, then verify RUNNING and LIVE drop immediately without calling enqueue. */
    while (fake_q_dequeue(&q, &out)) {}
    assert(q.count == 0U);
    uint32_t calls_before = q.calls;
    assert(!hid_rx_sink_push(HID_STATE_RUNNING, &m, fake_q_enqueue, &q, &stats));
    assert(!hid_rx_sink_push(HID_STATE_LIVE, &m, fake_q_enqueue, &q, &stats));
    assert(q.calls == calls_before && q.count == 0U);
    assert(stats.queued == 6U && stats.dropped_full == 3U && stats.dropped_busy == 2U);

    /* Defensive NULL checks. */
    assert(!hid_rx_sink_push(HID_STATE_IDLE, NULL, fake_q_enqueue, &q, &stats));
    assert(!hid_rx_sink_push(HID_STATE_IDLE, &m, NULL, &q, &stats));
    assert(stats.dropped_full == 4U);

    puts("PASS sink-to-queue: non-blocking FIFO, full drops counted, busy (script/live) drops never queued");
}

/* ---- 6. `bt` #done echo verification ---- */

static void test_bt_echo(void)
{
    static const char *const cases[][2] = {
        {"bt", "#done bt"},
        {"bt scan", "#done bt scan"},
        {"bt found", "#done bt found"},
        {"bt pair aa:bb:cc:dd:ee:ff", "#done bt pair aa:bb:cc:dd:ee:ff"},
        {"bt pair aa:bb:cc:dd:ee:ff rnd", "#done bt pair aa:bb:cc:dd:ee:ff rnd"},
        {"bt connect aa:bb:cc:dd:ee:ff", "#done bt connect aa:bb:cc:dd:ee:ff"},
        {"bt disconnect all", "#done bt disconnect all"},
        {"bt forget aa:bb:cc:dd:ee:ff", "#done bt forget aa:bb:cc:dd:ee:ff"},
        {"bt peers", "#done bt peers"},
        {"bt receiver on", "#done bt receiver on"},
        {"bt receiver dry", "#done bt receiver dry"},
        {"bt bogus secret", "#done bt *"},
    };
    char out[COMMAND_REPLY_MAX + 1U];
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        command_done_echo(cases[i][0], out, sizeof(out));
        assert(strcmp(out, cases[i][1]) == 0);
        assert(strlen(out) <= COMMAND_REPLY_MAX);
    }
    puts("PASS bt #done echo: every bt subcommand echoed full, unknown subcommand masked as 'bt *'");
}

int main(void)
{
    test_parse();
    test_formatting();
    test_exec();
    test_pause_policy();
    test_sink_to_queue();
    test_bt_echo();
    return 0;
}
