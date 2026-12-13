/* Host tests for components/td_ble/td_ble_peers.c:
 * address helpers, name cleaning, peer table ops, versioned NVS blob codec,
 * bond-slot eviction policy, and scan-result merging. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "td_ble_peers.h"

static td_ble_addr_t make_addr(uint8_t type, uint8_t b5, uint8_t b4, uint8_t b3, uint8_t b2, uint8_t b1, uint8_t b0)
{
    td_ble_addr_t a = {.type = type, .val = {b0, b1, b2, b3, b4, b5}};
    return a;
}

static uint32_t crc32_ref(const uint8_t *data, size_t len)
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

static void patch_crc(uint8_t *blob, size_t len)
{
    assert(len >= 4U);
    uint32_t crc = crc32_ref(blob, len - 4U);
    blob[len - 4U] = (uint8_t)(crc & 0xFFU);
    blob[len - 3U] = (uint8_t)((crc >> 8) & 0xFFU);
    blob[len - 2U] = (uint8_t)((crc >> 16) & 0xFFU);
    blob[len - 1U] = (uint8_t)((crc >> 24) & 0xFFU);
}

static void test_addresses(void)
{
    assert(td_ble_addr_norm_type(0) == TD_BLE_ADDR_PUBLIC);
    assert(td_ble_addr_norm_type(2) == TD_BLE_ADDR_PUBLIC);
    assert(td_ble_addr_norm_type(1) == TD_BLE_ADDR_RANDOM);
    assert(td_ble_addr_norm_type(3) == TD_BLE_ADDR_RANDOM);
    for (unsigned t = 4; t <= 255; t++) {
        assert(td_ble_addr_norm_type((uint8_t)t) == TD_BLE_ADDR_INVALID);
    }

    assert(!strcmp(td_ble_addr_type_name(0), "pub"));
    assert(!strcmp(td_ble_addr_type_name(2), "pub"));
    assert(!strcmp(td_ble_addr_type_name(1), "rnd"));
    assert(!strcmp(td_ble_addr_type_name(3), "rnd"));
    assert(!strcmp(td_ble_addr_type_name(4), "?"));
    assert(!strcmp(td_ble_addr_type_name(0xFF), "?"));

    uint8_t parsed_type = 0xAA;
    assert(td_ble_addr_type_parse("pub", &parsed_type) && parsed_type == TD_BLE_ADDR_PUBLIC);
    assert(td_ble_addr_type_parse("rnd", &parsed_type) && parsed_type == TD_BLE_ADDR_RANDOM);
    parsed_type = 0xAA;
    assert(!td_ble_addr_type_parse("PUB", &parsed_type) && parsed_type == 0xAA);
    assert(!td_ble_addr_type_parse("public", &parsed_type));
    assert(!td_ble_addr_type_parse("", &parsed_type));
    assert(!td_ble_addr_type_parse(NULL, &parsed_type));
    assert(!td_ble_addr_type_parse("pub", NULL));

    assert(!strcmp(td_ble_peer_kind_name(TD_BLE_PEER_UNKNOWN), "-"));
    assert(!strcmp(td_ble_peer_kind_name(TD_BLE_PEER_KBD), "kbd"));
    assert(!strcmp(td_ble_peer_kind_name(TD_BLE_PEER_MOUSE), "mouse"));
    assert(!strcmp(td_ble_peer_kind_name(TD_BLE_PEER_COMBO), "combo"));
    assert(!strcmp(td_ble_peer_kind_name(4), "-"));
    assert(!strcmp(td_ble_peer_kind_name(0xFF), "-"));

    /* Format and parse round trip with MSB in val[5], LSB in val[0]. */
    td_ble_addr_t a = make_addr(TD_BLE_ADDR_PUBLIC, 0xAA, 0xBB, 0xCC, 0x01, 0x23, 0xEF);
    char text[18];
    td_ble_addr_format(&a, text);
    assert(!strcmp(text, "aa:bb:cc:01:23:ef"));

    uint8_t val[6] = {0};
    assert(td_ble_addr_parse("aa:bb:cc:01:23:ef", val));
    assert(memcmp(val, a.val, 6) == 0);
    memset(val, 0, sizeof(val));
    assert(td_ble_addr_parse("AA:Bb:cC:01:23:Ef", val));
    assert(memcmp(val, a.val, 6) == 0);

    /* Reject malformed addresses and leave output untouched on error. */
    uint8_t sentinel[6] = {1, 2, 3, 4, 5, 6};
    memcpy(val, sentinel, 6);
    static const char *const bad_addrs[] = {
        "",
        "aa:bb:cc:dd:ee",
        "aa:bb:cc:dd:ee:f",
        "aa:bb:cc:dd:ee:ff0",
        "aa:bb:cc:dd:ee:ff ",
        " aa:bb:cc:dd:ee:ff",
        "aa-bb-cc-dd-ee-ff",
        "aa:bb:cc:dd:ee:fg",
        "aa:bb:cc:dd:ee:ff:00",
        "gg:bb:cc:dd:ee:ff",
        "a:bb:cc:dd:ee:ff",
    };
    for (size_t i = 0; i < sizeof(bad_addrs) / sizeof(bad_addrs[0]); i++) {
        assert(!td_ble_addr_parse(bad_addrs[i], val));
        assert(memcmp(val, sentinel, 6) == 0);
    }
    assert(!td_ble_addr_parse(NULL, val));
    assert(!td_ble_addr_parse("aa:bb:cc:dd:ee:ff", NULL));

    /* Equality normalizes PUBLIC/PUBLIC_ID and RANDOM/RANDOM_ID, rejects invalid types. */
    td_ble_addr_t a_id = make_addr(2, 0xAA, 0xBB, 0xCC, 0x01, 0x23, 0xEF);
    td_ble_addr_t a_rnd = make_addr(1, 0xAA, 0xBB, 0xCC, 0x01, 0x23, 0xEF);
    td_ble_addr_t a_rnd_id = make_addr(3, 0xAA, 0xBB, 0xCC, 0x01, 0x23, 0xEF);
    td_ble_addr_t a_bad = make_addr(4, 0xAA, 0xBB, 0xCC, 0x01, 0x23, 0xEF);
    assert(td_ble_addr_equal(&a, &a_id));
    assert(td_ble_addr_equal(&a_rnd, &a_rnd_id));
    assert(!td_ble_addr_equal(&a, &a_rnd));
    assert(!td_ble_addr_equal(&a_bad, &a_bad));
    assert(!td_ble_addr_equal(&a, NULL) && !td_ble_addr_equal(NULL, &a));

    puts("PASS ble peers addr: normalize, format/parse round trips, case insensitivity, bad input rejection");
}

static void test_clean_name(void)
{
    char out[TD_BLE_PEER_NAME_MAX];

    td_ble_peer_clean_name("  HHKB Hybrid  ", 15, out);
    assert(!strcmp(out, "HHKB Hybrid"));

    /* Strips CR/LF, replaces tabs/DEL/non-ASCII with '?', stops at embedded NUL. */
    const char raw[] = "\r\n  Key\tboard\r\n\x7F\xC3\xA9  \0hidden";
    td_ble_peer_clean_name(raw, sizeof(raw) - 1U, out);
    assert(!strcmp(out, "Key?board???"));
    assert(!strchr(out, '\r') && !strchr(out, '\n'));

    /* Exact 23-char truncation + NUL, trimming trailing space left by truncation. */
    const char *overlong = "0123456789012345678901 999";
    td_ble_peer_clean_name(overlong, strlen(overlong), out);
    assert(strlen(out) == 22U && !strcmp(out, "0123456789012345678901"));

    const char *exact23 = "ABCDEFGHIJKLMNOPQRSTUVWXY";
    td_ble_peer_clean_name(exact23, strlen(exact23), out);
    assert(strlen(out) == TD_BLE_PEER_NAME_MAX - 1U && !strcmp(out, "ABCDEFGHIJKLMNOPQRSTUVW"));

    /* All spaces / control chars / NULL -> empty string. */
    td_ble_peer_clean_name("   \r\n   ", 8, out);
    assert(out[0] == '\0');
    td_ble_peer_clean_name(NULL, 10, out);
    assert(out[0] == '\0');

    /* In-place cleaning is safe. */
    strcpy(out, "  InPlace\r\nName  ");
    td_ble_peer_clean_name(out, strlen(out), out);
    assert(!strcmp(out, "InPlaceName"));

    puts("PASS ble peers name: CR/LF stripped, non-ASCII sanitized, trimmed, 23-char cap, in-place safe");
}

static void test_peer_table(void)
{
    td_ble_peer_table_t t;
    td_ble_peers_init(&t);
    assert(!t.receiver_on && t.count == 0);

    /* Fill to TD_BLE_HID_PEERS_MAX (6) using raw NimBLE types 0..3. */
    for (uint8_t i = 0; i < TD_BLE_HID_PEERS_MAX; i++) {
        td_ble_peer_t p = {
            .addr = make_addr((uint8_t)(i % 4U), 0x10, 0x20, 0x30, 0x40, 0x50, i),
            .kind = (uint8_t)(i % 4U),
            .authenticated = (i & 1U) != 0U,
        };
        snprintf(p.name, sizeof(p.name), "  Peer %u\r\n ", i);
        assert(td_ble_peers_upsert(&t, &p));
        assert(t.count == i + 1U);
        assert(t.peers[i].addr.type == (i % 2U));
    }
    assert(!strcmp(t.peers[0].name, "Peer 0"));
    assert(!strcmp(t.peers[5].name, "Peer 5"));

    /* 7th distinct peer is refused. */
    td_ble_peer_t extra = {
        .addr = make_addr(TD_BLE_ADDR_PUBLIC, 0x10, 0x20, 0x30, 0x40, 0x50, 0x99),
        .kind = TD_BLE_PEER_KBD,
        .authenticated = true,
        .name = "Seventh",
    };
    assert(!td_ble_peers_upsert(&t, &extra));
    assert(t.count == TD_BLE_HID_PEERS_MAX);

    /* Lookup across PUBLIC <-> PUBLIC_ID (0 <-> 2) and RANDOM <-> RANDOM_ID (1 <-> 3). */
    td_ble_addr_t look0_id = make_addr(2, 0x10, 0x20, 0x30, 0x40, 0x50, 0);
    td_ble_addr_t look1_id = make_addr(3, 0x10, 0x20, 0x30, 0x40, 0x50, 1);
    td_ble_addr_t look2_pub = make_addr(0, 0x10, 0x20, 0x30, 0x40, 0x50, 2);
    td_ble_addr_t look3_rnd = make_addr(1, 0x10, 0x20, 0x30, 0x40, 0x50, 3);
    assert(td_ble_peers_find(&t, &look0_id) == 0);
    assert(td_ble_peers_find(&t, &look1_id) == 1);
    assert(td_ble_peers_find(&t, &look2_pub) == 2);
    assert(td_ble_peers_find(&t, &look3_rnd) == 3);

    /* Update existing peer in place via its ID-type alias even when table is full. */
    td_ble_peer_t upd = {
        .addr = look1_id,
        .kind = TD_BLE_PEER_COMBO,
        .authenticated = false,
        .name = "Updated Peer 1",
    };
    assert(td_ble_peers_upsert(&t, &upd));
    assert(t.count == TD_BLE_HID_PEERS_MAX);
    assert(t.peers[1].addr.type == TD_BLE_ADDR_RANDOM);
    assert(t.peers[1].kind == TD_BLE_PEER_COMBO);
    assert(!t.peers[1].authenticated);
    assert(!strcmp(t.peers[1].name, "Updated Peer 1"));

    /* Invalid addr type or kind rejected. */
    td_ble_peer_t bad_type = upd;
    bad_type.addr.type = 4;
    assert(!td_ble_peers_upsert(&t, &bad_type));
    td_ble_peer_t bad_kind = upd;
    bad_kind.kind = 9;
    assert(!td_ble_peers_upsert(&t, &bad_kind));

    /* Remove middle element preserves order and clears vacated slot. */
    assert(td_ble_peers_remove(&t, &look2_pub));
    assert(t.count == 5U);
    assert(!td_ble_peers_remove(&t, &look2_pub));
    assert(t.peers[0].addr.val[0] == 0);
    assert(t.peers[1].addr.val[0] == 1);
    assert(t.peers[2].addr.val[0] == 3);
    assert(t.peers[3].addr.val[0] == 4);
    assert(t.peers[4].addr.val[0] == 5);
    assert(t.peers[5].name[0] == '\0' && t.peers[5].addr.val[0] == 0);

    /* Now extra fits. */
    assert(td_ble_peers_upsert(&t, &extra) && t.count == TD_BLE_HID_PEERS_MAX);

    puts("PASS ble peers table: capacity 6, ID-type aliasing, in-place update, order-preserving remove");
}

static void test_codec(void)
{
    uint8_t buf[TD_BLE_PEERS_BLOB_MAX];
    td_ble_peer_table_t in, out;

    /* Empty table with receiver_on = false and true. */
    for (int rec = 0; rec <= 1; rec++) {
        td_ble_peers_init(&in);
        in.receiver_on = (rec != 0);
        size_t len = td_ble_peers_encode(&in, buf, sizeof(buf));
        assert(len == 12U);
        assert(td_ble_peers_encode(&in, buf, len - 1U) == 0);

        /* Pre-fill out with junk to verify clean decode. */
        memset(&out, 0xA5, sizeof(out));
        assert(td_ble_peers_decode(buf, len, &out));
        assert(out.receiver_on == in.receiver_on && out.count == 0);
    }

    /* Full 6-peer round trip with max-length names. */
    td_ble_peers_init(&in);
    in.receiver_on = true;
    for (uint8_t i = 0; i < TD_BLE_HID_PEERS_MAX; i++) {
        td_ble_peer_t p = {
            .addr = make_addr((uint8_t)(i & 1U), 0xDE, 0xAD, 0xBE, 0xEF, (uint8_t)(0xA0 + i), i),
            .kind = (uint8_t)(i % 4U),
            .authenticated = (i % 2U) == 0U,
        };
        snprintf(p.name, sizeof(p.name), "HID-Device-%u-0123456789", i);
        assert(td_ble_peers_upsert(&in, &p));
    }
    size_t full_len = td_ble_peers_encode(&in, buf, sizeof(buf));
    assert(full_len == 204U && full_len <= TD_BLE_PEERS_BLOB_MAX);
    assert(td_ble_peers_encode(&in, buf, full_len - 1U) == 0);

    assert(td_ble_peers_decode(buf, full_len, &out));
    assert(out.receiver_on == in.receiver_on && out.count == in.count);
    for (uint8_t i = 0; i < TD_BLE_HID_PEERS_MAX; i++) {
        assert(td_ble_addr_equal(&out.peers[i].addr, &in.peers[i].addr));
        assert(out.peers[i].kind == in.peers[i].kind);
        assert(out.peers[i].authenticated == in.peers[i].authenticated);
        assert(!strcmp(out.peers[i].name, in.peers[i].name));
    }

    /* Flipping any bit in any byte position must fail CRC and zero *out. */
    for (size_t pos = 0; pos < full_len; pos++) {
        uint8_t corrupted[TD_BLE_PEERS_BLOB_MAX];
        memcpy(corrupted, buf, full_len);
        corrupted[pos] ^= 0x01U;
        out.receiver_on = true;
        out.count = 3;
        assert(!td_ble_peers_decode(corrupted, full_len, &out));
        assert(!out.receiver_on && out.count == 0);
    }

    /* Structural faults even with valid recomputed CRC. */
    uint8_t bad[TD_BLE_PEERS_BLOB_MAX];

    /* Bad magic. */
    memcpy(bad, buf, full_len);
    bad[0] = 'X';
    patch_crc(bad, full_len);
    assert(!td_ble_peers_decode(bad, full_len, &out) && !out.receiver_on && out.count == 0);

    /* Bad version. */
    memcpy(bad, buf, full_len);
    bad[4] = 2U;
    patch_crc(bad, full_len);
    assert(!td_ble_peers_decode(bad, full_len, &out));

    /* Bad header flags / reserved byte. */
    memcpy(bad, buf, full_len);
    bad[5] = 0x02U;
    patch_crc(bad, full_len);
    assert(!td_ble_peers_decode(bad, full_len, &out));

    memcpy(bad, buf, full_len);
    bad[7] = 0x01U;
    patch_crc(bad, full_len);
    assert(!td_ble_peers_decode(bad, full_len, &out));

    /* Count > TD_BLE_HID_PEERS_MAX. */
    memcpy(bad, buf, full_len);
    bad[6] = TD_BLE_HID_PEERS_MAX + 1U;
    patch_crc(bad, full_len);
    assert(!td_ble_peers_decode(bad, full_len, &out));

    /* Truncated and overlong buffers. */
    assert(!td_ble_peers_decode(buf, full_len - 1U, &out));
    assert(!td_ble_peers_decode(buf, 0U, &out));
    assert(!td_ble_peers_decode(buf, 11U, &out));
    uint8_t extra_tail[TD_BLE_PEERS_BLOB_MAX] = {0};
    memcpy(extra_tail, buf, full_len);
    assert(!td_ble_peers_decode(extra_tail, full_len + 1U, &out));

    /* Bad peer address type (only 0 or 1 allowed on wire). */
    memcpy(bad, buf, full_len);
    bad[8] = 2U;
    patch_crc(bad, full_len);
    assert(!td_ble_peers_decode(bad, full_len, &out));

    /* Bad peer kind. */
    memcpy(bad, buf, full_len);
    bad[8 + 7] = 5U;
    patch_crc(bad, full_len);
    assert(!td_ble_peers_decode(bad, full_len, &out));

    /* Bad peer flags. */
    memcpy(bad, buf, full_len);
    bad[8 + 8] = 0x02U;
    patch_crc(bad, full_len);
    assert(!td_ble_peers_decode(bad, full_len, &out));

    /* Bad peer name (non-ASCII / non-zero padding after NUL). */
    memcpy(bad, buf, full_len);
    bad[8 + 9] = '\n';
    patch_crc(bad, full_len);
    assert(!td_ble_peers_decode(bad, full_len, &out));

    memcpy(bad, buf, full_len);
    bad[8 + 9] = '\0';
    bad[8 + 10] = 'x';
    patch_crc(bad, full_len);
    assert(!td_ble_peers_decode(bad, full_len, &out));

    /* Duplicate peer in wire blob. */
    memcpy(bad, buf, full_len);
    memcpy(bad + 8 + 32, bad + 8, 32);
    patch_crc(bad, full_len);
    assert(!td_ble_peers_decode(bad, full_len, &out));

    puts("PASS ble peers codec: empty/full round trips (max 204 B), every-byte bitflip, structural faults");
}

static void test_eviction_policy(void)
{
    td_ble_peer_table_t hid;
    td_ble_peers_init(&hid);

    td_ble_addr_t hid0 = make_addr(TD_BLE_ADDR_PUBLIC, 0xAA, 0, 0, 0, 0, 1);
    td_ble_addr_t hid1 = make_addr(TD_BLE_ADDR_RANDOM, 0xAA, 0, 0, 0, 0, 2);
    td_ble_addr_t phone1 = make_addr(TD_BLE_ADDR_RANDOM, 0xBB, 0, 0, 0, 0, 1);
    td_ble_addr_t phone2 = make_addr(TD_BLE_ADDR_PUBLIC, 0xBB, 0, 0, 0, 0, 2);

    td_ble_peer_t p0 = {.addr = hid0, .kind = TD_BLE_PEER_KBD, .authenticated = true, .name = "Kbd"};
    td_ble_peer_t p1 = {.addr = hid1, .kind = TD_BLE_PEER_MOUSE, .authenticated = false, .name = "Mouse"};
    assert(td_ble_peers_upsert(&hid, &p0));
    assert(td_ble_peers_upsert(&hid, &p1));

    /* Also test with NimBLE ID-type variants (2/3) in the NimBLE bond list. */
    td_ble_addr_t hid0_id = make_addr(2, 0xAA, 0, 0, 0, 0, 1);
    td_ble_addr_t hid1_id = make_addr(3, 0xAA, 0, 0, 0, 0, 2);
    td_ble_addr_t mixed[4] = {hid0_id, phone1, hid1_id, phone2};

    /* Rule 1: incoming HID NEVER evicts any bond (neither phone nor HID). */
    size_t idx = 99;
    assert(!td_ble_peers_pick_evict(&hid, mixed, 4, true, &idx) && idx == 99);
    td_ble_addr_t phones_only[2] = {phone1, phone2};
    assert(!td_ble_peers_pick_evict(&hid, phones_only, 2, true, &idx) && idx == 99);

    /* Rule 2: incoming phone picks oldest non-HID (PHONE1 at index 1), skips HID0/HID1. */
    assert(td_ble_peers_pick_evict(&hid, mixed, 4, false, &idx));
    assert(idx == 1U);

    /* When phone is at index 0, picks index 0. */
    td_ble_addr_t phone_first[3] = {phone2, hid0, phone1};
    assert(td_ble_peers_pick_evict(&hid, phone_first, 3, false, &idx) && idx == 0U);

    /* When all bonds are HID peers, returns false defensively. */
    td_ble_addr_t hids_only[2] = {hid0_id, hid1_id};
    idx = 77;
    assert(!td_ble_peers_pick_evict(&hid, hids_only, 2, false, &idx) && idx == 77);

    /* Empty bond list / NULL args return false. */
    assert(!td_ble_peers_pick_evict(&hid, mixed, 0, false, &idx));
    assert(!td_ble_peers_pick_evict(NULL, mixed, 4, false, &idx));
    assert(!td_ble_peers_pick_evict(&hid, NULL, 4, false, &idx));
    assert(!td_ble_peers_pick_evict(&hid, mixed, 4, false, NULL));

    puts("PASS ble peers evict: HID never evicts, phone picks oldest non-HID and spares HID peers");
}

static void test_scan_list(void)
{
    td_ble_scan_list_t list;
    td_ble_scan_init(&list);
    assert(list.count == 0);

    /* ADV with HIDS + no name, followed by SCAN_RSP with name + no HIDS (and ID-type alias). */
    td_ble_addr_t kbd_adv = make_addr(TD_BLE_ADDR_RANDOM, 0xCC, 0x11, 0x22, 0x33, 0x44, 0x55);
    td_ble_addr_t kbd_rsp = make_addr(3, 0xCC, 0x11, 0x22, 0x33, 0x44, 0x55);
    td_ble_scan_merge(&list, &kbd_adv, -62, TD_BLE_PEER_KBD, true, NULL, 0);
    assert(list.count == 1U);
    assert(list.devs[0].is_hid && list.devs[0].kind == TD_BLE_PEER_KBD && list.devs[0].name[0] == '\0');

    td_ble_scan_merge(&list, &kbd_rsp, -58, TD_BLE_PEER_UNKNOWN, false, "  Keychron\r\nK3 ", 15);
    assert(list.count == 1U);
    assert(list.devs[0].addr.type == TD_BLE_ADDR_RANDOM);
    assert(list.devs[0].is_hid);
    assert(list.devs[0].kind == TD_BLE_PEER_KBD);
    assert(list.devs[0].rssi == -58);
    assert(!strcmp(list.devs[0].name, "KeychronK3"));

    /* Adding MOUSE hint upgrades KBD to COMBO; short name does not clobber longer name. */
    td_ble_scan_merge(&list, &kbd_adv, -55, TD_BLE_PEER_MOUSE, true, "Key", 3);
    assert(list.count == 1U);
    assert(list.devs[0].kind == TD_BLE_PEER_COMBO);
    assert(!strcmp(list.devs[0].name, "KeychronK3"));

    /* Lookup by full addr and by 6-byte val recovers cached address type. */
    int f1 = td_ble_scan_find(&list, &kbd_rsp);
    int f2 = td_ble_scan_find_val(&list, kbd_adv.val);
    assert(f1 == 0 && f2 == 0 && list.devs[f2].addr.type == TD_BLE_ADDR_RANDOM);

    /* Fill capacity (16) with non-HID entries of varying RSSI. */
    td_ble_scan_init(&list);
    for (uint8_t i = 0; i < TD_BLE_SCAN_MAX; i++) {
        td_ble_addr_t a = make_addr(TD_BLE_ADDR_PUBLIC, 0x01, 0, 0, 0, 0, i);
        int8_t rssi = (int8_t)(-90 + (int)i * 2);  /* i=0 is weakest (-90), i=15 is strongest (-60) */
        td_ble_scan_merge(&list, &a, rssi, TD_BLE_PEER_UNKNOWN, false, "Other", 5);
    }
    assert(list.count == TD_BLE_SCAN_MAX);
    assert(list.devs[0].rssi == -60 && list.devs[TD_BLE_SCAN_MAX - 1U].rssi == -90);

    /* Weak HID entry (-95) still evicts weakest non-HID (-90) and sorts ahead of non-HID. */
    td_ble_addr_t weak_hid = make_addr(TD_BLE_ADDR_RANDOM, 0x02, 0, 0, 0, 0, 0xAA);
    td_ble_scan_merge(&list, &weak_hid, -95, TD_BLE_PEER_MOUSE, true, "BT Mouse", 8);
    assert(list.count == TD_BLE_SCAN_MAX);
    assert(td_ble_scan_find(&list, &weak_hid) == 0);
    td_ble_addr_t evicted_non_hid = make_addr(TD_BLE_ADDR_PUBLIC, 0x01, 0, 0, 0, 0, 0);
    assert(td_ble_scan_find(&list, &evicted_non_hid) == -1);

    /* Even stronger non-HID (-40) replaces weakest non-HID (-88), never the HID entry (-95). */
    td_ble_addr_t loud_other = make_addr(TD_BLE_ADDR_PUBLIC, 0x03, 0, 0, 0, 0, 0xBB);
    td_ble_scan_merge(&list, &loud_other, -40, TD_BLE_PEER_UNKNOWN, false, "Phone", 5);
    assert(list.count == TD_BLE_SCAN_MAX);
    assert(td_ble_scan_find(&list, &weak_hid) == 0);
    assert(td_ble_scan_find(&list, &loud_other) == 1);
    td_ble_addr_t evicted2 = make_addr(TD_BLE_ADDR_PUBLIC, 0x01, 0, 0, 0, 0, 1);
    assert(td_ble_scan_find(&list, &evicted2) == -1);

    /* Weaker non-HID (-99) does not evict anything. */
    td_ble_addr_t quiet_other = make_addr(TD_BLE_ADDR_PUBLIC, 0x04, 0, 0, 0, 0, 0xCC);
    td_ble_scan_merge(&list, &quiet_other, -99, TD_BLE_PEER_UNKNOWN, false, "Far", 3);
    assert(td_ble_scan_find(&list, &quiet_other) == -1);

    /* Fill all 16 slots with HID entries; non-HID cannot evict any HID, stronger HID evicts weakest HID. */
    td_ble_scan_init(&list);
    for (uint8_t i = 0; i < TD_BLE_SCAN_MAX; i++) {
        td_ble_addr_t a = make_addr(TD_BLE_ADDR_RANDOM, 0x05, 0, 0, 0, 0, i);
        td_ble_scan_merge(&list, &a, (int8_t)(-80 + (int)i), TD_BLE_PEER_KBD, true, "Kbd", 3);
    }
    td_ble_scan_merge(&list, &loud_other, -20, TD_BLE_PEER_UNKNOWN, false, "Phone", 5);
    assert(td_ble_scan_find(&list, &loud_other) == -1);

    td_ble_addr_t close_hid = make_addr(TD_BLE_ADDR_PUBLIC, 0x06, 0, 0, 0, 0, 0xDD);
    td_ble_scan_merge(&list, &close_hid, -30, TD_BLE_PEER_KBD, true, "NearKbd", 7);
    assert(td_ble_scan_find(&list, &close_hid) == 0);
    td_ble_addr_t weakest_hid = make_addr(TD_BLE_ADDR_RANDOM, 0x05, 0, 0, 0, 0, 0);
    assert(td_ble_scan_find(&list, &weakest_hid) == -1);

    puts("PASS ble peers scan: ADV+SCAN_RSP merge, kind upgrade, HID-first eviction at cap 16, val lookup");
}

int main(void)
{
    test_addresses();
    test_clean_name();
    test_peer_table();
    test_codec();
    test_eviction_policy();
    test_scan_list();
    return 0;
}
