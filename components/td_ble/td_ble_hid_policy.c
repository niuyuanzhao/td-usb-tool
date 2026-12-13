/* Pure-C policy implementation for BLE HID central receiver and phone link security.
 * See td_ble_hid_policy.h for contracts and standard references. */
#include "td_ble_hid_policy.h"

#include <string.h>

#define TD_BLE_MIN_KEY_SIZE 16U

/* Table of valid receiver mode transitions [cur][req].
 * - OFF is permitted from any mode.
 * - ON is permitted from any mode and is the only non-OFF transition out of PAUSED.
 * - DRY is permitted from OFF, ON, or DRY (refused from PAUSED).
 * - PAUSED is permitted from ON, DRY, or PAUSED (OFF stays OFF). */
static const bool k_rx_trans[4][4] = {
    /* cur \ req             OFF    ON     DRY    PAUSED */
    [TD_BLE_HID_RX_OFF]    = {true,  true,  true,  false},
    [TD_BLE_HID_RX_ON]     = {true,  true,  true,  true },
    [TD_BLE_HID_RX_DRY]    = {true,  true,  true,  true },
    [TD_BLE_HID_RX_PAUSED] = {true,  true,  false, true },
};

static const char *const k_rx_mode_names[4] = {
    [TD_BLE_HID_RX_OFF]    = "off",
    [TD_BLE_HID_RX_ON]     = "on",
    [TD_BLE_HID_RX_DRY]    = "dry",
    [TD_BLE_HID_RX_PAUSED] = "paused",
};

/* Scan profiles indexed by td_ble_scan_op_t. */
static const td_ble_scan_cfg_t k_scan_cfgs[3] = {
    [TD_BLE_SCAN_OP_NONE] = {
        .active = false,
        .filter_duplicates = false,
        .interval_ms = 0,
        .window_ms = 0,
        .duration_ms = 0,
    },
    [TD_BLE_SCAN_OP_USER] = {
        .active = true,
        .filter_duplicates = false,
        .interval_ms = 50,
        .window_ms = 30,
        .duration_ms = 10000,
    },
    [TD_BLE_SCAN_OP_RECONNECT] = {
        .active = false,
        .filter_duplicates = false,
        .interval_ms = 480,
        .window_ms = 30,
        .duration_ms = 0,
    },
};

static bool valid_rx_mode(td_ble_hid_rx_mode_t m)
{
    return (unsigned)m < 4U;
}

bool td_ble_hid_policy_rx_transition(td_ble_hid_rx_mode_t cur, td_ble_hid_rx_mode_t req,
                                     td_ble_hid_rx_mode_t *out)
{
    if (!valid_rx_mode(cur) || !valid_rx_mode(req)) {
        return false;
    }
    if (!k_rx_trans[cur][req]) {
        return false;
    }
    if (out) {
        *out = req;
    }
    return true;
}

const char *td_ble_hid_rx_mode_name(td_ble_hid_rx_mode_t mode)
{
    return valid_rx_mode(mode) ? k_rx_mode_names[mode] : "?";
}

td_ble_sec_action_t td_ble_hid_policy_check_phone(const td_ble_sec_check_t *in)
{
    if (!in) {
        return TD_BLE_SEC_TERMINATE;
    }
    if (in->encrypted && in->key_size >= TD_BLE_MIN_KEY_SIZE && in->sc && in->authenticated) {
        return TD_BLE_SEC_ACCEPT;
    }
    return in->known_bond ? TD_BLE_SEC_DELETE_BOND_AND_TERMINATE : TD_BLE_SEC_TERMINATE;
}

td_ble_sec_action_t td_ble_hid_policy_central_gate(const td_ble_sec_check_t *in)
{
    if (!in) {
        return TD_BLE_SEC_TERMINATE;
    }
    if (in->pairing_requested || in->known_bond) {
        return TD_BLE_SEC_ACCEPT;
    }
    return TD_BLE_SEC_TERMINATE;
}

td_ble_sec_action_t td_ble_hid_policy_check_central(const td_ble_sec_check_t *in)
{
    if (!in) {
        return TD_BLE_SEC_TERMINATE;
    }
    if (!in->pairing_requested && !in->known_bond) {
        return TD_BLE_SEC_TERMINATE;
    }
    if (in->encrypted && in->key_size >= TD_BLE_MIN_KEY_SIZE && in->sc) {
        return TD_BLE_SEC_ACCEPT;
    }
    return TD_BLE_SEC_DELETE_BOND_AND_TERMINATE;
}

int td_ble_hid_policy_pick_reconnect(const td_ble_peer_table_t *peers,
                                     const bool *online,
                                     const bool *has_bond,
                                     td_ble_hid_rx_mode_t mode,
                                     size_t free_slots,
                                     size_t start_idx)
{
    if (!peers || !online || !has_bond || free_slots == 0U) {
        return -1;
    }
    if (mode != TD_BLE_HID_RX_ON && mode != TD_BLE_HID_RX_DRY) {
        return -1;
    }
    size_t count = peers->count <= TD_BLE_HID_PEERS_MAX ? peers->count : TD_BLE_HID_PEERS_MAX;
    if (count == 0U) {
        return -1;
    }
    size_t base = start_idx % count;
    for (size_t step = 0; step < count; step++) {
        size_t idx = (base + step) % count;
        if (!online[idx] && has_bond[idx]) {
            return (int)idx;
        }
    }
    return -1;
}

bool td_ble_hid_policy_scan_cfg(bool user_connect_pending,
                                bool user_scan_active,
                                bool need_auto_reconnect,
                                td_ble_scan_op_t *op_out,
                                td_ble_scan_cfg_t *cfg_out)
{
    td_ble_scan_op_t op = TD_BLE_SCAN_OP_NONE;
    if (!user_connect_pending) {
        if (user_scan_active) {
            op = TD_BLE_SCAN_OP_USER;
        } else if (need_auto_reconnect) {
            op = TD_BLE_SCAN_OP_RECONNECT;
        }
    }
    if (op_out) {
        *op_out = op;
    }
    if (cfg_out) {
        *cfg_out = k_scan_cfgs[op];
    }
    return op != TD_BLE_SCAN_OP_NONE;
}

bool td_ble_hid_rpa_is_candidate(const uint8_t val[6])
{
    /* Core Spec Vol 6 Part B §1.3.2.2: the two most significant bits of an RPA are 0b01. */
    return val != NULL && (val[5] & 0xC0U) == 0x40U;
}

bool td_ble_hid_rpa_matches_irk(const uint8_t val[6], const uint8_t irk[16],
                                       td_ble_aes128_fn aes, void *ctx)
{
    if (!td_ble_hid_rpa_is_candidate(val) || !irk || !aes) {
        return false;
    }
    uint8_t nonzero = 0U;
    uint8_t key_be[16];
    for (size_t i = 0; i < 16U; i++) {
        nonzero |= irk[i];
        /* NimBLE stores IRKs in Bluetooth little-endian order; AES-128 e(k, m) takes big-endian. */
        key_be[15U - i] = irk[i];
    }
    if (nonzero == 0U) {
        return false;
    }
    /* Core Spec Vol 3 Part H §2.2.2: ah(k, r) = e(k, 0^104 || r) mod 2^24, with prand = val[5..3]. */
    uint8_t plain_be[16] = {0};
    plain_be[13] = val[5];
    plain_be[14] = val[4];
    plain_be[15] = val[3];
    uint8_t out_be[16] = {0};
    if (aes(ctx, key_be, plain_be, out_be) != 0) {
        return false;
    }
    /* hash is val[2..0] (MSB at val[2]); low 24 bits of big-endian ciphertext are out_be[13..15]. */
    return out_be[13] == val[2] && out_be[14] == val[1] && out_be[15] == val[0];
}
