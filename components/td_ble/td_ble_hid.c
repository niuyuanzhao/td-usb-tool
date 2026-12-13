/* Bluetooth LE HID central receiver implementation (HOGP 1.0 / HIDS 1.0 / HID 1.11).
 *
 * Standard references:
 *   - Bluetooth Core Spec v5.3 Vol 3, Part C (GAP scanning, connecting, privacy)
 *   - Bluetooth Core Spec v5.3 Vol 3, Part H (SMP LE Secure Connections, DisplayOnly IO caps)
 *   - Bluetooth HID Service (HIDS) 1.0 (§3.1 Service 0x1812, §3.3 Characteristics, §3.3.3.1 0x2908)
 *   - Bluetooth HID over GATT Profile (HOGP) 1.0 (§4.10 Report payload omits leading Report ID byte)
 *   - USB HID 1.11 (§5.8, §6.2.2, Appendix B.1/B.2 Boot Keyboard / Mouse)
 *
 * Threading model:
 *   - All NimBLE GAP/GATT/Store calls execute on the NimBLE host task (core 1).
 *   - Public td_ble_hid_* functions enqueue work onto nimble_port_get_dflt_eventq() via
 *     a FreeRTOS queue + coalesced ble_npl_event (so callers never block NimBLE and never
 *     touch GAP APIs from the command task).
 *   - Shared snapshot state is protected by s_mux (short critical sections only).
 */
#include "td_ble_hid.h"

#include <stdio.h>
#include <string.h>

#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "host/ble_hs.h"
#include "host/ble_sm.h"
#include "host/ble_store.h"
#include "host/ble_uuid.h"
#include "nimble/nimble_npl.h"
#include "nimble/nimble_port.h"
#include "nvs.h"

/* HIDS 1.0 & GATT assigned 16-bit UUIDs. */
#define UUID_SVC_HID              0x1812U
#define UUID_CHR_HID_INFO         0x2A4AU
#define UUID_CHR_REPORT_MAP       0x2A4BU
#define UUID_CHR_HID_CTRL_PT      0x2A4CU
#define UUID_CHR_REPORT           0x2A4DU
#define UUID_CHR_PROTOCOL_MODE    0x2A4EU
#define UUID_CHR_BOOT_KBD_IN      0x2A22U
#define UUID_CHR_BOOT_KBD_OUT     0x2A32U
#define UUID_CHR_BOOT_MOUSE_IN    0x2A33U
#define UUID_DSC_CCCD             0x2902U
#define UUID_DSC_REPORT_REF       0x2908U

/* HIDS 1.0 §3.3.3.1 Report Reference types. */
#define HID_REPORT_TYPE_INPUT     1U
#define HID_REPORT_TYPE_OUTPUT    2U
#define HID_REPORT_TYPE_FEATURE   3U

/* HIDS 1.0 §3.3.2 Protocol Mode values. */
#define HID_PROTO_BOOT            0U
#define HID_PROTO_REPORT          1U

/* GAP Appearance assigned numbers for HID devices (Bluetooth Assigned Numbers §2.6.3). */
#define APPEARANCE_HID_GENERIC    0x03C0U
#define APPEARANCE_HID_KEYBOARD   0x03C1U
#define APPEARANCE_HID_MOUSE      0x03C2U

#define SLOT_SVCS_MAX             2U
#define SLOT_CHRS_MAX             24U
#define SLOT_REPORTS_MAX          12U
#define SLOT_OUT_MAX              4U
#define CMD_QUEUE_DEPTH           8U
#define CONNECT_TIMEOUT_MS        10000
#define RECONNECT_TIMEOUT_MS      5000
#define NVS_NAMESPACE             "tdongle"
#define NVS_PEERS_KEY             "bt_peers"

/* Per-slot GATT discovery state machine (host task only). */
typedef enum {
    DISC_IDLE = 0,
    DISC_MTU,
    DISC_SVC,
    DISC_CHRS,
    DISC_DSCS,
    DISC_READ_REFS,
    DISC_READ_MAP,
    DISC_SET_PROTO,
    DISC_SUBSCRIBE,
    DISC_READY,
    DISC_FAILED,
} disc_stage_t;

typedef struct {
    uint16_t def_handle;
    uint16_t val_handle;
    uint16_t end_handle;
    uint8_t props;
    uint8_t svc_idx;
    uint16_t uuid16;
} hid_chr_t;

typedef struct {
    uint16_t val_handle;
    uint16_t cccd_handle;
    uint16_t ref_handle;
    uint8_t props;
    uint8_t svc_idx;
    uint8_t report_id;
    uint8_t report_type;
    bool is_boot;
    bool boot_is_kbd;
    bool has_ref;
    bool subscribed;
} hid_report_ref_t;

/* Per-connection slot owned by the NimBLE host task. */
typedef struct {
    bool in_use;
    bool ready;
    bool encrypted;
    bool authenticated;
    bool pairing_requested;
    bool known_bond;
    bool boot_mode;
    bool sec_enforced;
    uint16_t conn_handle;
    td_ble_addr_t addr;         /* canonical identity address (PUBLIC or RANDOM) */
    uint8_t kind;               /* td_ble_peer_kind_t */
    char name[TD_BLE_PEER_NAME_MAX];
    disc_stage_t stage;
    uint16_t svc_starts[SLOT_SVCS_MAX];
    uint16_t svc_ends[SLOT_SVCS_MAX];
    uint8_t svc_count;
    uint8_t svc_idx;
    uint8_t svc_chr_base;       /* index in chrs[] where the current HIDS service's characteristics start */
    uint16_t proto_handles[SLOT_SVCS_MAX];
    uint8_t proto_props[SLOT_SVCS_MAX];
    uint16_t ctrl_pt_handle;
    uint8_t ctrl_pt_props;
    uint16_t ctrl_pt_handles[SLOT_SVCS_MAX];
    uint8_t ctrl_pt_props_per_svc[SLOT_SVCS_MAX];
    uint16_t boot_kbd_in_val;
    uint16_t boot_kbd_in_cccd;
    uint16_t boot_kbd_out_val;
    uint8_t boot_kbd_out_props;
    uint16_t boot_mouse_in_val;
    uint16_t boot_mouse_in_cccd;
    uint16_t report_map_handles[SLOT_SVCS_MAX];
    uint8_t map_svc_idx;        /* HIDS service index whose Report Map is being read / was chosen */
    hid_chr_t chrs[SLOT_CHRS_MAX];
    uint8_t chr_count;
    hid_report_ref_t reports[SLOT_REPORTS_MAX];
    uint8_t report_count;
    uint8_t cur_idx;            /* cursor during DISC_DSCS / DISC_READ_REFS / DISC_SUBSCRIBE */
    uint16_t led_handle;        /* chosen Output report handle for keyboard LEDs */
    uint8_t led_props;
    td_hogp_map_t map;
    uint32_t reports_rx;
} hid_slot_t;

/* Host-task work commands queued from public APIs. */
typedef enum {
    CMD_SCAN_START = 1,
    CMD_SCAN_STOP,
    CMD_PAIR,
    CMD_PAIR_CANCEL,
    CMD_FORGET,
    CMD_SET_RECEIVER,
    CMD_SET_LEDS,
    CMD_SCHED,
    CMD_CONNECT,
    CMD_DISCONNECT,
} hid_cmd_kind_t;

typedef struct {
    hid_cmd_kind_t kind;
    td_ble_addr_t addr;
    td_ble_hid_rx_mode_t rx_mode;
    uint8_t leds;
    bool all;   /* CMD_DISCONNECT: every connected HID peer */
} hid_cmd_t;

/* Shared synchronization and queues. */
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static QueueHandle_t s_cmd_q;
static struct ble_npl_event s_work_ev;
static struct ble_npl_event s_adv_resume_ev;
static bool s_work_ev_inited;
static bool s_synced;
static uint8_t s_own_addr_type;
static bool s_persistent;

/* Sink callback (s_mux). */
static td_ble_hid_sink_fn s_sink_fn;
static void *s_sink_ctx;

/* Persistent HID peer table, scan results, and runtime status snapshot (s_mux). */
static td_ble_peer_table_t s_peers;
static td_ble_scan_list_t s_scan;
static td_ble_hid_status_t s_status;

/* Host-task-only central state. */
static hid_slot_t s_slots[TD_HOGP_SLOTS];
static td_hogp_mixer_t s_mixer;
/* Shared scratch buffer for reading a slot's HID Report Map (only one slot reads its map at a time
 * or we guard with s_map_owner_slot). */
static uint8_t s_map_buf[TD_HOGP_MAP_MAX];
static uint16_t s_map_len;
static int s_map_owner_slot = -1;

static bool s_user_scan_wanted;
static bool s_user_scan_running;
static bool s_auto_scan_running;
static bool s_connecting;
static bool s_connecting_is_pair;
static td_ble_addr_t s_connecting_addr;
static char s_connecting_name[TD_BLE_PEER_NAME_MAX];
static uint8_t s_connecting_kind;
static size_t s_reconnect_cursor;
static uint8_t s_last_leds;
static bool s_leds_valid;
static bool s_adv_resume_needed;

/* Forward declarations. */
static void schedule_central(void);
static int hid_gap_event(struct ble_gap_event *event, void *arg);
static void start_map_read_if_waiting(void);
static void send_leds_to_slot(hid_slot_t *s, uint8_t leds);

/* ---- Address & utility helpers ---- */

static td_ble_addr_t from_nimble_addr(const ble_addr_t *a)
{
    td_ble_addr_t out;
    memset(&out, 0, sizeof(out));
    if (a) {
        out.type = td_ble_addr_norm_type(a->type);
        memcpy(out.val, a->val, sizeof(out.val));
    } else {
        out.type = TD_BLE_ADDR_INVALID;
    }
    return out;
}

static ble_addr_t to_nimble_addr(const td_ble_addr_t *a)
{
    ble_addr_t out;
    memset(&out, 0, sizeof(out));
    out.type = a->type == TD_BLE_ADDR_RANDOM ? BLE_ADDR_RANDOM : BLE_ADDR_PUBLIC;
    memcpy(out.val, a->val, sizeof(out.val));
    return out;
}

static void set_reason(const char *msg)
{
    portENTER_CRITICAL(&s_mux);
    strlcpy(s_status.last_reason, msg ? msg : "", sizeof(s_status.last_reason));
    portEXIT_CRITICAL(&s_mux);
}

static bool peer_has_bond_keys(const td_ble_addr_t *addr)
{
    if (!addr || td_ble_addr_norm_type(addr->type) == TD_BLE_ADDR_INVALID) {
        return false;
    }
    struct ble_store_key_sec key;
    struct ble_store_value_sec val;
    memset(&key, 0, sizeof(key));
    key.peer_addr = to_nimble_addr(addr);
    if (ble_store_read_peer_sec(&key, &val) == 0 && val.ltk_present) {
        return true;
    }
    if (ble_store_read_our_sec(&key, &val) == 0 && val.ltk_present) {
        return true;
    }
    return false;
}

static int find_slot_by_conn(uint16_t conn_handle)
{
    for (int i = 0; i < (int)TD_HOGP_SLOTS; i++) {
        if (s_slots[i].in_use && s_slots[i].conn_handle == conn_handle) {
            return i;
        }
    }
    return -1;
}

static int find_slot_by_addr(const td_ble_addr_t *addr)
{
    for (int i = 0; i < (int)TD_HOGP_SLOTS; i++) {
        if (s_slots[i].in_use && td_ble_addr_equal(&s_slots[i].addr, addr)) {
            return i;
        }
    }
    return -1;
}

static int find_free_slot(void)
{
    for (int i = 0; i < (int)TD_HOGP_SLOTS; i++) {
        if (!s_slots[i].in_use) {
            return i;
        }
    }
    return -1;
}

static size_t count_free_slots(void)
{
    size_t n = 0;
    for (size_t i = 0; i < TD_HOGP_SLOTS; i++) {
        if (!s_slots[i].in_use) {
            n++;
        }
    }
    return n;
}

static void sync_status_snapshot(void)
{
    portENTER_CRITICAL(&s_mux);
    s_status.receiver_on_saved = s_peers.receiver_on;
    s_status.scanning = s_user_scan_running;
    s_status.auto_scanning = s_auto_scan_running;
    s_status.pairing_active = s_connecting && s_connecting_is_pair;
    s_status.pairing_addr = s_connecting_addr;
    s_status.kbd_blocked = s_mixer.kbd_blocked;
    s_status.last_leds = s_last_leds;
    uint8_t conn_cnt = 0;
    uint8_t ready_cnt = 0;
    for (size_t i = 0; i < TD_HOGP_SLOTS; i++) {
        const hid_slot_t *s = &s_slots[i];
        td_ble_hid_slot_status_t *dst = &s_status.slots[i];
        dst->connected = s->in_use;
        dst->ready = s->in_use && s->ready;
        dst->encrypted = s->in_use && s->encrypted;
        dst->authenticated = s->in_use && s->authenticated;
        dst->boot_mode = s->in_use && s->boot_mode;
        dst->kind = s->in_use ? s->kind : TD_BLE_PEER_UNKNOWN;
        dst->addr = s->addr;
        memcpy(dst->name, s->name, sizeof(dst->name));
        dst->reports_rx = s->reports_rx;
        if (dst->connected) { conn_cnt++; }
        if (dst->ready) { ready_cnt++; }
    }
    s_status.connected_count = conn_cnt;
    s_status.ready_count = ready_cnt;
    portEXIT_CRITICAL(&s_mux);
}

static void clear_hid_passkey(void)
{
    portENTER_CRITICAL(&s_mux);
    s_status.hid_passkey_active = false;
    s_status.hid_passkey = 0;
    s_status.hid_passkey_peer[0] = '\0';
    portEXIT_CRITICAL(&s_mux);
}

/* ---- NVS persistence for HID peer table ---- */

static void load_peers_nvs(void)
{
    td_ble_peer_table_t loaded;
    td_ble_peers_init(&loaded);
    if (s_persistent) {
        nvs_handle_t nvs;
        if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) == ESP_OK) {
            uint8_t blob[TD_BLE_PEERS_BLOB_MAX];
            size_t len = sizeof(blob);
            if (nvs_get_blob(nvs, NVS_PEERS_KEY, blob, &len) == ESP_OK) {
                /* Corrupt blob decodes to an empty table; never erase NVS. */
                (void)td_ble_peers_decode(blob, len, &loaded);
            }
            nvs_close(nvs);
        }
    }
    portENTER_CRITICAL(&s_mux);
    s_peers = loaded;
    s_status.rx_mode = loaded.receiver_on ? TD_BLE_HID_RX_ON : TD_BLE_HID_RX_OFF;
    s_status.receiver_on_saved = loaded.receiver_on;
    portEXIT_CRITICAL(&s_mux);
}

static void save_peers_nvs(void)
{
    if (!s_persistent) {
        return;
    }
    td_ble_peer_table_t copy;
    portENTER_CRITICAL(&s_mux);
    copy = s_peers;
    portEXIT_CRITICAL(&s_mux);

    uint8_t blob[TD_BLE_PEERS_BLOB_MAX];
    size_t len = td_ble_peers_encode(&copy, blob, sizeof(blob));
    if (len == 0U) {
        return;
    }
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs) == ESP_OK) {
        if (nvs_set_blob(nvs, NVS_PEERS_KEY, blob, len) == ESP_OK) {
            (void)nvs_commit(nvs);
        }
        nvs_close(nvs);
    }
}

/* ---- Sink delivery & release helpers (host task) ---- */

static void deliver_reports(const td_hid_report_t *reports, size_t count, bool allow_sink)
{
    if (!allow_sink || count == 0U) {
        return;
    }
    portENTER_CRITICAL(&s_mux);
    td_ble_hid_sink_fn fn = s_sink_fn;
    void *ctx = s_sink_ctx;
    portEXIT_CRITICAL(&s_mux);
    if (!fn) {
        return;
    }
    for (size_t i = 0; i < count; i++) {
        fn(&reports[i], ctx);
    }
    portENTER_CRITICAL(&s_mux);
    s_status.reports_forwarded += (uint32_t)count;
    portEXIT_CRITICAL(&s_mux);
}

static td_ble_hid_rx_mode_t current_rx_mode(void)
{
    portENTER_CRITICAL(&s_mux);
    td_ble_hid_rx_mode_t m = s_status.rx_mode;
    portEXIT_CRITICAL(&s_mux);
    return m;
}

static void release_slot_keys(unsigned slot_idx, bool emit_to_sink)
{
    td_hid_report_t out[2];
    size_t n = td_hogp_mixer_release_slot(&s_mixer, slot_idx, out, 2U);
    deliver_reports(out, n, emit_to_sink);
}

static void release_all_keys(bool emit_to_sink)
{
    td_hid_report_t out[2];
    size_t n = td_hogp_mixer_release_all(&s_mixer, out, 2U);
    deliver_reports(out, n, emit_to_sink);
}

/* ---- Deferred advertising restart after ble_gap_adv_stop() ----
 * NimBLE ble_gap.h §ble_gap_adv_stop: when running on the host task, restarting advertising
 * must happen from a separate event queue turn. */
static void adv_resume_cb(struct ble_npl_event *ev)
{
    (void)ev;
    if (!s_adv_resume_needed) {
        return;
    }
    s_adv_resume_needed = false;
    td_ble_phone_adv_resume();
    schedule_central();
}

static void request_adv_resume_async(void)
{
    s_adv_resume_needed = true;
    struct ble_npl_eventq *evq = nimble_port_get_dflt_eventq();
    if (evq && s_work_ev_inited) {
        ble_npl_eventq_put(evq, &s_adv_resume_ev);
    }
}

/* ---- Bond unpair helper (host task only) ---- */

static int unpair_peer_safe(const ble_addr_t *addr)
{
    /* ble_gap_unpair() refuses while advertising or discovery is active. The phone's advertising is held
     * (td_ble_phone_adv_hold) so its ADV_COMPLETE/DISCONNECT handlers do not restart it during the unpair. */
    td_ble_phone_adv_hold(true);
    if (ble_gap_adv_active()) {
        (void)ble_gap_adv_stop();
    }
    if (ble_gap_disc_active()) {
        (void)ble_gap_disc_cancel();
        s_user_scan_running = false;
        s_auto_scan_running = false;
    }
    int rc = ble_gap_unpair(addr);
    if (rc == BLE_HS_ENOENT) {
        /* Peer had no NimBLE bond record; still clear any residual store objects. */
        (void)ble_store_util_delete_peer(addr);
        rc = 0;
    }
    td_ble_phone_adv_hold(false);
    request_adv_resume_async();
    return rc;
}

/* ---- GATT client discovery pipeline (HOGP 1.0 / HIDS 1.0) ---- */

static bool gatt_error_is_security(const struct ble_gatt_error *error)
{
    return error != NULL &&
           (error->status == BLE_HS_ATT_ERR(BLE_ATT_ERR_INSUFFICIENT_AUTHEN) ||
            error->status == BLE_HS_ATT_ERR(BLE_ATT_ERR_INSUFFICIENT_ENC));
}

static void slot_fail_discovery(hid_slot_t *s, const char *reason)
{
    /* Leave DISC_READ_MAP before handing the Report Map buffer on, so this slot is not restarted. */
    s->stage = DISC_FAILED;
    if (s_map_owner_slot == (int)(s - s_slots)) {
        s_map_owner_slot = -1;
        start_map_read_if_waiting();
    }
    s->ready = false;
    set_reason(reason);
    sync_status_snapshot();
    (void)ble_gap_terminate(s->conn_handle, BLE_ERR_REM_USER_CONN_TERM);
}

static uint8_t kind_from_map(const td_hogp_map_t *map)
{
    bool kbd = (map->caps & TD_HOGP_CAP_KBD) != 0U;
    bool mouse = (map->caps & TD_HOGP_CAP_MOUSE) != 0U;
    if (kbd && mouse) { return TD_BLE_PEER_COMBO; }
    if (kbd) { return TD_BLE_PEER_KBD; }
    if (mouse) { return TD_BLE_PEER_MOUSE; }
    return TD_BLE_PEER_UNKNOWN;
}

static void slot_commit_peer(hid_slot_t *s)
{
    td_ble_peer_t peer;
    memset(&peer, 0, sizeof(peer));
    peer.addr = s->addr;
    peer.kind = s->kind;
    peer.authenticated = s->authenticated;
    strlcpy(peer.name, s->name, sizeof(peer.name));

    bool changed = false;
    portENTER_CRITICAL(&s_mux);
    int idx = td_ble_peers_find(&s_peers, &peer.addr);
    if (idx < 0) {
        changed = td_ble_peers_upsert(&s_peers, &peer);
    } else {
        /* Preserve previously stored name if this reconnect lacked one. */
        if (peer.name[0] == '\0' && s_peers.peers[idx].name[0] != '\0') {
            strlcpy(peer.name, s_peers.peers[idx].name, sizeof(peer.name));
            strlcpy(s->name, peer.name, sizeof(s->name));
        }
        const td_ble_peer_t *old = &s_peers.peers[idx];
        if (old->kind != peer.kind || old->authenticated != peer.authenticated ||
            strcmp(old->name, peer.name) != 0) {
            changed = td_ble_peers_upsert(&s_peers, &peer);
        }
    }
    portEXIT_CRITICAL(&s_mux);
    if (changed) {
        save_peers_nvs();
    }
}

static void slot_finish_ready(hid_slot_t *s)
{
    /* HIDS 1.0 §3.3.4: write Exit Suspend (0x01) to HID Control Point (0x2A4C) before marking ready. */
    uint16_t ctrl_h = (!s->boot_mode && s->map_svc_idx < SLOT_SVCS_MAX && s->ctrl_pt_handles[s->map_svc_idx] != 0U)
                      ? s->ctrl_pt_handles[s->map_svc_idx]
                      : s->ctrl_pt_handle;
    uint8_t ctrl_p = (!s->boot_mode && s->map_svc_idx < SLOT_SVCS_MAX && s->ctrl_pt_handles[s->map_svc_idx] != 0U)
                     ? s->ctrl_pt_props_per_svc[s->map_svc_idx]
                     : s->ctrl_pt_props;
    if (ctrl_h != 0U) {
        static const uint8_t exit_suspend = 0x01U;
        if (ctrl_p & BLE_GATT_CHR_PROP_WRITE_NO_RSP) {
            (void)ble_gattc_write_no_rsp_flat(s->conn_handle, ctrl_h, &exit_suspend, 1U);
        } else if (ctrl_p & BLE_GATT_CHR_PROP_WRITE) {
            (void)ble_gattc_write_flat(s->conn_handle, ctrl_h, &exit_suspend, 1U, NULL, NULL);
        }
    }
    s->stage = DISC_READY;
    s->ready = true;
    s->kind = kind_from_map(&s->map);
    if (s->pairing_requested || s->known_bond) {
        slot_commit_peer(s);
    }
    set_reason("ready");
    sync_status_snapshot();
    if (s_leds_valid && (s->map.caps & TD_HOGP_CAP_LED) && s->led_handle != 0U) {
        send_leds_to_slot(s, s_last_leds);
    }
    schedule_central();
}

static void slot_subscribe_next(hid_slot_t *s);

static int on_cccd_write(uint16_t conn_handle, const struct ble_gatt_error *error,
                         struct ble_gatt_attr *attr, void *arg)
{
    (void)attr;
    (void)arg;
    int idx = find_slot_by_conn(conn_handle);
    if (idx < 0) {
        return 0;
    }
    hid_slot_t *s = &s_slots[idx];
    if (s->stage != DISC_SUBSCRIBE) {
        return 0;
    }
    if (gatt_error_is_security(error)) {
        slot_fail_discovery(s, "hid gatt rejected: insufficient security");
        return 0;
    }
    if (error && error->status == 0 && s->cur_idx < s->report_count) {
        s->reports[s->cur_idx].subscribed = true;
    }
    s->cur_idx++;
    slot_subscribe_next(s);
    return 0;
}

static bool report_wants_subscribe(const hid_slot_t *s, const hid_report_ref_t *r)
{
    if (r->cccd_handle == 0U || !(r->props & BLE_GATT_CHR_PROP_NOTIFY)) {
        return false;
    }
    if (s->boot_mode) {
        if (!r->is_boot) {
            return false;
        }
        return (r->boot_is_kbd && (s->map.caps & TD_HOGP_CAP_KBD)) ||
               (!r->boot_is_kbd && (s->map.caps & TD_HOGP_CAP_MOUSE));
    }
    if (r->is_boot || r->svc_idx != s->map_svc_idx) {
        return false;
    }
    if (r->has_ref && r->report_type != HID_REPORT_TYPE_INPUT) {
        return false;
    }
    uint8_t rid = s->map.uses_report_ids ? r->report_id : 0U;
    return td_hogp_map_has_input(&s->map, rid, NULL);
}

static void slot_subscribe_next(hid_slot_t *s)
{
    while (s->cur_idx < s->report_count) {
        hid_report_ref_t *r = &s->reports[s->cur_idx];
        if (report_wants_subscribe(s, r)) {
            static const uint8_t cccd_notify[2] = {0x01U, 0x00U};
            int rc = ble_gattc_write_flat(s->conn_handle, r->cccd_handle,
                                          cccd_notify, sizeof(cccd_notify),
                                          on_cccd_write, NULL);
            if (rc != 0) {
                slot_fail_discovery(s, "hid cccd subscribe failed");
            }
            return;
        }
        s->cur_idx++;
    }
    bool any_sub = false;
    for (uint8_t i = 0; i < s->report_count; i++) {
        if (s->reports[i].subscribed) {
            any_sub = true;
            break;
        }
    }
    if (!any_sub) {
        slot_fail_discovery(s, "hid no input report subscribed");
        return;
    }
    slot_finish_ready(s);
}

static void slot_select_led_handle(hid_slot_t *s)
{
    s->led_handle = 0U;
    s->led_props = 0U;
    if (!(s->map.caps & TD_HOGP_CAP_LED)) {
        return;
    }
    if (s->boot_mode) {
        s->led_handle = s->boot_kbd_out_val;
        s->led_props = s->boot_kbd_out_props;
        return;
    }
    for (uint8_t i = 0; i < s->report_count; i++) {
        const hid_report_ref_t *r = &s->reports[i];
        if (r->is_boot || r->svc_idx != s->map_svc_idx || !r->has_ref ||
            r->report_type != HID_REPORT_TYPE_OUTPUT) {
            continue;
        }
        if (!s->map.uses_report_ids || r->report_id == s->map.led_report_id) {
            s->led_handle = r->val_handle;
            s->led_props = r->props;
            return;
        }
    }
}

static int on_proto_write(uint16_t conn_handle, const struct ble_gatt_error *error,
                          struct ble_gatt_attr *attr, void *arg)
{
    (void)error;
    (void)attr;
    (void)arg;
    int idx = find_slot_by_conn(conn_handle);
    if (idx < 0) {
        return 0;
    }
    hid_slot_t *s = &s_slots[idx];
    if (s->stage != DISC_SET_PROTO) {
        return 0;
    }
    s->stage = DISC_SUBSCRIBE;
    s->cur_idx = 0U;
    slot_subscribe_next(s);
    return 0;
}

static void slot_set_protocol_and_subscribe(hid_slot_t *s)
{
    slot_select_led_handle(s);
    s->stage = DISC_SET_PROTO;
    uint16_t proto_h = 0U;
    uint8_t proto_p = 0U;
    if (s->map_svc_idx < s->svc_count && s->proto_handles[s->map_svc_idx] != 0U) {
        proto_h = s->proto_handles[s->map_svc_idx];
        proto_p = s->proto_props[s->map_svc_idx];
    } else {
        for (uint8_t i = 0; i < s->svc_count; i++) {
            if (s->proto_handles[i] != 0U) {
                proto_h = s->proto_handles[i];
                proto_p = s->proto_props[i];
                break;
            }
        }
    }
    if (proto_h != 0U) {
        uint8_t mode = s->boot_mode ? HID_PROTO_BOOT : HID_PROTO_REPORT;
        /* HIDS 1.0 §3.3.2: Protocol Mode characteristic supports Write Without Response. */
        if (proto_p & BLE_GATT_CHR_PROP_WRITE_NO_RSP) {
            (void)ble_gattc_write_no_rsp_flat(s->conn_handle, proto_h, &mode, 1U);
            s->stage = DISC_SUBSCRIBE;
            s->cur_idx = 0U;
            slot_subscribe_next(s);
            return;
        }
        if (proto_p & BLE_GATT_CHR_PROP_WRITE) {
            int rc = ble_gattc_write_flat(s->conn_handle, proto_h, &mode, 1U,
                                          on_proto_write, NULL);
            if (rc == 0) {
                return;
            }
        }
    }
    s->stage = DISC_SUBSCRIBE;
    s->cur_idx = 0U;
    slot_subscribe_next(s);
}

static void start_map_read_for_slot(hid_slot_t *s);

static uint8_t find_boot_svc_idx(const hid_slot_t *s, uint16_t boot_val_handle)
{
    for (uint8_t i = 0; i < s->report_count; i++) {
        if (s->reports[i].is_boot && s->reports[i].val_handle == boot_val_handle) {
            return s->reports[i].svc_idx;
        }
    }
    return 0U;
}

static void slot_finish_map_parse(hid_slot_t *s, bool read_ok)
{
    bool parsed = read_ok && s_map_len > 0U && td_hogp_parse_map(s_map_buf, s_map_len, &s->map) &&
                  s->map.caps != 0U;
    if (s_map_owner_slot == (int)(s - s_slots)) {
        s_map_owner_slot = -1;
    }

    if (parsed) {
        /* Leave DISC_READ_MAP first: otherwise the waiting-slot scan below would restart this slot's read. */
        s->stage = DISC_SET_PROTO;
        start_map_read_if_waiting();
        s->boot_mode = false;
        slot_set_protocol_and_subscribe(s);
        return;
    }

    /* Multi-HIDS devices (e.g. Consumer Control service before Keyboard/Mouse): try the next service's
     * Report Map before counting a parse failure or falling back to Boot Protocol. */
    if (s->map_svc_idx + 1U < s->svc_count) {
        s->map_svc_idx++;
        while (s->map_svc_idx < s->svc_count && s->report_map_handles[s->map_svc_idx] == 0U) {
            s->map_svc_idx++;
        }
        if (s->map_svc_idx < s->svc_count) {
            start_map_read_for_slot(s);
            return;
        }
    }

    /* Leave DISC_READ_MAP first: otherwise the waiting-slot scan below would restart this slot's read. */
    s->stage = DISC_SET_PROTO;
    start_map_read_if_waiting();

    portENTER_CRITICAL(&s_mux);
    s_status.parse_failures++;
    portEXIT_CRITICAL(&s_mux);

    /* Fallback to HIDS Boot Protocol when Report Map fails and Boot characteristics exist. */
    if (s->boot_kbd_in_val != 0U && s->boot_kbd_in_cccd != 0U) {
        td_hogp_map_boot_kbd(&s->map);
        s->map_svc_idx = find_boot_svc_idx(s, s->boot_kbd_in_val);
        s->boot_mode = true;
        slot_set_protocol_and_subscribe(s);
        return;
    }
    if (s->boot_mouse_in_val != 0U && s->boot_mouse_in_cccd != 0U) {
        td_hogp_map_boot_mouse(&s->map);
        s->map_svc_idx = find_boot_svc_idx(s, s->boot_mouse_in_val);
        s->boot_mode = true;
        slot_set_protocol_and_subscribe(s);
        return;
    }
    slot_fail_discovery(s, "hid report map parse failed");
}

static int on_read_map(uint16_t conn_handle, const struct ble_gatt_error *error,
                       struct ble_gatt_attr *attr, void *arg)
{
    (void)arg;
    int idx = find_slot_by_conn(conn_handle);
    if (idx < 0) {
        if (s_map_owner_slot >= 0 && !s_slots[s_map_owner_slot].in_use) {
            s_map_owner_slot = -1;
            start_map_read_if_waiting();
        }
        return BLE_HS_EDONE;
    }
    hid_slot_t *s = &s_slots[idx];
    if (s->stage != DISC_READ_MAP || s_map_owner_slot != idx) {
        return BLE_HS_EDONE;
    }
    if (!error) {
        slot_finish_map_parse(s, false);
        return BLE_HS_EDONE;
    }
    if (gatt_error_is_security(error)) {
        slot_fail_discovery(s, "hid gatt rejected: insufficient security");
        return BLE_HS_EDONE;
    }
    if (error->status == 0 && attr && attr->om) {
        uint16_t chunk = OS_MBUF_PKTLEN(attr->om);
        if ((size_t)attr->offset + chunk > TD_HOGP_MAP_MAX) {
            slot_finish_map_parse(s, false);
            return BLE_HS_EDONE;
        }
        uint16_t copied = 0;
        if (ble_hs_mbuf_to_flat(attr->om, s_map_buf + attr->offset,
                                (uint16_t)(TD_HOGP_MAP_MAX - attr->offset), &copied) != 0) {
            slot_finish_map_parse(s, false);
            return BLE_HS_EDONE;
        }
        if ((uint16_t)(attr->offset + copied) > s_map_len) {
            s_map_len = (uint16_t)(attr->offset + copied);
        }
        return 0;
    }
    if (error->status == BLE_HS_EDONE) {
        slot_finish_map_parse(s, true);
        return 0;
    }
    slot_finish_map_parse(s, false);
    return BLE_HS_EDONE;
}

static void start_map_read_for_slot(hid_slot_t *s)
{
    s->stage = DISC_READ_MAP;
    while (s->map_svc_idx < s->svc_count && s->report_map_handles[s->map_svc_idx] == 0U) {
        s->map_svc_idx++;
    }
    if (s->map_svc_idx >= s->svc_count) {
        /* No Report Map characteristic: try Boot fallback directly. */
        s_map_len = 0U;
        slot_finish_map_parse(s, false);
        return;
    }
    if (s_map_owner_slot >= 0) {
        /* Another slot is currently reading into s_map_buf; wait for it to finish. */
        return;
    }
    s_map_owner_slot = (int)(s - s_slots);
    s_map_len = 0U;
    int rc = ble_gattc_read_long(s->conn_handle, s->report_map_handles[s->map_svc_idx],
                                 0U, on_read_map, NULL);
    if (rc != 0) {
        slot_finish_map_parse(s, false);
    }
}

static void start_map_read_if_waiting(void)
{
    if (s_map_owner_slot >= 0) {
        return;
    }
    for (size_t i = 0; i < TD_HOGP_SLOTS; i++) {
        if (s_slots[i].in_use && s_slots[i].stage == DISC_READ_MAP) {
            start_map_read_for_slot(&s_slots[i]);
            return;
        }
    }
}

static void slot_read_next_ref(hid_slot_t *s);

static int on_read_report_ref(uint16_t conn_handle, const struct ble_gatt_error *error,
                              struct ble_gatt_attr *attr, void *arg)
{
    (void)arg;
    int idx = find_slot_by_conn(conn_handle);
    if (idx < 0) {
        return 0;
    }
    hid_slot_t *s = &s_slots[idx];
    if (s->stage != DISC_READ_REFS) {
        return 0;
    }
    if (gatt_error_is_security(error)) {
        slot_fail_discovery(s, "hid gatt rejected: insufficient security");
        return 0;
    }
    if (error && error->status == 0 && attr && attr->om && s->cur_idx < s->report_count) {
        uint8_t ref[2] = {0, 0};
        uint16_t got = 0;
        if (ble_hs_mbuf_to_flat(attr->om, ref, sizeof(ref), &got) == 0 && got == 2U) {
            /* HIDS 1.0 §3.3.3.1: Report Reference [0]=Report ID, [1]=Report Type. */
            s->reports[s->cur_idx].report_id = ref[0];
            s->reports[s->cur_idx].report_type = ref[1];
            s->reports[s->cur_idx].has_ref = true;
        }
    }
    s->cur_idx++;
    slot_read_next_ref(s);
    return 0;
}

static void slot_read_next_ref(hid_slot_t *s)
{
    while (s->cur_idx < s->report_count) {
        hid_report_ref_t *r = &s->reports[s->cur_idx];
        if (!r->is_boot && r->ref_handle != 0U) {
            int rc = ble_gattc_read(s->conn_handle, r->ref_handle, on_read_report_ref, NULL);
            if (rc != 0) {
                slot_fail_discovery(s, "hid report ref read failed");
            }
            return;
        }
        s->cur_idx++;
    }
    s->map_svc_idx = 0U;
    start_map_read_for_slot(s);
}

static void slot_disc_next_dscs(hid_slot_t *s);

static int on_disc_dsc(uint16_t conn_handle, const struct ble_gatt_error *error,
                       uint16_t chr_val_handle, const struct ble_gatt_dsc *dsc, void *arg)
{
    (void)arg;
    int idx = find_slot_by_conn(conn_handle);
    if (idx < 0) {
        return BLE_HS_EDONE;
    }
    hid_slot_t *s = &s_slots[idx];
    if (s->stage != DISC_DSCS) {
        return BLE_HS_EDONE;
    }
    if (gatt_error_is_security(error)) {
        slot_fail_discovery(s, "hid gatt rejected: insufficient security");
        return BLE_HS_EDONE;
    }
    if (error && error->status == 0 && dsc) {
        uint16_t u16 = ble_uuid_u16(&dsc->uuid.u);
        for (uint8_t i = 0; i < s->report_count; i++) {
            if (s->reports[i].val_handle != chr_val_handle) {
                continue;
            }
            if (u16 == UUID_DSC_CCCD) {
                s->reports[i].cccd_handle = dsc->handle;
                if (s->reports[i].is_boot) {
                    if (s->reports[i].boot_is_kbd) {
                        if (s->boot_kbd_in_cccd == 0U && s->reports[i].val_handle == s->boot_kbd_in_val) {
                            s->boot_kbd_in_cccd = dsc->handle;
                        }
                    } else {
                        if (s->boot_mouse_in_cccd == 0U && s->reports[i].val_handle == s->boot_mouse_in_val) {
                            s->boot_mouse_in_cccd = dsc->handle;
                        }
                    }
                }
            } else if (u16 == UUID_DSC_REPORT_REF && !s->reports[i].is_boot) {
                s->reports[i].ref_handle = dsc->handle;
            }
            break;
        }
        return 0;
    }
    /* BLE_HS_EDONE or ATT_ERR_ATTR_NOT_FOUND advances to the next characteristic. */
    s->cur_idx++;
    slot_disc_next_dscs(s);
    return 0;
}

static void slot_disc_next_dscs(hid_slot_t *s)
{
    while (s->cur_idx < s->chr_count) {
        const hid_chr_t *c = &s->chrs[s->cur_idx];
        bool want = (c->uuid16 == UUID_CHR_REPORT ||
                     c->uuid16 == UUID_CHR_BOOT_KBD_IN ||
                     c->uuid16 == UUID_CHR_BOOT_MOUSE_IN);
        if (want && c->val_handle < c->end_handle) {
            int rc = ble_gattc_disc_all_dscs(s->conn_handle, c->val_handle, c->end_handle,
                                             on_disc_dsc, NULL);
            if (rc != 0) {
                slot_fail_discovery(s, "hid descriptor discovery failed");
            }
            return;
        }
        s->cur_idx++;
    }
    s->stage = DISC_READ_REFS;
    s->cur_idx = 0U;
    slot_read_next_ref(s);
}

static int on_disc_chr(uint16_t conn_handle, const struct ble_gatt_error *error,
                       const struct ble_gatt_chr *chr, void *arg)
{
    (void)arg;
    int idx = find_slot_by_conn(conn_handle);
    if (idx < 0) {
        return BLE_HS_EDONE;
    }
    hid_slot_t *s = &s_slots[idx];
    if (s->stage != DISC_CHRS || s->svc_idx >= s->svc_count) {
        return BLE_HS_EDONE;
    }
    uint8_t cur_svc = s->svc_idx;
    if (error && error->status == 0 && chr) {
        if (s->chr_count < SLOT_CHRS_MAX) {
            uint16_t u16 = ble_uuid_u16(&chr->uuid.u);
            hid_chr_t *dst = &s->chrs[s->chr_count++];
            dst->def_handle = chr->def_handle;
            dst->val_handle = chr->val_handle;
            dst->end_handle = s->svc_ends[cur_svc];
            dst->props = chr->properties;
            dst->svc_idx = cur_svc;
            dst->uuid16 = u16;
        }
        return 0;
    }
    if (!error || error->status != BLE_HS_EDONE) {
        slot_fail_discovery(s, gatt_error_is_security(error)
                               ? "hid gatt rejected: insufficient security"
                               : "hid characteristic discovery failed");
        return BLE_HS_EDONE;
    }
    /* Compute each characteristic's end_handle bounded by its own service and extract HIDS handles. */
    for (uint8_t i = s->svc_chr_base; i < s->chr_count; i++) {
        if (i + 1U < s->chr_count && s->chrs[i + 1U].def_handle > 1U) {
            s->chrs[i].end_handle = (uint16_t)(s->chrs[i + 1U].def_handle - 1U);
        } else {
            s->chrs[i].end_handle = s->svc_ends[cur_svc];
        }
        const hid_chr_t *c = &s->chrs[i];
        switch (c->uuid16) {
        case UUID_CHR_REPORT_MAP:
            s->report_map_handles[cur_svc] = c->val_handle;
            break;
        case UUID_CHR_HID_CTRL_PT:
            s->ctrl_pt_handles[cur_svc] = c->val_handle;
            s->ctrl_pt_props_per_svc[cur_svc] = c->props;
            if (s->ctrl_pt_handle == 0U) {
                s->ctrl_pt_handle = c->val_handle;
                s->ctrl_pt_props = c->props;
            }
            break;
        case UUID_CHR_PROTOCOL_MODE:
            s->proto_handles[cur_svc] = c->val_handle;
            s->proto_props[cur_svc] = c->props;
            break;
        case UUID_CHR_BOOT_KBD_OUT:
            if (s->boot_kbd_out_val == 0U) {
                s->boot_kbd_out_val = c->val_handle;
                s->boot_kbd_out_props = c->props;
            }
            break;
        case UUID_CHR_REPORT:
        case UUID_CHR_BOOT_KBD_IN:
        case UUID_CHR_BOOT_MOUSE_IN:
            if (c->uuid16 == UUID_CHR_BOOT_KBD_IN && s->boot_kbd_in_val == 0U) {
                s->boot_kbd_in_val = c->val_handle;
            }
            if (c->uuid16 == UUID_CHR_BOOT_MOUSE_IN && s->boot_mouse_in_val == 0U) {
                s->boot_mouse_in_val = c->val_handle;
            }
            if (s->report_count < SLOT_REPORTS_MAX) {
                hid_report_ref_t *r = &s->reports[s->report_count++];
                memset(r, 0, sizeof(*r));
                r->val_handle = c->val_handle;
                r->props = c->props;
                r->svc_idx = cur_svc;
                r->is_boot = (c->uuid16 != UUID_CHR_REPORT);
                r->boot_is_kbd = (c->uuid16 == UUID_CHR_BOOT_KBD_IN);
            }
            break;
        default:
            break;
        }
    }
    s->svc_idx++;
    if (s->svc_idx < s->svc_count) {
        s->svc_chr_base = s->chr_count;
        int rc = ble_gattc_disc_all_chrs(s->conn_handle,
                                         s->svc_starts[s->svc_idx], s->svc_ends[s->svc_idx],
                                         on_disc_chr, NULL);
        if (rc != 0) {
            slot_fail_discovery(s, "hid characteristic discovery start failed");
        }
        return 0;
    }
    s->stage = DISC_DSCS;
    s->cur_idx = 0U;
    slot_disc_next_dscs(s);
    return 0;
}

static int on_disc_svc(uint16_t conn_handle, const struct ble_gatt_error *error,
                       const struct ble_gatt_svc *service, void *arg)
{
    (void)arg;
    int idx = find_slot_by_conn(conn_handle);
    if (idx < 0) {
        return BLE_HS_EDONE;
    }
    hid_slot_t *s = &s_slots[idx];
    if (s->stage != DISC_SVC) {
        return BLE_HS_EDONE;
    }
    if (error && error->status == 0 && service) {
        if (service->start_handle != 0U && s->svc_count < SLOT_SVCS_MAX) {
            s->svc_starts[s->svc_count] = service->start_handle;
            s->svc_ends[s->svc_count] = service->end_handle;
            s->svc_count++;
        }
        return 0;
    }
    if (!error || error->status != BLE_HS_EDONE) {
        slot_fail_discovery(s, gatt_error_is_security(error)
                               ? "hid gatt rejected: insufficient security"
                               : "hid service 0x1812 not found");
        return BLE_HS_EDONE;
    }
    if (s->svc_count == 0U) {
        slot_fail_discovery(s, "hid service 0x1812 not found");
        return BLE_HS_EDONE;
    }
    s->stage = DISC_CHRS;
    s->svc_idx = 0U;
    s->svc_chr_base = 0U;
    int rc = ble_gattc_disc_all_chrs(s->conn_handle, s->svc_starts[0], s->svc_ends[0],
                                     on_disc_chr, NULL);
    if (rc != 0) {
        slot_fail_discovery(s, "hid characteristic discovery start failed");
    }
    return 0;
}

static int on_mtu_exchange(uint16_t conn_handle, const struct ble_gatt_error *error,
                           uint16_t mtu, void *arg)
{
    (void)error;
    (void)mtu;
    (void)arg;
    int idx = find_slot_by_conn(conn_handle);
    if (idx < 0) {
        return 0;
    }
    hid_slot_t *s = &s_slots[idx];
    if (s->stage != DISC_MTU) {
        return 0;
    }
    s->stage = DISC_SVC;
    ble_uuid16_t hid_uuid = BLE_UUID16_INIT(UUID_SVC_HID);
    int rc = ble_gattc_disc_svc_by_uuid(s->conn_handle, &hid_uuid.u, on_disc_svc, NULL);
    if (rc != 0) {
        slot_fail_discovery(s, "hid service discovery start failed");
    }
    return 0;
}

static void slot_begin_discovery(hid_slot_t *s)
{
    if (s->stage != DISC_IDLE) {
        return;
    }
    s->stage = DISC_MTU;
    int rc = ble_gattc_exchange_mtu(s->conn_handle, on_mtu_exchange, NULL);
    if (rc != 0) {
        /* Proceed to service discovery even if MTU exchange could not be initiated. */
        s->stage = DISC_SVC;
        ble_uuid16_t hid_uuid = BLE_UUID16_INIT(UUID_SVC_HID);
        if (ble_gattc_disc_svc_by_uuid(s->conn_handle, &hid_uuid.u, on_disc_svc, NULL) != 0) {
            slot_fail_discovery(s, "hid service discovery start failed");
        }
    }
}

/* ---- LED output writer (host task) ---- */

static void send_leds_to_slot(hid_slot_t *s, uint8_t leds)
{
    if (!s->in_use || !s->ready || s->led_handle == 0U || !(s->map.caps & TD_HOGP_CAP_LED)) {
        return;
    }
    uint8_t payload[8];
    size_t len = td_hogp_pack_leds(&s->map, leds, payload, sizeof(payload));
    if (len == 0U) {
        return;
    }
    if (s->led_props & BLE_GATT_CHR_PROP_WRITE_NO_RSP) {
        (void)ble_gattc_write_no_rsp_flat(s->conn_handle, s->led_handle, payload, (uint16_t)len);
    } else if (s->led_props & BLE_GATT_CHR_PROP_WRITE) {
        (void)ble_gattc_write_flat(s->conn_handle, s->led_handle, payload, (uint16_t)len, NULL, NULL);
    }
}

/* ---- Input notification path (host task) ---- */

static void handle_notify_rx(int slot_idx, uint16_t attr_handle, struct os_mbuf *om)
{
    hid_slot_t *s = &s_slots[slot_idx];
    if (!s->ready || !om) {
        return;
    }
    const hid_report_ref_t *ref = NULL;
    for (uint8_t i = 0; i < s->report_count; i++) {
        if (s->reports[i].val_handle == attr_handle && s->reports[i].subscribed) {
            ref = &s->reports[i];
            break;
        }
    }
    if (!ref) {
        return;
    }
    uint8_t payload[64];
    uint16_t len = OS_MBUF_PKTLEN(om);
    if (len == 0U || len > sizeof(payload)) {
        return;
    }
    uint16_t got = 0;
    if (ble_hs_mbuf_to_flat(om, payload, sizeof(payload), &got) != 0) {
        return;
    }

    td_ble_hid_rx_mode_t mode = current_rx_mode();
    if (mode != TD_BLE_HID_RX_ON && mode != TD_BLE_HID_RX_DRY) {
        return;
    }

    /* HOGP 1.0 §4.10: Report payload carries no leading Report ID byte; ID comes from 0x2908. */
    uint8_t report_id = (!s->boot_mode && s->map.uses_report_ids) ? ref->report_id : 0U;
    td_hogp_event_t ev;
    if (!td_hogp_decode(&s->map, report_id, payload, got, &ev)) {
        return;
    }
    s->reports_rx++;

    portENTER_CRITICAL(&s_mux);
    s_status.slots[slot_idx].reports_rx = s->reports_rx;
    s_status.reports_decoded++;
    if (mode == TD_BLE_HID_RX_DRY) {
        s_status.reports_dry++;
    }
    portEXIT_CRITICAL(&s_mux);

    if (mode == TD_BLE_HID_RX_DRY) {
        /* DRY mode decodes and counts (including auth check accounting via mixer? no: keep mixer
         * untouched so switching DRY -> ON has clean key state; still count unauth kbd). */
        if (ev.has_kbd && !s->authenticated) {
            s_mixer.kbd_blocked++;
            portENTER_CRITICAL(&s_mux);
            s_status.kbd_blocked = s_mixer.kbd_blocked;
            portEXIT_CRITICAL(&s_mux);
        }
        return;
    }

    td_hid_report_t out[TD_HOGP_MOUSE_OUT_MAX + 1U];
    size_t n = td_hogp_mixer_input(&s_mixer, (unsigned)slot_idx, s->authenticated, &ev,
                                   out, sizeof(out) / sizeof(out[0]));
    portENTER_CRITICAL(&s_mux);
    s_status.kbd_blocked = s_mixer.kbd_blocked;
    portEXIT_CRITICAL(&s_mux);
    deliver_reports(out, n, true);
}

/* ---- Discovery & connection scheduler (host task) ---- */

static bool have_offline_bonded_peer(int *candidate_out)
{
    td_ble_peer_table_t copy;
    td_ble_hid_rx_mode_t mode;
    portENTER_CRITICAL(&s_mux);
    copy = s_peers;
    mode = s_status.rx_mode;
    portEXIT_CRITICAL(&s_mux);

    bool online[TD_BLE_HID_PEERS_MAX] = {0};
    bool has_bond[TD_BLE_HID_PEERS_MAX] = {0};
    for (uint8_t i = 0; i < copy.count && i < TD_BLE_HID_PEERS_MAX; i++) {
        online[i] = find_slot_by_addr(&copy.peers[i].addr) >= 0;
        has_bond[i] = peer_has_bond_keys(&copy.peers[i].addr);
    }
    int idx = td_ble_hid_policy_pick_reconnect(&copy, online, has_bond, mode,
                                               count_free_slots(), s_reconnect_cursor);
    if (candidate_out) {
        *candidate_out = idx;
    }
    return idx >= 0;
}

/* NimBLE's SM AES-128 (host/src/ble_sm_alg.c:107, not declared in a public header). Its key, plaintext and output are
 * little-endian; aes128_be() gives the big-endian e(k, m) that td_ble_hid_rpa_matches_irk() expects. */
extern int ble_sm_alg_encrypt(const uint8_t *key, const uint8_t *plaintext, uint8_t *enc_data);

static int aes128_be(void *ctx, const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
{
    (void)ctx;
    uint8_t k[16], p[16], e[16];
    for (size_t i = 0; i < 16U; i++) {
        k[i] = key[15U - i];
        p[i] = in[15U - i];
    }
    if (ble_sm_alg_encrypt(k, p, e) != 0) {
        return -1;
    }
    for (size_t i = 0; i < 16U; i++) {
        out[i] = e[15U - i];
    }
    return 0;
}

static bool addr_is_rpa(const td_ble_addr_t *a)
{
    return a->type == TD_BLE_ADDR_RANDOM && td_ble_hid_rpa_is_candidate(a->val);
}

/* Matches an on-air RPA against the IRKs of the known, bonded, offline HID peers (their stored PEER_SEC records).
 * On a match *identity_out is that peer's identity address. Phone bonds are never tried. */
static bool resolve_rpa_to_offline_hid(const td_ble_addr_t *rpa, td_ble_addr_t *identity_out)
{
    td_ble_peer_table_t copy;
    portENTER_CRITICAL(&s_mux);
    copy = s_peers;
    portEXIT_CRITICAL(&s_mux);
    for (uint8_t i = 0; i < copy.count && i < TD_BLE_HID_PEERS_MAX; i++) {
        const td_ble_peer_t *p = &copy.peers[i];
        if (find_slot_by_addr(&p->addr) >= 0) {
            continue;
        }
        struct ble_store_key_sec key;
        struct ble_store_value_sec val;
        memset(&key, 0, sizeof(key));
        key.peer_addr = to_nimble_addr(&p->addr);
        if (ble_store_read_peer_sec(&key, &val) != 0 || !val.irk_present) {
            continue;
        }
        if (td_ble_hid_rpa_matches_irk(rpa->val, val.irk, aes128_be, NULL)) {
            *identity_out = p->addr;
            return true;
        }
    }
    return false;
}

/* Starts a connect. identity is the peer's identity address: the slot and the peer table use it. rpa_target, when
 * not NULL, is the on-air RPA that resolved to identity: the connect goes to that exact address (the advertiser's
 * address, Core Spec Vol 4 Part E §7.8.12). Otherwise a peer with a stored IRK is addressed by its identity with
 * PUBLIC_ID / RANDOM_ID, so the controller matches whichever RPA the peer uses (resolving list restored at sync:
 * ble_hs_misc_restore_irks, ble_hs.c:489). */
static void start_central_connect_to(const td_ble_addr_t *identity, const td_ble_addr_t *rpa_target,
                                     bool is_pair, const char *name, uint8_t kind)
{
    /* CONFIG_BT_NIMBLE_HOST_ALLOW_CONNECT_WITH_SCAN=n: cancel any scan first. */
    if (ble_gap_disc_active()) {
        (void)ble_gap_disc_cancel();
        s_user_scan_running = false;
        s_auto_scan_running = false;
    }
    if (ble_gap_conn_active()) {
        sync_status_snapshot();
        return;
    }
    ble_addr_t target;
    if (rpa_target) {
        target = to_nimble_addr(rpa_target);
    } else {
        target = to_nimble_addr(identity);
        struct ble_store_key_sec sk;
        struct ble_store_value_sec sv;
        memset(&sk, 0, sizeof(sk));
        sk.peer_addr = target;
        if (ble_store_read_peer_sec(&sk, &sv) == 0 && sv.irk_present) {
            target.type = (target.type == BLE_ADDR_RANDOM) ? BLE_ADDR_RANDOM_ID : BLE_ADDR_PUBLIC_ID;
        }
    }
    int32_t timeout_ms = is_pair ? CONNECT_TIMEOUT_MS : RECONNECT_TIMEOUT_MS;
    int rc = ble_gap_connect(s_own_addr_type, &target, timeout_ms, NULL, hid_gap_event, NULL);
    if (rc == 0) {
        s_connecting = true;
        s_connecting_is_pair = is_pair;
        s_connecting_addr = *identity;
        strlcpy(s_connecting_name, name ? name : "", sizeof(s_connecting_name));
        s_connecting_kind = kind;
    } else if (is_pair) {
        set_reason("connect start failed");
    }
    sync_status_snapshot();
}


static void schedule_central(void)
{
    if (!s_synced || s_adv_resume_needed) {
        return;
    }
    if (s_connecting || ble_gap_conn_active()) {
        sync_status_snapshot();
        return;
    }

    int cand = -1;
    bool need_reconn = have_offline_bonded_peer(&cand);
    td_ble_scan_op_t want_op = TD_BLE_SCAN_OP_NONE;
    td_ble_scan_cfg_t cfg;
    bool want_scan = td_ble_hid_policy_scan_cfg(false, s_user_scan_wanted, need_reconn,
                                                &want_op, &cfg);

    if (!want_scan) {
        if (ble_gap_disc_active()) {
            (void)ble_gap_disc_cancel();
        }
        s_user_scan_running = false;
        s_auto_scan_running = false;
        sync_status_snapshot();
        return;
    }

    bool already_right = (want_op == TD_BLE_SCAN_OP_USER && s_user_scan_running) ||
                         (want_op == TD_BLE_SCAN_OP_RECONNECT && s_auto_scan_running);
    if (already_right && ble_gap_disc_active()) {
        sync_status_snapshot();
        return;
    }

    if (ble_gap_disc_active()) {
        (void)ble_gap_disc_cancel();
        s_user_scan_running = false;
        s_auto_scan_running = false;
    }

    struct ble_gap_disc_params params;
    memset(&params, 0, sizeof(params));
    params.itvl = (uint16_t)BLE_GAP_SCAN_ITVL_MS(cfg.interval_ms);
    params.window = (uint16_t)BLE_GAP_SCAN_WIN_MS(cfg.window_ms);
    params.passive = cfg.active ? 0 : 1;
    params.filter_duplicates = cfg.filter_duplicates ? 1 : 0;
    int32_t dur = cfg.duration_ms > 0 ? cfg.duration_ms : BLE_HS_FOREVER;

    int rc = ble_gap_disc(s_own_addr_type, dur, &params, hid_gap_event, NULL);
    if (rc == 0) {
        s_user_scan_running = (want_op == TD_BLE_SCAN_OP_USER);
        s_auto_scan_running = (want_op == TD_BLE_SCAN_OP_RECONNECT);
    } else {
        s_user_scan_running = false;
        s_auto_scan_running = false;
    }
    sync_status_snapshot();
}

/* ---- Advertising report parsing (user scan & passive auto-reconnect) ---- */

static void parse_adv_hid_info(const uint8_t *data, uint8_t len, bool *is_hid, uint8_t *kind,
                               const char **name_out, size_t *name_len_out)
{
    *is_hid = false;
    *kind = TD_BLE_PEER_UNKNOWN;
    *name_out = NULL;
    *name_len_out = 0U;

    struct ble_hs_adv_fields f;
    if (ble_hs_adv_parse_fields(&f, data, len) != 0) {
        return;
    }
    if (f.name && f.name_len > 0U) {
        *name_out = (const char *)f.name;
        *name_len_out = f.name_len;
    }
    for (uint8_t i = 0; i < f.num_uuids16; i++) {
        if (f.uuids16[i].value == UUID_SVC_HID) {
            *is_hid = true;
            break;
        }
    }
    if (f.appearance_is_present) {
        if (f.appearance == APPEARANCE_HID_KEYBOARD) {
            *is_hid = true;
            *kind = TD_BLE_PEER_KBD;
        } else if (f.appearance == APPEARANCE_HID_MOUSE) {
            *is_hid = true;
            *kind = TD_BLE_PEER_MOUSE;
        } else if ((f.appearance & 0xFFC0U) == APPEARANCE_HID_GENERIC) {
            *is_hid = true;
        }
    }
}

static void handle_disc_event(const struct ble_gap_disc_desc *disc)
{
    td_ble_addr_t addr = from_nimble_addr(&disc->addr);
    if (addr.type == TD_BLE_ADDR_INVALID) {
        return;
    }

    if (s_user_scan_running) {
        bool is_hid = false;
        uint8_t kind = TD_BLE_PEER_UNKNOWN;
        const char *name = NULL;
        size_t name_len = 0U;
        parse_adv_hid_info(disc->data, disc->length_data, &is_hid, &kind, &name, &name_len);
        portENTER_CRITICAL(&s_mux);
        td_ble_scan_merge(&s_scan, &addr, disc->rssi, kind, is_hid, name, name_len);
        portEXIT_CRITICAL(&s_mux);
        return;
    }

    if (s_auto_scan_running && !s_connecting) {
        /* Only connectable advertisements from a known, bonded, offline HID peer start a connect. An RPA is matched
         * against the stored IRKs (the controller reports the on-air address: type 0/1 only, ble_hs_hci_evt.c:1017,
         * identity swap only under BLE_HOST_BASED_PRIVACY). A match connects to that RPA; the slot keeps the
         * identity address of the peer. */
        if (disc->event_type != BLE_HCI_ADV_RPT_EVTYPE_ADV_IND &&
            disc->event_type != BLE_HCI_ADV_RPT_EVTYPE_DIR_IND) {
            return;
        }
        if (count_free_slots() == 0U) {
            return;
        }
        td_ble_addr_t identity = addr;
        bool via_rpa = false;
        if (addr_is_rpa(&addr)) {
            if (!resolve_rpa_to_offline_hid(&addr, &identity)) {
                return;
            }
            via_rpa = true;
        }
        if (find_slot_by_addr(&identity) >= 0) {
            return;
        }
        td_ble_peer_t peer;
        bool known = false;
        int peer_idx = -1;
        portENTER_CRITICAL(&s_mux);
        td_ble_hid_rx_mode_t mode = s_status.rx_mode;
        if (mode == TD_BLE_HID_RX_ON || mode == TD_BLE_HID_RX_DRY) {
            peer_idx = td_ble_peers_find(&s_peers, &identity);
            if (peer_idx >= 0) {
                peer = s_peers.peers[peer_idx];
                known = true;
            }
        }
        portEXIT_CRITICAL(&s_mux);
        if (!known || !peer_has_bond_keys(&peer.addr)) {
            return;
        }
        s_reconnect_cursor = (size_t)peer_idx + 1U;
        start_central_connect_to(&peer.addr, via_rpa ? &addr : NULL, false, peer.name, peer.kind);
    }
}

/* ---- Central GAP event handler (host task) ---- */

static void enforce_central_security(hid_slot_t *s, int enc_status)
{
    clear_hid_passkey();

    if (enc_status != 0) {
        /* Legacy-only peripherals fail with SM_US_ERR(AUTHREQ) when CONFIG_BT_NIMBLE_SM_LEGACY=n
         * (verified in ble_sm.c:ble_sm_verify_auth_requirements / ble_sm_pair_rsp_rx). */
        if (enc_status == BLE_HS_SM_US_ERR(BLE_SM_ERR_AUTHREQ) ||
            enc_status == BLE_HS_SM_PEER_ERR(BLE_SM_ERR_AUTHREQ)) {
            set_reason("pair refused: legacy pairing not supported");
        } else {
            char msg[TD_BLE_HID_REASON_MAX];
            snprintf(msg, sizeof(msg), "hid security failed (rc=%d)", enc_status);
            set_reason(msg);
        }
        sync_status_snapshot();
        (void)ble_gap_terminate(s->conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        return;
    }

    struct ble_gap_conn_desc desc;
    if (ble_gap_conn_find(s->conn_handle, &desc) != 0) {
        return;
    }
    /* Refresh identity address in case IRK/Identity Address was exchanged during pairing. An RPA reported by NimBLE
     * is not an identity address, so it never replaces the slot's identity. */
    td_ble_addr_t id_addr = from_nimble_addr(&desc.peer_id_addr);
    if (id_addr.type != TD_BLE_ADDR_INVALID && !addr_is_rpa(&id_addr)) {
        s->addr = id_addr;
    }

    /* Read stored security record (ble_sm.c:ble_sm_persist_keys writes sc & authenticated to both
     * OUR_SEC and PEER_SEC; central encryption reads PEER_SEC first). Keyed by the slot's identity address. */
    struct ble_store_key_sec key;
    struct ble_store_value_sec val;
    memset(&key, 0, sizeof(key));
    memset(&val, 0, sizeof(val));
    key.peer_addr = to_nimble_addr(&s->addr);
    bool have_rec = (ble_store_read_peer_sec(&key, &val) == 0) ||
                    (ble_store_read_our_sec(&key, &val) == 0);

    td_ble_sec_check_t chk = {
        .known_bond = s->known_bond,
        .pairing_requested = s->pairing_requested,
        .sc = have_rec && (val.sc != 0U),
        .authenticated = desc.sec_state.authenticated != 0U,
        .encrypted = desc.sec_state.encrypted != 0U,
        .key_size = desc.sec_state.key_size,
    };
    td_ble_sec_action_t act = td_ble_hid_policy_check_central(&chk);
    if (act != TD_BLE_SEC_ACCEPT) {
        if (act == TD_BLE_SEC_DELETE_BOND_AND_TERMINATE) {
            ble_addr_t bad = to_nimble_addr(&s->addr);
            (void)unpair_peer_safe(&bad);
        }
        set_reason(!chk.sc ? "pair refused: legacy pairing not supported"
                           : "hid link rejected by security policy");
        sync_status_snapshot();
        (void)ble_gap_terminate(s->conn_handle, BLE_ERR_AUTH_FAIL);
        return;
    }

    s->encrypted = true;
    s->authenticated = (desc.sec_state.authenticated != 0U) && (!have_rec || val.authenticated != 0U);
    s->sec_enforced = true;
    /* A pairing the user asked for is in the peer table from here on (the bond is stored), so a later
     * discovery failure cannot leave a HID bond the store-eviction rule would treat as a phone bond. */
    if (s->pairing_requested) {
        slot_commit_peer(s);
    }
    sync_status_snapshot();
    slot_begin_discovery(s);
}

static int hid_gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    switch (event->type) {
    case BLE_GAP_EVENT_DISC:
        handle_disc_event(&event->disc);
        return 0;

    case BLE_GAP_EVENT_DISC_COMPLETE:
        /* BLE_HS_EPREEMPTED is expected when ble_hs_pvcy_add_entry() updates the resolving list. */
        if (s_user_scan_running && event->disc_complete.reason == 0) {
            /* User scan duration (10 s) expired naturally. */
            s_user_scan_wanted = false;
        }
        s_user_scan_running = false;
        s_auto_scan_running = false;
        sync_status_snapshot();
        schedule_central();
        return 0;

    case BLE_GAP_EVENT_CONNECT: {
        bool was_pair = s_connecting_is_pair;
        td_ble_addr_t target_addr = s_connecting_addr;
        char target_name[TD_BLE_PEER_NAME_MAX];
        strlcpy(target_name, s_connecting_name, sizeof(target_name));
        uint8_t target_kind = s_connecting_kind;
        s_connecting = false;
        s_connecting_is_pair = false;

        if (event->connect.status != 0) {
            if (was_pair) {
                set_reason(event->connect.status == BLE_HS_ETIMEOUT
                           ? "pair timed out"
                           : event->connect.status == BLE_HS_EAPP
                           ? "pair cancelled"
                           : "connect failed");
            }
            sync_status_snapshot();
            schedule_central();
            return 0;
        }

        struct ble_gap_conn_desc desc;
        if (ble_gap_conn_find(event->connect.conn_handle, &desc) != 0) {
            schedule_central();
            return 0;
        }
        td_ble_addr_t peer_addr = from_nimble_addr(&desc.peer_id_addr);
        /* When we connected to an RPA resolved on the host (e.g. controller resolving list did not carry the
         * peer), NimBLE leaves desc.peer_id_addr as that RPA. Keep the peer's identity address from target_addr
         * whenever target_addr is a known HID peer and desc.peer_id_addr is an RPA. */
        if (peer_addr.type == TD_BLE_ADDR_INVALID ||
            (!was_pair && addr_is_rpa(&peer_addr) && td_ble_hid_is_known_peer(&target_addr))) {
            peer_addr = target_addr;
        }

        int slot_idx = find_free_slot();
        if (slot_idx < 0) {
            (void)ble_gap_terminate(event->connect.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
            sync_status_snapshot();
            schedule_central();
            return 0;
        }

        bool known_in_table = td_ble_hid_is_known_peer(&peer_addr);
        bool known_bond = known_in_table && peer_has_bond_keys(&peer_addr);
        /* Refuse unsolicited/unknown central link if not explicitly requested and not bonded. */
        if (!was_pair && !known_bond) {
            (void)ble_gap_terminate(event->connect.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
            sync_status_snapshot();
            schedule_central();
            return 0;
        }

        hid_slot_t *s = &s_slots[slot_idx];
        memset(s, 0, sizeof(*s));
        s->in_use = true;
        s->conn_handle = event->connect.conn_handle;
        s->addr = peer_addr;
        s->pairing_requested = was_pair;
        s->known_bond = known_bond;
        s->kind = target_kind;
        strlcpy(s->name, target_name, sizeof(s->name));
        s->stage = DISC_IDLE;
        sync_status_snapshot();

        /* Initiate encryption (for bonded peer) or pairing (for explicit user pair). When we connected via a
         * host-resolved RPA, desc.peer_id_addr is that RPA rather than the key's identity address, so
         * ble_gap_security_initiate() would miss PEER_SEC and start a fresh pairing; call
         * ble_gap_encryption_initiate() directly with the stored LTK instead. */
        int rc;
        if (known_bond) {
            struct ble_store_key_sec sk = {0};
            struct ble_store_value_sec sv = {0};
            sk.peer_addr = to_nimble_addr(&peer_addr);
            if (ble_store_read_peer_sec(&sk, &sv) == 0 && sv.ltk_present) {
                rc = ble_gap_encryption_initiate(s->conn_handle, sv.key_size, sv.ltk, sv.ediv,
                                                 sv.rand_num, sv.authenticated);
            } else {
                rc = ble_gap_security_initiate(s->conn_handle);
            }
        } else {
            rc = ble_gap_security_initiate(s->conn_handle);
        }
        if (rc != 0 && rc != BLE_HS_EALREADY) {
            set_reason("security initiate failed");
            (void)ble_gap_terminate(s->conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        }
        schedule_central();
        return 0;
    }

    case BLE_GAP_EVENT_DISCONNECT: {
        int idx = find_slot_by_conn(event->disconnect.conn.conn_handle);
        if (idx >= 0) {
            bool emit = current_rx_mode() == TD_BLE_HID_RX_ON;
            release_slot_keys((unsigned)idx, emit);
            memset(&s_slots[idx], 0, sizeof(s_slots[idx]));
            /* The slot is cleared before the Report Map buffer is handed on, so the waiting-slot scan cannot pick it. */
            if (s_map_owner_slot == idx) {
                s_map_owner_slot = -1;
                start_map_read_if_waiting();
            }
            clear_hid_passkey();
            /* If every HID device is gone, guarantee all mixer state is released. */
            if (count_free_slots() == TD_HOGP_SLOTS) {
                release_all_keys(emit);
            }
            sync_status_snapshot();
        }
        schedule_central();
        return 0;
    }

    case BLE_GAP_EVENT_IDENTITY_RESOLVED: {
        int idx = find_slot_by_conn(event->identity_resolved.conn_handle);
        if (idx >= 0) {
            td_ble_addr_t id_addr = from_nimble_addr(&event->identity_resolved.peer_id_addr);
            if (id_addr.type != TD_BLE_ADDR_INVALID) {
                s_slots[idx].addr = id_addr;
                sync_status_snapshot();
            }
        }
        return 0;
    }

    case BLE_GAP_EVENT_PASSKEY_ACTION: {
        int idx = find_slot_by_conn(event->passkey.conn_handle);
        if (idx < 0) {
            (void)ble_gap_terminate(event->passkey.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
            return 0;
        }
        hid_slot_t *s = &s_slots[idx];
        td_ble_sec_check_t gate = {
            .known_bond = s->known_bond,
            .pairing_requested = s->pairing_requested,
        };
        if (td_ble_hid_policy_central_gate(&gate) != TD_BLE_SEC_ACCEPT) {
            (void)ble_gap_terminate(s->conn_handle, BLE_ERR_AUTH_FAIL);
            return 0;
        }

        struct ble_sm_io io;
        memset(&io, 0, sizeof(io));
        io.action = event->passkey.params.action;
        if (io.action == BLE_SM_IOACT_DISP) {
            /* DisplayOnly central + KeyboardOnly peripheral: generate a random 6-digit passkey
             * and expose it ONLY via hid_passkey_* for the device screen. */
            io.passkey = esp_random() % 1000000U;
            portENTER_CRITICAL(&s_mux);
            s_status.hid_passkey = io.passkey;
            s_status.hid_passkey_active = true;
            if (s->name[0] != '\0') {
                strlcpy(s_status.hid_passkey_peer, s->name, sizeof(s_status.hid_passkey_peer));
            } else {
                char addr_str[18];
                td_ble_addr_format(&s->addr, addr_str);
                strlcpy(s_status.hid_passkey_peer, addr_str, sizeof(s_status.hid_passkey_peer));
            }
            portEXIT_CRITICAL(&s_mux);
        } else if (io.action == BLE_SM_IOACT_NUMCMP) {
            io.numcmp_accept = 0;  /* DisplayOnly cannot confirm a comparison */
        } else {
            /* DisplayOnly cannot supply INPUT or OOB data; never inject passkey 0. */
            set_reason("pair refused: unsupported IO action");
            sync_status_snapshot();
            (void)ble_gap_terminate(event->passkey.conn_handle, BLE_ERR_AUTH_FAIL);
            return 0;
        }
        (void)ble_sm_inject_io(event->passkey.conn_handle, &io);
        return 0;
    }

    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        int idx = find_slot_by_conn(event->repeat_pairing.conn_handle);
        if (idx < 0) {
            (void)ble_gap_terminate(event->repeat_pairing.conn_handle, BLE_ERR_AUTH_FAIL);
            return BLE_GAP_REPEAT_PAIRING_IGNORE;
        }
        hid_slot_t *s = &s_slots[idx];
        /* Only allow repeat pairing when the user explicitly asked to pair this device. */
        if (!s->pairing_requested) {
            (void)ble_gap_terminate(s->conn_handle, BLE_ERR_AUTH_FAIL);
            return BLE_GAP_REPEAT_PAIRING_IGNORE;
        }
        struct ble_gap_conn_desc desc;
        if (ble_gap_conn_find(s->conn_handle, &desc) == 0) {
            (void)ble_store_util_delete_peer(&desc.peer_id_addr);
        }
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }

    case BLE_GAP_EVENT_ENC_CHANGE: {
        int idx = find_slot_by_conn(event->enc_change.conn_handle);
        if (idx < 0) {
            (void)ble_gap_terminate(event->enc_change.conn_handle, BLE_ERR_AUTH_FAIL);
            return 0;
        }
        enforce_central_security(&s_slots[idx], event->enc_change.status);
        return 0;
    }

    case BLE_GAP_EVENT_NOTIFY_RX: {
        int idx = find_slot_by_conn(event->notify_rx.conn_handle);
        if (idx >= 0) {
            handle_notify_rx(idx, event->notify_rx.attr_handle, event->notify_rx.om);
        }
        return 0;
    }

    default:
        return 0;
    }
}

/* ---- Host-task command dispatcher ---- */

static void exec_cmd(const hid_cmd_t *c)
{
    switch (c->kind) {
    case CMD_SCAN_START:
        if (!s_connecting) {
            portENTER_CRITICAL(&s_mux);
            td_ble_scan_init(&s_scan);
            portEXIT_CRITICAL(&s_mux);
            s_user_scan_wanted = true;
            set_reason("scanning");
            schedule_central();
        }
        break;

    case CMD_SCAN_STOP:
        s_user_scan_wanted = false;
        if (s_user_scan_running && ble_gap_disc_active()) {
            (void)ble_gap_disc_cancel();
            s_user_scan_running = false;
        }
        sync_status_snapshot();
        schedule_central();
        break;

    case CMD_PAIR: {
        td_ble_addr_t target = c->addr;
        char name[TD_BLE_PEER_NAME_MAX] = "";
        uint8_t kind = TD_BLE_PEER_UNKNOWN;

        portENTER_CRITICAL(&s_mux);
        if (target.type == TD_BLE_ADDR_INVALID) {
            int sidx = td_ble_scan_find_val(&s_scan, target.val);
            if (sidx >= 0) {
                target = s_scan.devs[sidx].addr;
                strlcpy(name, s_scan.devs[sidx].name, sizeof(name));
                kind = s_scan.devs[sidx].kind;
            }
        } else {
            int sidx = td_ble_scan_find(&s_scan, &target);
            if (sidx >= 0) {
                strlcpy(name, s_scan.devs[sidx].name, sizeof(name));
                kind = s_scan.devs[sidx].kind;
            }
        }
        int pidx = td_ble_peers_find(&s_peers, &target);
        bool full = (pidx < 0 && s_peers.count >= TD_BLE_HID_PEERS_MAX);
        if (pidx >= 0 && name[0] == '\0') {
            strlcpy(name, s_peers.peers[pidx].name, sizeof(name));
        }
        portEXIT_CRITICAL(&s_mux);

        if (td_ble_addr_norm_type(target.type) == TD_BLE_ADDR_INVALID) {
            set_reason("pair refused: address type unknown (scan first)");
            break;
        }
        if (full) {
            set_reason("pair refused: hid peer table full");
            break;
        }
        if (find_slot_by_addr(&target) >= 0) {
            set_reason("peer already connected");
            break;
        }
        if (find_free_slot() < 0) {
            set_reason("pair refused: no free hid connection slot");
            break;
        }
        s_user_scan_wanted = false;
        set_reason("pairing");
        start_central_connect_to(&target, NULL, true, name, kind);
        break;
    }

    case CMD_CONNECT: {
        td_ble_peer_t peer;
        bool known = false;
        portENTER_CRITICAL(&s_mux);
        int pidx = td_ble_peers_find(&s_peers, &c->addr);
        if (pidx >= 0) {
            peer = s_peers.peers[pidx];
            known = true;
        }
        portEXIT_CRITICAL(&s_mux);
        if (!known || !peer_has_bond_keys(&peer.addr)) {
            set_reason("connect refused: unknown or unbonded peer");
            break;
        }
        if (find_slot_by_addr(&peer.addr) >= 0) {
            set_reason("peer already connected");
            break;
        }
        if (find_free_slot() < 0) {
            set_reason("connect refused: no free hid connection slot");
            break;
        }
        if (s_connecting) {
            /* One master operation at a time: an auto-reconnect or pairing attempt times out or finishes first. */
            set_reason("connect refused: a connection attempt is in progress");
            break;
        }
        s_user_scan_wanted = false;
        set_reason("connecting");
        start_central_connect_to(&peer.addr, NULL, false, peer.name, peer.kind);
        break;
    }

    case CMD_DISCONNECT: {
        bool emit = current_rx_mode() == TD_BLE_HID_RX_ON;
        if (c->all) {
            if (s_connecting) {
                (void)ble_gap_conn_cancel();
            }
            for (size_t i = 0; i < TD_HOGP_SLOTS; i++) {
                if (s_slots[i].in_use) {
                    release_slot_keys((unsigned)i, emit);
                    (void)ble_gap_terminate(s_slots[i].conn_handle, BLE_ERR_REM_USER_CONN_TERM);
                }
            }
            set_reason("disconnected");
        } else {
            int sidx = find_slot_by_addr(&c->addr);
            if (sidx >= 0) {
                release_slot_keys((unsigned)sidx, emit);
                (void)ble_gap_terminate(s_slots[sidx].conn_handle, BLE_ERR_REM_USER_CONN_TERM);
                set_reason("disconnected");
            }
        }
        sync_status_snapshot();
        break;
    }

    case CMD_PAIR_CANCEL:
        if (s_connecting && s_connecting_is_pair) {
            (void)ble_gap_conn_cancel();
            set_reason("pair cancelling");
        }
        clear_hid_passkey();
        sync_status_snapshot();
        break;

    case CMD_FORGET: {
        td_ble_addr_t target = c->addr;
        int pidx = -1;
        portENTER_CRITICAL(&s_mux);
        pidx = td_ble_peers_find(&s_peers, &target);
        if (pidx >= 0) {
            target = s_peers.peers[pidx].addr;
        }
        portEXIT_CRITICAL(&s_mux);
        if (pidx < 0) {
            /* Never delete a non-HID (phone) bond. */
            break;
        }
        int sidx = find_slot_by_addr(&target);
        if (sidx >= 0) {
            bool emit = current_rx_mode() == TD_BLE_HID_RX_ON;
            release_slot_keys((unsigned)sidx, emit);
        }
        ble_addr_t naddr = to_nimble_addr(&target);
        (void)unpair_peer_safe(&naddr);
        portENTER_CRITICAL(&s_mux);
        (void)td_ble_peers_remove(&s_peers, &target);
        portEXIT_CRITICAL(&s_mux);
        save_peers_nvs();
        set_reason("peer forgotten");
        sync_status_snapshot();
        schedule_central();
        break;
    }

    case CMD_SET_RECEIVER: {
        td_ble_hid_rx_mode_t prev, next;
        bool persist_changed = false;
        portENTER_CRITICAL(&s_mux);
        prev = s_status.rx_mode;
        if (td_ble_hid_policy_rx_transition(prev, c->rx_mode, &next)) {
            s_status.rx_mode = next;
            if (next == TD_BLE_HID_RX_ON && !s_peers.receiver_on) {
                s_peers.receiver_on = true;
                persist_changed = true;
            } else if (next == TD_BLE_HID_RX_OFF && s_peers.receiver_on) {
                s_peers.receiver_on = false;
                persist_changed = true;
            }
            s_status.receiver_on_saved = s_peers.receiver_on;
        } else {
            next = prev;
        }
        portEXIT_CRITICAL(&s_mux);

        /* Leaving ON must release any held keys/buttons through the sink. */
        if (prev == TD_BLE_HID_RX_ON && next != TD_BLE_HID_RX_ON) {
            release_all_keys(true);
        }
        if (persist_changed) {
            save_peers_nvs();
        }
        sync_status_snapshot();
        schedule_central();
        break;
    }

    case CMD_SET_LEDS: {
        bool do_write = false;
        portENTER_CRITICAL(&s_mux);
        if (!s_leds_valid || s_last_leds != c->leds) {
            s_last_leds = c->leds;
            s_leds_valid = true;
            s_status.last_leds = s_last_leds;
            do_write = true;
        }
        portEXIT_CRITICAL(&s_mux);
        if (do_write) {
            for (size_t i = 0; i < TD_HOGP_SLOTS; i++) {
                if (s_slots[i].in_use && s_slots[i].ready) {
                    send_leds_to_slot(&s_slots[i], c->leds);
                }
            }
        }
        break;
    }

    case CMD_SCHED:
        schedule_central();
        break;
    }
}

static void work_ev_cb(struct ble_npl_event *ev)
{
    (void)ev;
    hid_cmd_t cmd;
    while (s_cmd_q && xQueueReceive(s_cmd_q, &cmd, 0) == pdTRUE) {
        exec_cmd(&cmd);
    }
}

static esp_err_t post_cmd(const hid_cmd_t *cmd)
{
    if (!s_cmd_q || !s_work_ev_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xQueueSend(s_cmd_q, cmd, 0) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    struct ble_npl_eventq *evq = nimble_port_get_dflt_eventq();
    if (!evq) {
        return ESP_ERR_INVALID_STATE;
    }
    ble_npl_eventq_put(evq, &s_work_ev);
    return ESP_OK;
}

/* ---- Bond-slot eviction callback (ble_hs_cfg.store_status_cb) ----
 * Verified against ble_store.h:230-268, ble_store.c:51-89, ble_store_util.c:445-478,
 * ble_sm.c:1169-1223.
 * Rules:
 *   - Never evict a phone bond on behalf of a HID peer.
 *   - For a phone pairing, use td_ble_peers_pick_evict() to evict only the oldest non-HID bond.
 *   - Otherwise return BLE_HS_ESTORE_CAP. */

static bool collect_bonded_oldest_first(td_ble_addr_t *out, size_t max_n, size_t *count_out)
{
    /* Note: ble_store_util_bonded_peers() iterates ONLY BLE_STORE_OBJ_TYPE_OUR_SEC
     * (ble_store_util.c:130). In LE Secure Connections both OUR_SEC and PEER_SEC are written
     * (ble_sm.c:690-696), so iterating OUR_SEC + PEER_SEC captures every bonded peer in store
     * order (oldest first, as ble_store_config appends new entries at the end). */
    ble_addr_t raw[TD_BLE_MAX_BONDS];
    int n_our = 0;
    *count_out = 0U;
    if (ble_store_util_bonded_peers(raw, &n_our, (int)max_n) == 0) {
        for (int i = 0; i < n_our && *count_out < max_n; i++) {
            td_ble_addr_t a = from_nimble_addr(&raw[i]);
            if (a.type != TD_BLE_ADDR_INVALID) {
                out[(*count_out)++] = a;
            }
        }
    }
    /* Append any PEER_SEC-only entry (defensive). */
    struct ble_store_key_sec key;
    struct ble_store_value_sec val;
    memset(&key, 0, sizeof(key));
    key.peer_addr = *BLE_ADDR_ANY;
    for (uint8_t idx = 0; idx < TD_BLE_MAX_BONDS && *count_out < max_n; idx++) {
        key.idx = idx;
        if (ble_store_read_peer_sec(&key, &val) != 0) {
            break;
        }
        td_ble_addr_t a = from_nimble_addr(&val.peer_addr);
        if (a.type == TD_BLE_ADDR_INVALID) {
            continue;
        }
        bool dup = false;
        for (size_t j = 0; j < *count_out; j++) {
            if (td_ble_addr_equal(&out[j], &a)) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            out[(*count_out)++] = a;
        }
    }
    return true;
}

static bool incoming_event_is_hid(const struct ble_store_status_event *event)
{
    if (event->event_code == BLE_STORE_EVENT_FULL) {
        return td_ble_hid_owns_conn(event->full.conn_handle);
    }
    if (event->event_code == BLE_STORE_EVENT_OVERFLOW && event->overflow.value) {
        td_ble_addr_t addr = {.type = TD_BLE_ADDR_INVALID};
        switch (event->overflow.obj_type) {
        case BLE_STORE_OBJ_TYPE_OUR_SEC:
        case BLE_STORE_OBJ_TYPE_PEER_SEC:
            addr = from_nimble_addr(&event->overflow.value->sec.peer_addr);
            break;
        case BLE_STORE_OBJ_TYPE_CCCD:
            addr = from_nimble_addr(&event->overflow.value->cccd.peer_addr);
            break;
        case BLE_STORE_OBJ_TYPE_CSFC:
            addr = from_nimble_addr(&event->overflow.value->csfc.peer_addr);
            break;
        case BLE_STORE_OBJ_TYPE_PEER_ADDR:
            addr = from_nimble_addr(&event->overflow.value->rpa_rec.peer_addr);
            break;
        default:
            break;
        }
        if (addr.type != TD_BLE_ADDR_INVALID) {
            if (td_ble_hid_is_known_peer(&addr) || find_slot_by_addr(&addr) >= 0) {
                return true;
            }
        }
    }
    return false;
}

static int evict_oldest_non_hid_bond(bool incoming_is_hid, const td_ble_addr_t *skip_addr)
{
    if (incoming_is_hid) {
        return BLE_HS_ESTORE_CAP;
    }
    td_ble_peer_table_t hid_peers;
    portENTER_CRITICAL(&s_mux);
    hid_peers = s_peers;
    portEXIT_CRITICAL(&s_mux);

    td_ble_addr_t bonded[TD_BLE_MAX_BONDS];
    size_t n_bonded = 0U;
    collect_bonded_oldest_first(bonded, TD_BLE_MAX_BONDS, &n_bonded);

    /* Optionally filter out skip_addr (e.g. CCCD overflow for current peer). */
    td_ble_addr_t candidates[TD_BLE_MAX_BONDS];
    size_t n_cand = 0U;
    for (size_t i = 0; i < n_bonded; i++) {
        if (skip_addr && td_ble_addr_equal(&bonded[i], skip_addr)) {
            continue;
        }
        candidates[n_cand++] = bonded[i];
    }

    size_t evict_idx = 0U;
    if (!td_ble_peers_pick_evict(&hid_peers, candidates, n_cand, false, &evict_idx)) {
        return BLE_HS_ESTORE_CAP;
    }
    ble_addr_t victim = to_nimble_addr(&candidates[evict_idx]);
    int before = 0, before_peer = 0, after = 0, after_peer = 0;
    (void)ble_store_util_count(BLE_STORE_OBJ_TYPE_OUR_SEC, &before);
    (void)ble_store_util_count(BLE_STORE_OBJ_TYPE_PEER_SEC, &before_peer);
    int rc = unpair_peer_safe(&victim);
    (void)ble_store_util_count(BLE_STORE_OBJ_TYPE_OUR_SEC, &after);
    (void)ble_store_util_count(BLE_STORE_OBJ_TYPE_PEER_SEC, &after_peer);
    /* ble_store_write() retries after a 0 return, so report room only when a record was really removed. */
    if (rc != 0 || after + after_peer >= before + before_peer) {
        return BLE_HS_ESTORE_CAP;
    }
    return 0;
}

int td_ble_hid_store_status_cb(struct ble_store_status_event *event, void *arg)
{
    (void)arg;
    if (!event) {
        return BLE_HS_ESTORE_CAP;
    }
    bool is_hid = incoming_event_is_hid(event);

    switch (event->event_code) {
    case BLE_STORE_EVENT_FULL: {
        /* Called from ble_sm_chk_store_overflow() BEFORE pairing starts. For a HID pairing when
         * store is full, reject immediately rather than evicting any phone bond; for a phone
         * pairing, allow proceeding (or evict an old phone bond if overflow actually hits). */
        if (is_hid) {
            return BLE_HS_ESTORE_CAP;
        }
        td_ble_addr_t cur = {.type = TD_BLE_ADDR_INVALID};
        struct ble_gap_conn_desc desc;
        if (ble_gap_conn_find(event->full.conn_handle, &desc) == 0) {
            cur = from_nimble_addr(&desc.peer_id_addr);
        }
        return evict_oldest_non_hid_bond(false, cur.type == TD_BLE_ADDR_INVALID ? NULL : &cur);
    }

    case BLE_STORE_EVENT_OVERFLOW:
        switch (event->overflow.obj_type) {
        case BLE_STORE_OBJ_TYPE_OUR_SEC:
        case BLE_STORE_OBJ_TYPE_PEER_SEC: {
            /* Never evict the old record of the peer being written (it is replaced by this write). */
            td_ble_addr_t cur = from_nimble_addr(&event->overflow.value->sec.peer_addr);
            return evict_oldest_non_hid_bond(is_hid, &cur);
        }
        case BLE_STORE_OBJ_TYPE_PEER_ADDR: {
            td_ble_addr_t cur = from_nimble_addr(&event->overflow.value->rpa_rec.peer_addr);
            return evict_oldest_non_hid_bond(is_hid, &cur);
        }
        case BLE_STORE_OBJ_TYPE_CCCD: {
            td_ble_addr_t cur = from_nimble_addr(&event->overflow.value->cccd.peer_addr);
            return evict_oldest_non_hid_bond(is_hid, &cur);
        }
        case BLE_STORE_OBJ_TYPE_CSFC: {
            td_ble_addr_t cur = from_nimble_addr(&event->overflow.value->csfc.peer_addr);
            return evict_oldest_non_hid_bond(is_hid, &cur);
        }
        default:
            return BLE_HS_ESTORE_CAP;
        }

    default:
        return BLE_HS_ESTORE_CAP;
    }
}

/* ---- Internal hooks called by td_ble.c ---- */

esp_err_t td_ble_hid_init(bool nvs_persistent)
{
    memset(s_slots, 0, sizeof(s_slots));
    td_hogp_mixer_init(&s_mixer);
    td_ble_scan_init(&s_scan);
    memset(&s_status, 0, sizeof(s_status));
    s_persistent = nvs_persistent;
    s_status.persistent = nvs_persistent;
    s_synced = false;
    s_user_scan_wanted = false;
    s_user_scan_running = false;
    s_auto_scan_running = false;
    s_connecting = false;
    s_connecting_is_pair = false;
    s_map_owner_slot = -1;
    s_leds_valid = false;
    s_last_leds = 0U;
    s_adv_resume_needed = false;

    s_cmd_q = xQueueCreate(CMD_QUEUE_DEPTH, sizeof(hid_cmd_t));
    if (!s_cmd_q) {
        return ESP_ERR_NO_MEM;
    }
    ble_npl_event_init(&s_work_ev, work_ev_cb, NULL);
    ble_npl_event_init(&s_adv_resume_ev, adv_resume_cb, NULL);
    s_work_ev_inited = true;

    load_peers_nvs();
    portENTER_CRITICAL(&s_mux);
    s_status.started = true;
    portEXIT_CRITICAL(&s_mux);
    return ESP_OK;
}

void td_ble_hid_on_sync(uint8_t own_addr_type)
{
    s_own_addr_type = own_addr_type;
    s_synced = true;
    sync_status_snapshot();
    schedule_central();
}

bool td_ble_hid_is_known_peer(const td_ble_addr_t *addr)
{
    if (!addr) {
        return false;
    }
    portENTER_CRITICAL(&s_mux);
    bool found = td_ble_peers_find(&s_peers, addr) >= 0;
    portEXIT_CRITICAL(&s_mux);
    return found;
}

bool td_ble_hid_owns_conn(uint16_t conn_handle)
{
    /* Host task only (called from store_status_cb and td_ble.c GAP path). */
    return find_slot_by_conn(conn_handle) >= 0;
}

void td_ble_hid_unpair_raw(uint8_t addr_type, const uint8_t addr_val[6])
{
    if (!addr_val) {
        return;
    }
    uint8_t norm = td_ble_addr_norm_type(addr_type);
    if (norm == TD_BLE_ADDR_INVALID) {
        return;
    }
    ble_addr_t addr;
    addr.type = norm == TD_BLE_ADDR_RANDOM ? BLE_ADDR_RANDOM : BLE_ADDR_PUBLIC;
    memcpy(addr.val, addr_val, sizeof(addr.val));
    (void)unpair_peer_safe(&addr);
}

/* ---- Public API ---- */

void td_ble_hid_set_sink(td_ble_hid_sink_fn fn, void *ctx)
{
    portENTER_CRITICAL(&s_mux);
    s_sink_fn = fn;
    s_sink_ctx = ctx;
    portEXIT_CRITICAL(&s_mux);
}

void td_ble_hid_status(td_ble_hid_status_t *out)
{
    if (!out) {
        return;
    }
    portENTER_CRITICAL(&s_mux);
    *out = s_status;
    portEXIT_CRITICAL(&s_mux);
}

void td_ble_hid_peers(td_ble_peer_table_t *out, bool online[TD_BLE_HID_PEERS_MAX])
{
    if (!out) {
        return;
    }
    portENTER_CRITICAL(&s_mux);
    *out = s_peers;
    td_ble_hid_slot_status_t slots[TD_HOGP_SLOTS];
    memcpy(slots, s_status.slots, sizeof(slots));
    portEXIT_CRITICAL(&s_mux);

    if (online) {
        for (size_t i = 0; i < TD_BLE_HID_PEERS_MAX; i++) {
            online[i] = false;
            if (i < out->count) {
                for (size_t s = 0; s < TD_HOGP_SLOTS; s++) {
                    if (slots[s].connected && td_ble_addr_equal(&slots[s].addr, &out->peers[i].addr)) {
                        online[i] = true;
                        break;
                    }
                }
            }
        }
    }
}

void td_ble_hid_scan_results(td_ble_scan_list_t *out)
{
    if (!out) {
        return;
    }
    portENTER_CRITICAL(&s_mux);
    *out = s_scan;
    portEXIT_CRITICAL(&s_mux);
}

esp_err_t td_ble_hid_scan_start(void)
{
    portENTER_CRITICAL(&s_mux);
    bool started = s_status.started;
    bool pairing = s_status.pairing_active;
    portEXIT_CRITICAL(&s_mux);
    if (!started || pairing) {
        return ESP_ERR_INVALID_STATE;
    }
    hid_cmd_t cmd = {.kind = CMD_SCAN_START};
    return post_cmd(&cmd);
}

esp_err_t td_ble_hid_scan_stop(void)
{
    hid_cmd_t cmd = {.kind = CMD_SCAN_STOP};
    return post_cmd(&cmd);
}

esp_err_t td_ble_hid_pair(const td_ble_addr_t *addr)
{
    if (!addr) {
        return ESP_ERR_INVALID_ARG;
    }
    portENTER_CRITICAL(&s_mux);
    bool started = s_status.started;
    bool busy = s_status.pairing_active;
    uint8_t conn_cnt = s_status.connected_count;
    int pidx = (addr->type != TD_BLE_ADDR_INVALID) ? td_ble_peers_find(&s_peers, addr) : -1;
    bool table_full = (pidx < 0 && s_peers.count >= TD_BLE_HID_PEERS_MAX);
    portEXIT_CRITICAL(&s_mux);

    if (!started || busy || conn_cnt >= TD_HOGP_SLOTS) {
        return ESP_ERR_INVALID_STATE;
    }
    if (table_full) {
        return ESP_ERR_NO_MEM;
    }
    hid_cmd_t cmd = {.kind = CMD_PAIR, .addr = *addr};
    if (cmd.addr.type != TD_BLE_ADDR_INVALID) {
        cmd.addr.type = td_ble_addr_norm_type(cmd.addr.type);
        if (cmd.addr.type == TD_BLE_ADDR_INVALID) {
            return ESP_ERR_INVALID_ARG;
        }
    }
    return post_cmd(&cmd);
}

esp_err_t td_ble_hid_pair_cancel(void)
{
    hid_cmd_t cmd = {.kind = CMD_PAIR_CANCEL};
    return post_cmd(&cmd);
}

esp_err_t td_ble_hid_connect(const td_ble_addr_t *addr)
{
    if (!addr) {
        return ESP_ERR_INVALID_ARG;
    }
    td_ble_addr_t clean = *addr;
    if (clean.type != TD_BLE_ADDR_INVALID) {
        clean.type = td_ble_addr_norm_type(clean.type);
        if (clean.type == TD_BLE_ADDR_INVALID) {
            return ESP_ERR_INVALID_ARG;
        }
    }
    portENTER_CRITICAL(&s_mux);
    bool started = s_status.started;
    bool pairing = s_status.pairing_active;
    uint8_t conn_cnt = s_status.connected_count;
    int pidx = -1;
    if (clean.type != TD_BLE_ADDR_INVALID) {
        pidx = td_ble_peers_find(&s_peers, &clean);
    } else {
        for (uint8_t i = 0; i < s_peers.count; i++) {
            if (memcmp(s_peers.peers[i].addr.val, clean.val, sizeof(clean.val)) == 0) {
                pidx = (int)i;
                clean = s_peers.peers[i].addr;
                break;
            }
        }
    }
    bool already_conn = false;
    if (pidx >= 0) {
        for (size_t i = 0; i < TD_HOGP_SLOTS; i++) {
            if (s_status.slots[i].connected && td_ble_addr_equal(&s_status.slots[i].addr, &clean)) {
                already_conn = true;
                break;
            }
        }
    }
    portEXIT_CRITICAL(&s_mux);

    if (!started) {
        return ESP_ERR_INVALID_STATE;
    }
    if (pidx < 0) {
        return ESP_ERR_NOT_FOUND;
    }
    if (already_conn || pairing || conn_cnt >= TD_HOGP_SLOTS) {
        return ESP_ERR_INVALID_STATE;
    }
    hid_cmd_t cmd = {.kind = CMD_CONNECT, .addr = clean};
    return post_cmd(&cmd);
}

esp_err_t td_ble_hid_disconnect(const td_ble_addr_t *addr)
{
    portENTER_CRITICAL(&s_mux);
    bool started = s_status.started;
    if (!started) {
        portEXIT_CRITICAL(&s_mux);
        return ESP_ERR_INVALID_STATE;
    }
    if (!addr) {
        portEXIT_CRITICAL(&s_mux);
        hid_cmd_t cmd = {.kind = CMD_DISCONNECT, .all = true};
        return post_cmd(&cmd);
    }
    td_ble_addr_t clean = *addr;
    if (clean.type != TD_BLE_ADDR_INVALID) {
        clean.type = td_ble_addr_norm_type(clean.type);
        if (clean.type == TD_BLE_ADDR_INVALID) {
            portEXIT_CRITICAL(&s_mux);
            return ESP_ERR_INVALID_ARG;
        }
    }
    bool found = false;
    for (size_t i = 0; i < TD_HOGP_SLOTS; i++) {
        if (!s_status.slots[i].connected) {
            continue;
        }
        bool match = (clean.type != TD_BLE_ADDR_INVALID)
            ? td_ble_addr_equal(&s_status.slots[i].addr, &clean)
            : (memcmp(s_status.slots[i].addr.val, clean.val, sizeof(clean.val)) == 0);
        if (match) {
            clean = s_status.slots[i].addr;
            found = true;
            break;
        }
    }
    portEXIT_CRITICAL(&s_mux);
    if (!found) {
        return ESP_ERR_NOT_FOUND;
    }
    hid_cmd_t cmd = {.kind = CMD_DISCONNECT, .addr = clean, .all = false};
    return post_cmd(&cmd);
}

esp_err_t td_ble_hid_forget(const td_ble_addr_t *addr)
{
    if (!addr) {
        return ESP_ERR_INVALID_ARG;
    }
    td_ble_addr_t clean = *addr;
    if (clean.type != TD_BLE_ADDR_INVALID) {
        clean.type = td_ble_addr_norm_type(clean.type);
        if (clean.type == TD_BLE_ADDR_INVALID) {
            return ESP_ERR_INVALID_ARG;
        }
    }
    portENTER_CRITICAL(&s_mux);
    int idx = -1;
    if (clean.type != TD_BLE_ADDR_INVALID) {
        idx = td_ble_peers_find(&s_peers, &clean);
    } else {
        for (uint8_t i = 0; i < s_peers.count; i++) {
            if (memcmp(s_peers.peers[i].addr.val, clean.val, sizeof(clean.val)) == 0) {
                idx = (int)i;
                clean = s_peers.peers[i].addr;
                break;
            }
        }
    }
    portEXIT_CRITICAL(&s_mux);
    if (idx < 0) {
        return ESP_ERR_NOT_FOUND;
    }
    hid_cmd_t cmd = {.kind = CMD_FORGET, .addr = clean};
    return post_cmd(&cmd);
}

esp_err_t td_ble_hid_set_receiver(td_ble_hid_rx_mode_t mode)
{
    portENTER_CRITICAL(&s_mux);
    bool started = s_status.started;
    td_ble_hid_rx_mode_t cur = s_status.rx_mode;
    portEXIT_CRITICAL(&s_mux);
    if (!started) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!td_ble_hid_policy_rx_transition(cur, mode, NULL)) {
        return ESP_ERR_INVALID_STATE;
    }
    hid_cmd_t cmd = {.kind = CMD_SET_RECEIVER, .rx_mode = mode};
    return post_cmd(&cmd);
}

void td_ble_hid_pause(void)
{
    portENTER_CRITICAL(&s_mux);
    bool started = s_status.started;
    td_ble_hid_rx_mode_t cur = s_status.rx_mode;
    portEXIT_CRITICAL(&s_mux);
    if (!started || cur == TD_BLE_HID_RX_OFF) {
        return;
    }
    hid_cmd_t cmd = {.kind = CMD_SET_RECEIVER, .rx_mode = TD_BLE_HID_RX_PAUSED};
    (void)post_cmd(&cmd);
}

esp_err_t td_ble_hid_set_leds(uint8_t leds)
{
    leds &= 0x1FU;  /* 5 standard USB HID keyboard LEDs (HID 1.11 Appendix B.1) */
    portENTER_CRITICAL(&s_mux);
    bool started = s_status.started;
    bool valid = s_leds_valid;
    uint8_t last = s_last_leds;
    bool have_ready = s_status.ready_count > 0U;
    if (started && !valid && !have_ready && leds == 0U) {
        s_leds_valid = true;
        s_last_leds = 0U;
        s_status.last_leds = 0U;
        valid = true;
        last = 0U;
    }
    portEXIT_CRITICAL(&s_mux);
    if (!started) {
        return ESP_ERR_INVALID_STATE;
    }
    if (valid && last == leds) {
        return ESP_OK;
    }
    hid_cmd_t cmd = {.kind = CMD_SET_LEDS, .leds = leds};
    return post_cmd(&cmd);
}
