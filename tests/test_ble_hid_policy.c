/* Host tests for components/td_ble/td_ble_hid_policy.c:
 * receiver mode transitions, phone and central link security enforcement,
 * auto-reconnect candidate selection, and scan duty-cycle selection. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "td_ble_hid_policy.h"

static td_ble_peer_t make_peer(uint8_t type, uint8_t b0, uint8_t kind, const char *name)
{
    td_ble_peer_t p;
    memset(&p, 0, sizeof(p));
    p.addr.type = type;
    p.addr.val[0] = b0;
    p.addr.val[5] = 0xAA;
    p.kind = kind;
    p.authenticated = (kind != TD_BLE_PEER_MOUSE);
    if (name) {
        strncpy(p.name, name, sizeof(p.name) - 1U);
    }
    return p;
}

static void test_rx_transitions(void)
{
    /* Exhaustive 4x4 transition matrix. */
    static const bool expect[4][4] = {
        /* OFF    -> */ {true,  true,  true,  false},
        /* ON     -> */ {true,  true,  true,  true },
        /* DRY    -> */ {true,  true,  true,  true },
        /* PAUSED -> */ {true,  true,  false, true },
    };
    for (int cur = 0; cur < 4; cur++) {
        for (int req = 0; req < 4; req++) {
            td_ble_hid_rx_mode_t out = (td_ble_hid_rx_mode_t)0x5A;
            bool ok = td_ble_hid_policy_rx_transition((td_ble_hid_rx_mode_t)cur,
                                                      (td_ble_hid_rx_mode_t)req,
                                                      &out);
            assert(ok == expect[cur][req]);
            if (ok) {
                assert(out == (td_ble_hid_rx_mode_t)req);
            } else {
                assert(out == (td_ble_hid_rx_mode_t)0x5A);
            }
        }
    }
    /* NULL out pointer allowed; out-of-range modes rejected. */
    assert(td_ble_hid_policy_rx_transition(TD_BLE_HID_RX_PAUSED, TD_BLE_HID_RX_ON, NULL));
    assert(!td_ble_hid_policy_rx_transition(TD_BLE_HID_RX_PAUSED, TD_BLE_HID_RX_DRY, NULL));
    assert(!td_ble_hid_policy_rx_transition((td_ble_hid_rx_mode_t)4, TD_BLE_HID_RX_ON, NULL));
    assert(!td_ble_hid_policy_rx_transition(TD_BLE_HID_RX_ON, (td_ble_hid_rx_mode_t)99, NULL));

    assert(!strcmp(td_ble_hid_rx_mode_name(TD_BLE_HID_RX_OFF), "off"));
    assert(!strcmp(td_ble_hid_rx_mode_name(TD_BLE_HID_RX_ON), "on"));
    assert(!strcmp(td_ble_hid_rx_mode_name(TD_BLE_HID_RX_DRY), "dry"));
    assert(!strcmp(td_ble_hid_rx_mode_name(TD_BLE_HID_RX_PAUSED), "paused"));
    assert(!strcmp(td_ble_hid_rx_mode_name((td_ble_hid_rx_mode_t)4), "?"));

    puts("PASS rx transitions: 4x4 matrix, PAUSED cleared only by ON or OFF, invalid rejected");
}

static void test_phone_security(void)
{
    assert(td_ble_hid_policy_check_phone(NULL) == TD_BLE_SEC_TERMINATE);

    /* Good phone link: encrypted, 16-byte key, SC, MITM-authenticated. */
    td_ble_sec_check_t good = {
        .known_bond = true,
        .pairing_requested = false,
        .sc = true,
        .authenticated = true,
        .encrypted = true,
        .key_size = 16,
    };
    assert(td_ble_hid_policy_check_phone(&good) == TD_BLE_SEC_ACCEPT);

    /* Unauthenticated Just Works bond from a NoIO attacker: delete bond and terminate. */
    td_ble_sec_check_t jw = good;
    jw.authenticated = false;
    assert(td_ble_hid_policy_check_phone(&jw) == TD_BLE_SEC_DELETE_BOND_AND_TERMINATE);

    /* Non-SC (legacy) bond: delete bond and terminate. */
    td_ble_sec_check_t legacy = good;
    legacy.sc = false;
    assert(td_ble_hid_policy_check_phone(&legacy) == TD_BLE_SEC_DELETE_BOND_AND_TERMINATE);

    /* Short key (< 16 bytes): delete bond and terminate. */
    td_ble_sec_check_t short_key = good;
    short_key.key_size = 15;
    assert(td_ble_hid_policy_check_phone(&short_key) == TD_BLE_SEC_DELETE_BOND_AND_TERMINATE);
    short_key.key_size = 7;
    assert(td_ble_hid_policy_check_phone(&short_key) == TD_BLE_SEC_DELETE_BOND_AND_TERMINATE);

    /* Unencrypted with bond record: delete bond and terminate. */
    td_ble_sec_check_t unenc = good;
    unenc.encrypted = false;
    assert(td_ble_hid_policy_check_phone(&unenc) == TD_BLE_SEC_DELETE_BOND_AND_TERMINATE);

    /* Failing link without a stored bond: terminate only (nothing to delete). */
    td_ble_sec_check_t no_bond = jw;
    no_bond.known_bond = false;
    assert(td_ble_hid_policy_check_phone(&no_bond) == TD_BLE_SEC_TERMINATE);

    /* Exhaustive sweep over all combinations of the 4 booleans and key_size in {0, 7, 15, 16}. */
    static const uint8_t sizes[] = {0, 7, 15, 16};
    for (int b = 0; b < 2; b++) {
        for (int sc = 0; sc < 2; sc++) {
            for (int auth = 0; auth < 2; auth++) {
                for (int enc = 0; enc < 2; enc++) {
                    for (size_t s = 0; s < sizeof(sizes); s++) {
                        td_ble_sec_check_t c = {
                            .known_bond = b != 0,
                            .sc = sc != 0,
                            .authenticated = auth != 0,
                            .encrypted = enc != 0,
                            .key_size = sizes[s],
                        };
                        td_ble_sec_action_t got = td_ble_hid_policy_check_phone(&c);
                        bool ok = c.encrypted && c.key_size >= 16U && c.sc && c.authenticated;
                        td_ble_sec_action_t want = ok ? TD_BLE_SEC_ACCEPT
                                                      : c.known_bond ? TD_BLE_SEC_DELETE_BOND_AND_TERMINATE
                                                                     : TD_BLE_SEC_TERMINATE;
                        assert(got == want);
                    }
                }
            }
        }
    }

    puts("PASS phone security: SC+MITM+enc+16B required, weak/JW bonds deleted and terminated");
}

static void test_central_security(void)
{
    assert(td_ble_hid_policy_central_gate(NULL) == TD_BLE_SEC_TERMINATE);
    assert(td_ble_hid_policy_check_central(NULL) == TD_BLE_SEC_TERMINATE);

    /* Early gate: unknown peripheral with no user pairing request is terminated immediately. */
    td_ble_sec_check_t c = {0};
    assert(td_ble_hid_policy_central_gate(&c) == TD_BLE_SEC_TERMINATE);
    assert(td_ble_hid_policy_check_central(&c) == TD_BLE_SEC_TERMINATE);

    /* User-requested pairing passes the gate. */
    c.pairing_requested = true;
    assert(td_ble_hid_policy_central_gate(&c) == TD_BLE_SEC_ACCEPT);

    /* Known bonded HID peer passes the gate even without a fresh pairing request. */
    c.pairing_requested = false;
    c.known_bond = true;
    assert(td_ble_hid_policy_central_gate(&c) == TD_BLE_SEC_ACCEPT);

    /* Post-encryption check: authenticated SC keyboard accepted. */
    td_ble_sec_check_t kbd = {
        .known_bond = false,
        .pairing_requested = true,
        .sc = true,
        .authenticated = true,
        .encrypted = true,
        .key_size = 16,
    };
    assert(td_ble_hid_policy_check_central(&kbd) == TD_BLE_SEC_ACCEPT);

    /* Just Works SC mouse (unauthenticated) is accepted at link level; keyboard reports are
     * blocked downstream by td_hogp_mixer_input(). */
    td_ble_sec_check_t mouse = kbd;
    mouse.authenticated = false;
    assert(td_ble_hid_policy_check_central(&mouse) == TD_BLE_SEC_ACCEPT);

    /* Reconnecting known bonded mouse without pairing_requested: accepted. */
    mouse.pairing_requested = false;
    mouse.known_bond = true;
    assert(td_ble_hid_policy_check_central(&mouse) == TD_BLE_SEC_ACCEPT);

    /* Legacy pairing (sc == false): delete bond and terminate. */
    td_ble_sec_check_t legacy = kbd;
    legacy.sc = false;
    assert(td_ble_hid_policy_check_central(&legacy) == TD_BLE_SEC_DELETE_BOND_AND_TERMINATE);

    /* Short key (< 16 bytes): delete bond and terminate. */
    td_ble_sec_check_t short_key = kbd;
    short_key.key_size = 12;
    assert(td_ble_hid_policy_check_central(&short_key) == TD_BLE_SEC_DELETE_BOND_AND_TERMINATE);

    /* Unencrypted: delete bond and terminate. */
    td_ble_sec_check_t unenc = kbd;
    unenc.encrypted = false;
    assert(td_ble_hid_policy_check_central(&unenc) == TD_BLE_SEC_DELETE_BOND_AND_TERMINATE);

    /* Unrequested unknown link even if encrypted: terminate without trusting it. */
    td_ble_sec_check_t unasked = kbd;
    unasked.pairing_requested = false;
    unasked.known_bond = false;
    assert(td_ble_hid_policy_check_central(&unasked) == TD_BLE_SEC_TERMINATE);

    puts("PASS central security: unknown refused, SC+16B required, JW allowed for mice, legacy rejected");
}

static void test_reconnect_candidates(void)
{
    td_ble_peer_table_t peers;
    td_ble_peers_init(&peers);
    bool online[TD_BLE_HID_PEERS_MAX] = {0};
    bool has_bond[TD_BLE_HID_PEERS_MAX] = {0};

    /* Empty table -> none. */
    assert(td_ble_hid_policy_pick_reconnect(&peers, online, has_bond, TD_BLE_HID_RX_ON, 2, 0) == -1);
    assert(td_ble_hid_policy_pick_reconnect(NULL, online, has_bond, TD_BLE_HID_RX_ON, 2, 0) == -1);

    /* Populate 3 HID peers; phone bond is NOT in this table and can never be chosen. */
    td_ble_peer_t p0 = make_peer(TD_BLE_ADDR_PUBLIC, 0x01, TD_BLE_PEER_KBD, "KBD-1");
    td_ble_peer_t p1 = make_peer(TD_BLE_ADDR_RANDOM, 0x02, TD_BLE_PEER_MOUSE, "Mouse-1");
    td_ble_peer_t p2 = make_peer(TD_BLE_ADDR_PUBLIC, 0x03, TD_BLE_PEER_COMBO, "Combo-1");
    assert(td_ble_peers_upsert(&peers, &p0));
    assert(td_ble_peers_upsert(&peers, &p1));
    assert(td_ble_peers_upsert(&peers, &p2));
    has_bond[0] = true;
    has_bond[1] = true;
    has_bond[2] = true;

    /* Receiver OFF or PAUSED -> never reconnect. */
    assert(td_ble_hid_policy_pick_reconnect(&peers, online, has_bond, TD_BLE_HID_RX_OFF, 2, 0) == -1);
    assert(td_ble_hid_policy_pick_reconnect(&peers, online, has_bond, TD_BLE_HID_RX_PAUSED, 2, 0) == -1);
    /* No free slots -> never reconnect. */
    assert(td_ble_hid_policy_pick_reconnect(&peers, online, has_bond, TD_BLE_HID_RX_ON, 0, 0) == -1);

    /* Round-robin ordering from start_idx in ON and DRY modes. */
    assert(td_ble_hid_policy_pick_reconnect(&peers, online, has_bond, TD_BLE_HID_RX_ON, 2, 0) == 0);
    assert(td_ble_hid_policy_pick_reconnect(&peers, online, has_bond, TD_BLE_HID_RX_ON, 2, 1) == 1);
    assert(td_ble_hid_policy_pick_reconnect(&peers, online, has_bond, TD_BLE_HID_RX_ON, 2, 2) == 2);
    assert(td_ble_hid_policy_pick_reconnect(&peers, online, has_bond, TD_BLE_HID_RX_ON, 2, 3) == 0);
    assert(td_ble_hid_policy_pick_reconnect(&peers, online, has_bond, TD_BLE_HID_RX_DRY, 1, 1) == 1);

    /* Online peer and peer missing bond keys are skipped. */
    online[0] = true;
    has_bond[1] = false;
    assert(td_ble_hid_policy_pick_reconnect(&peers, online, has_bond, TD_BLE_HID_RX_ON, 1, 0) == 2);
    assert(td_ble_hid_policy_pick_reconnect(&peers, online, has_bond, TD_BLE_HID_RX_ON, 1, 1) == 2);
    online[2] = true;
    assert(td_ble_hid_policy_pick_reconnect(&peers, online, has_bond, TD_BLE_HID_RX_ON, 1, 0) == -1);

    /* Verify a phone address absent from peers cannot be selected even when bonded in NimBLE:
     * td_ble_peers_find returns -1 for the phone, and pick_reconnect only indexes peers[0..count). */
    td_ble_addr_t phone = {.type = TD_BLE_ADDR_PUBLIC, .val = {0x99, 0, 0, 0, 0, 0xFF}};
    assert(td_ble_peers_find(&peers, &phone) == -1);
    online[0] = false;
    int idx = td_ble_hid_policy_pick_reconnect(&peers, online, has_bond, TD_BLE_HID_RX_ON, 1, 0);
    assert(idx == 0 && !td_ble_addr_equal(&peers.peers[idx].addr, &phone));

    puts("PASS reconnect candidates: mode/slot/bond/online gating, round-robin, phone excluded");
}

static void test_scan_selection(void)
{
    td_ble_scan_op_t op = TD_BLE_SCAN_OP_USER;
    td_ble_scan_cfg_t cfg;

    /* Idle -> NONE. */
    assert(!td_ble_hid_policy_scan_cfg(false, false, false, &op, &cfg));
    assert(op == TD_BLE_SCAN_OP_NONE && cfg.interval_ms == 0 && cfg.window_ms == 0);

    /* Auto-reconnect only -> passive 480/30 ms (6.25% <= 10% duty cycle, window >= 20 ms), indefinite. */
    assert(td_ble_hid_policy_scan_cfg(false, false, true, &op, &cfg));
    assert(op == TD_BLE_SCAN_OP_RECONNECT && !cfg.active && !cfg.filter_duplicates &&
           cfg.interval_ms == 480 && cfg.window_ms == 30 && cfg.duration_ms == 0);
    assert(cfg.window_ms >= 20 && cfg.window_ms * 10U <= cfg.interval_ms);

    /* User scan overrides auto-reconnect -> active 50/30 ms, 10 s, filter_duplicates=0. */
    assert(td_ble_hid_policy_scan_cfg(false, true, true, &op, &cfg));
    assert(op == TD_BLE_SCAN_OP_USER && cfg.active && !cfg.filter_duplicates &&
           cfg.interval_ms == 50 && cfg.window_ms == 30 && cfg.duration_ms == 10000);

    /* User connect overrides everything -> no scan (NimBLE ALLOW_CONNECT_WITH_SCAN=n). */
    assert(!td_ble_hid_policy_scan_cfg(true, true, true, &op, &cfg));
    assert(op == TD_BLE_SCAN_OP_NONE);
    assert(!td_ble_hid_policy_scan_cfg(true, false, true, &op, &cfg));
    assert(op == TD_BLE_SCAN_OP_NONE);

    /* NULL out pointers accepted. */
    assert(td_ble_hid_policy_scan_cfg(false, true, false, NULL, NULL));

    puts("PASS scan selection: priority connect > user scan > reconnect, exact duty cycles");
}

/* Minimal self-contained FIPS-197 AES-128 ECB (big-endian) for host-side verification of
 * td_ble_hid_rpa_matches_irk() against the Bluetooth Core Spec Vol 3 Part H App. D.7
 * sample vector (and FIPS-197 Appendix B). Zero external dependencies. */
static const uint8_t k_sbox[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16,
};

static uint8_t xtime(uint8_t x) { return (uint8_t)((x << 1) ^ ((x & 0x80U) ? 0x1BU : 0x00U)); }

static int ref_aes128_ecb(void *ctx, const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
{
    if (ctx && *(const int *)ctx) {
        return -1;
    }
    uint8_t rk[176];
    memcpy(rk, key, 16);
    static const uint8_t rcon[10] = {0x01,0x02,0x04,0x08,0x10,0x20,0x40,0x80,0x1b,0x36};
    for (size_t i = 4; i < 44; i++) {
        uint8_t t[4];
        memcpy(t, rk + (i - 1U) * 4U, 4);
        if ((i & 3U) == 0U) {
            uint8_t tmp = t[0];
            t[0] = k_sbox[t[1]] ^ rcon[i / 4U - 1U];
            t[1] = k_sbox[t[2]];
            t[2] = k_sbox[t[3]];
            t[3] = k_sbox[tmp];
        }
        for (size_t j = 0; j < 4; j++) {
            rk[i * 4U + j] = rk[(i - 4U) * 4U + j] ^ t[j];
        }
    }
    uint8_t s[16];
    for (size_t i = 0; i < 16; i++) { s[i] = in[i] ^ rk[i]; }
    for (size_t round = 1; round <= 10; round++) {
        for (size_t i = 0; i < 16; i++) { s[i] = k_sbox[s[i]]; }
        uint8_t t = s[1]; s[1] = s[5]; s[5] = s[9]; s[9] = s[13]; s[13] = t;
        t = s[2]; s[2] = s[10]; s[10] = t; t = s[6]; s[6] = s[14]; s[14] = t;
        t = s[15]; s[15] = s[11]; s[11] = s[7]; s[7] = s[3]; s[3] = t;
        if (round < 10) {
            for (size_t c = 0; c < 4; c++) {
                uint8_t *col = s + c * 4U;
                uint8_t a = col[0], b = col[1], d = col[2], e = col[3];
                uint8_t u = a ^ b ^ d ^ e;
                col[0] ^= u ^ xtime(a ^ b);
                col[1] ^= u ^ xtime(b ^ d);
                col[2] ^= u ^ xtime(d ^ e);
                col[3] ^= u ^ xtime(e ^ a);
            }
        }
        for (size_t i = 0; i < 16; i++) { s[i] ^= rk[round * 16U + i]; }
    }
    memcpy(out, s, 16);
    return 0;
}

static void test_rpa_resolution(void)
{
    /* Sanity-check the reference AES-128 against FIPS-197 Appendix B first. */
    static const uint8_t fips_k[16] = {0x2b,0x7e,0x15,0x16,0x28,0xae,0xd2,0xa6,0xab,0xf7,0x15,0x88,0x09,0xcf,0x4f,0x3c};
    static const uint8_t fips_p[16] = {0x32,0x43,0xf6,0xa8,0x88,0x5a,0x30,0x8d,0x31,0x31,0x98,0xa2,0xe0,0x37,0x07,0x34};
    static const uint8_t fips_c[16] = {0x39,0x25,0x84,0x1d,0x02,0xdc,0x09,0xfb,0xdc,0x11,0x85,0x97,0x19,0x6a,0x0b,0x32};
    uint8_t out[16] = {0};
    assert(ref_aes128_ecb(NULL, fips_k, fips_p, out) == 0);
    assert(memcmp(out, fips_c, 16) == 0);

    /* Bluetooth Core Spec Vol 3 Part H Appendix D.7 (ah sample data):
     *   k (BE)     = ec0234a3 57c8ad05 341010a6 0a397d9b
     *   r = prand  = 708194 (MSB=0x70, bits 7:6 == 0b01 -> valid RPA)
     *   ah(k, r)   = 0dfbaa
     * In NimBLE / Bluetooth little-endian storage:
     *   irk[0..15] = {9b, 7d, 39, 0a, a6, 10, 10, 34, 05, ad, c8, 57, a3, 34, 02, ec}
     *   rpa[0..5]  = {aa, fb, 0d, 94, 81, 70}  (formatted: 70:81:94:0d:fb:aa). */
    static const uint8_t irk_le[16] = {
        0x9b, 0x7d, 0x39, 0x0a, 0xa6, 0x10, 0x10, 0x34,
        0x05, 0xad, 0xc8, 0x57, 0xa3, 0x34, 0x02, 0xec,
    };
    static const uint8_t rpa_le[6] = {0xaa, 0xfb, 0x0d, 0x94, 0x81, 0x70};

    assert(td_ble_hid_rpa_is_candidate(rpa_le));
    assert(td_ble_hid_rpa_matches_irk(rpa_le, irk_le, ref_aes128_ecb, NULL));

    /* Single-bit flips in hash, prand, or IRK must fail. */
    uint8_t bad_rpa[6];
    memcpy(bad_rpa, rpa_le, 6);
    bad_rpa[0] ^= 0x01U;
    assert(!td_ble_hid_rpa_matches_irk(bad_rpa, irk_le, ref_aes128_ecb, NULL));
    memcpy(bad_rpa, rpa_le, 6);
    bad_rpa[3] ^= 0x01U;
    assert(!td_ble_hid_rpa_matches_irk(bad_rpa, irk_le, ref_aes128_ecb, NULL));

    uint8_t bad_irk[16];
    memcpy(bad_irk, irk_le, 16);
    bad_irk[0] ^= 0x80U;
    assert(!td_ble_hid_rpa_matches_irk(rpa_le, bad_irk, ref_aes128_ecb, NULL));

    /* Non-RPA top two bits (0b00 NRPA, 0b10 reserved, 0b11 static random) rejected. */
    static const uint8_t top_bits[] = {0x00U, 0x80U, 0xC0U};
    for (size_t i = 0; i < sizeof(top_bits); i++) {
        uint8_t non_rpa[6];
        memcpy(non_rpa, rpa_le, 6);
        non_rpa[5] = (uint8_t)((non_rpa[5] & 0x3FU) | top_bits[i]);
        assert(!td_ble_hid_rpa_is_candidate(non_rpa));
        assert(!td_ble_hid_rpa_matches_irk(non_rpa, irk_le, ref_aes128_ecb, NULL));
    }

    /* All-zero IRK, NULL pointers, and failing AES callback all return false. */
    uint8_t zero_irk[16] = {0};
    assert(!td_ble_hid_rpa_matches_irk(rpa_le, zero_irk, ref_aes128_ecb, NULL));
    assert(!td_ble_hid_rpa_is_candidate(NULL));
    assert(!td_ble_hid_rpa_matches_irk(NULL, irk_le, ref_aes128_ecb, NULL));
    assert(!td_ble_hid_rpa_matches_irk(rpa_le, NULL, ref_aes128_ecb, NULL));
    assert(!td_ble_hid_rpa_matches_irk(rpa_le, irk_le, NULL, NULL));
    int fail = 1;
    assert(!td_ble_hid_rpa_matches_irk(rpa_le, irk_le, ref_aes128_ecb, &fail));

    puts("PASS rpa resolution: Core Spec Vol 3 Part H App. D.7 ah(IRK, prand) vector, non-RPA/zero-IRK/bit-flip rejected");
}

int main(void)
{
    test_rx_transitions();
    test_phone_security();
    test_central_security();
    test_reconnect_candidates();
    test_scan_selection();
    test_rpa_resolution();
    return 0;
}
