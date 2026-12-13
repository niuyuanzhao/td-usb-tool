#include "td_ble.h"
#include "td_ble_frame.h"
#include "td_ble_hid.h"
#include "td_ble_hid_policy.h"
#include <string.h>
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "os/os_mbuf.h"
#include "sdkconfig.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

/* Service 7d2a0001-5c3e-4f1b-9a0e-3b6f5d8c1e20; rx ...0002..., tx ...0003... (little-endian bytes below).
 * The loader page filters on the service UUID; keep web/loader.html in step. */
#define TD_UUID(n) BLE_UUID128_INIT(0x20, 0x1e, 0x8c, 0x5d, 0x6f, 0x3b, 0x0e, 0x9a, \
                                    0x1b, 0x4f, 0x3e, 0x5c, (n), 0x00, 0x2a, 0x7d)
static const ble_uuid128_t s_svc_uuid = TD_UUID(0x01), s_rx_uuid = TD_UUID(0x02), s_tx_uuid = TD_UUID(0x03);

typedef struct { uint32_t session; char text[TD_BLE_LINE_MAX]; } line_t;
static QueueHandle_t s_commands, s_replies;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static td_ble_status_t s_status;    /* s_mux */
static uint32_t s_session = 1;      /* s_mux; advanced on every connect and disconnect */
static uint16_t s_conn = BLE_HS_CONN_HANDLE_NONE;  /* s_mux */
static uint16_t s_tx_handle;
static uint8_t s_addr_type;
static bool s_adv_hold;             /* NimBLE host task only: a HID unpair is in progress (td_ble_phone_adv_hold) */
static bool s_conn_upd_sent;        /* NimBLE host task only: connection parameter update requested on current link */
static td_ble_rx_t s_rx;            /* NimBLE host task only */
static void (*s_disconnect_hook)(void);  /* set before start */

static void advertise(void);

static void set_flag(bool *field, bool value)
{
    portENTER_CRITICAL(&s_mux);
    *field = value;
    portEXIT_CRITICAL(&s_mux);
}
static void count(uint32_t *field)
{
    portENTER_CRITICAL(&s_mux);
    (*field)++;
    portEXIT_CRITICAL(&s_mux);
}
static void emit_command(const char *text, void *ctx)
{
    line_t line;
    line.session = *(const uint32_t *)ctx;
    strlcpy(line.text, text, sizeof(line.text));
    if (xQueueSend(s_commands, &line, 0) == pdTRUE) { count(&s_status.commands); }
    else { count(&s_status.rx_overflow); }
}
static int rx_access(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)attr; (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) { return BLE_ATT_ERR_UNLIKELY; }
    uint8_t data[512];
    uint16_t n = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, data, sizeof(data), &n)) { return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN; }
    portENTER_CRITICAL(&s_mux);
    uint32_t session = s_session;
    bool current = conn == s_conn;
    portEXIT_CRITICAL(&s_mux);
    if (!current) { return BLE_ATT_ERR_UNLIKELY; }
    td_ble_rx_feed(&s_rx, data, n, emit_command, &session);
    portENTER_CRITICAL(&s_mux);
    s_status.rx_overflow += s_rx.overflow;
    s_rx.overflow = 0;
    portEXIT_CRITICAL(&s_mux);
    return 0;
}
static int tx_access(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn; (void)attr; (void)ctxt; (void)arg;
    return BLE_ATT_ERR_READ_NOT_PERMITTED;  /* notify only */
}
static const struct ble_gatt_svc_def s_services[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &s_svc_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            {.uuid = &s_rx_uuid.u, .access_cb = rx_access,
             .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC | BLE_GATT_CHR_F_WRITE_AUTHEN},
            {.uuid = &s_tx_uuid.u, .access_cb = tx_access, .val_handle = &s_tx_handle,
             .flags = BLE_GATT_CHR_F_NOTIFY},
            {0},
        },
    },
    {0},
};

static void record_conn_params(uint16_t conn)
{
    struct ble_gap_conn_desc desc;
    if (ble_gap_conn_find(conn, &desc)) { return; }
    portENTER_CRITICAL(&s_mux);
    s_status.conn_itvl = desc.conn_itvl;
    s_status.conn_latency = desc.conn_latency;
    s_status.conn_timeout = desc.supervision_timeout;
    portEXIT_CRITICAL(&s_mux);
}
static void refresh_security(uint16_t conn)
{
    struct ble_gap_conn_desc desc;
    if (ble_gap_conn_find(conn, &desc)) { return; }
    int bonds = -1;
    ble_store_util_count(BLE_STORE_OBJ_TYPE_OUR_SEC, &bonds);
    portENTER_CRITICAL(&s_mux);
    s_status.encrypted = desc.sec_state.encrypted;
    s_status.authenticated = desc.sec_state.authenticated;
    s_status.bonded = desc.sec_state.bonded;
    s_status.passkey_active = false;
    s_status.bonds = bonds;
    s_status.conn_itvl = desc.conn_itvl;
    s_status.conn_latency = desc.conn_latency;
    s_status.conn_timeout = desc.supervision_timeout;
    portEXIT_CRITICAL(&s_mux);
}
/* Software enforcement of phone peripheral link security (Bluetooth Core Vol 3 Part H LE SC):
 * Require encrypted + key_size >= 16 + sc == 1 + authenticated == 1 in stored OUR_SEC.
 * Rejects Just Works (NoIO) devices that would otherwise bond and occupy a bond slot. */
static void enforce_phone_security(uint16_t conn, int enc_status)
{
    if (enc_status != 0) {
        return;
    }
    struct ble_gap_conn_desc desc;
    if (ble_gap_conn_find(conn, &desc) != 0) {
        return;
    }
    struct ble_store_key_sec key = {0};
    struct ble_store_value_sec val = {0};
    key.peer_addr = desc.peer_id_addr;
    bool have_our = (ble_store_read_our_sec(&key, &val) == 0);
    bool have_any = have_our || (ble_store_read_peer_sec(&key, &val) == 0);

    td_ble_sec_check_t chk = {
        .known_bond = have_any || (desc.sec_state.bonded != 0U),
        .pairing_requested = false,
        .sc = have_our && (val.sc != 0U),
        .authenticated = (desc.sec_state.authenticated != 0U) && (!have_our || val.authenticated != 0U),
        .encrypted = desc.sec_state.encrypted != 0U,
        .key_size = desc.sec_state.key_size,
    };
    td_ble_sec_action_t act = td_ble_hid_policy_check_phone(&chk);
    if (act == TD_BLE_SEC_ACCEPT) {
        /* Apple Accessory Design Guidelines R32 Update 1 §57.6 (supervision timeout 6..18 s; Interval Min 15 ms
         * multiple, Interval Max >= Min + 15 ms, Interval Max * (latency + 1) <= 6 s, timeout > 3 * that) and BLE
         * Core 5.3 Vol 6 Part B §5.1.1 (Connection Update). 6.0 s also sits inside the older 2..6 s range. Requested
         * when the central connects with a tight timeout (e.g. macOS default 720 ms -> occasional 520 drops). */
        if (!s_conn_upd_sent && desc.supervision_timeout < 200U) {
            s_conn_upd_sent = true;
            struct ble_gap_upd_params upd = {
                .itvl_min = 12,
                .itvl_max = 24,
                .latency = 0,
                .supervision_timeout = 600,
                .min_ce_len = 0,
                .max_ce_len = 0,
            };
            (void)ble_gap_update_params(conn, &upd);
        }
        return;
    }
    if (act == TD_BLE_SEC_DELETE_BOND_AND_TERMINATE) {
        /* Never delete a registered HID peer from the phone handler. */
        td_ble_addr_t pa = {.type = td_ble_addr_norm_type(desc.peer_id_addr.type)};
        memcpy(pa.val, desc.peer_id_addr.val, sizeof(pa.val));
        if (!td_ble_hid_is_known_peer(&pa)) {
            td_ble_hid_unpair_raw(desc.peer_id_addr.type, desc.peer_id_addr.val);
        }
    }
    (void)ble_gap_terminate(conn, BLE_ERR_AUTH_FAIL);
}
static int gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status) { advertise(); return 0; }
        /* A bonded central encrypts at once, and NimBLE can deliver ENC_CHANGE and the RESTORE subscribe event
         * (stored CCCD) before this event. So connect must not clear security or subscription state: that is
         * cleared on disconnect only. Clearing it here dropped every reply ("unsubscribed") in 3 of 5 rounds. */
        s_conn_upd_sent = false;
        portENTER_CRITICAL(&s_mux);
        s_conn = event->connect.conn_handle;
        if (!++s_session) { ++s_session; }
        s_status.connects++;
        s_status.connected = true;
        s_status.advertising = false;
        if (!s_status.mtu) { s_status.mtu = BLE_ATT_MTU_DFLT; }
        portEXIT_CRITICAL(&s_mux);
        td_ble_rx_reset(&s_rx);
        refresh_security(event->connect.conn_handle);  // already encrypted if ENC_CHANGE came first
        return 0;
    case BLE_GAP_EVENT_DISCONNECT:
        s_conn_upd_sent = false;
        portENTER_CRITICAL(&s_mux);
        s_conn = BLE_HS_CONN_HANDLE_NONE;
        if (!++s_session) { ++s_session; }
        s_status.disconnects++;
        s_status.last_disconnect_reason = event->disconnect.reason;
        s_status.connected = s_status.subscribed = s_status.encrypted = s_status.authenticated = false;
        s_status.bonded = s_status.passkey_active = false;
        s_status.mtu = 0;  // the next connection's MTU event (or connect's default) sets it
        portEXIT_CRITICAL(&s_mux);
        td_ble_rx_reset(&s_rx);
        if (s_disconnect_hook) { s_disconnect_hook(); }
        advertise();
        return 0;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        if (!td_ble_phone_is_connected()) { advertise(); }
        return 0;
    case BLE_GAP_EVENT_ENC_CHANGE:
        portENTER_CRITICAL(&s_mux);
        s_status.enc_changes++;
        s_status.last_enc_status = event->enc_change.status;
        portEXIT_CRITICAL(&s_mux);
        refresh_security(event->enc_change.conn_handle);
        enforce_phone_security(event->enc_change.conn_handle, event->enc_change.status);
        return 0;
    case BLE_GAP_EVENT_SUBSCRIBE:
        if (event->subscribe.attr_handle == s_tx_handle) {
            portENTER_CRITICAL(&s_mux);
            s_status.subscribe_events++;
            s_status.last_subscribe_reason = event->subscribe.reason;
            s_status.last_subscribe_cur = event->subscribe.cur_notify;
            s_status.subscribed = event->subscribe.cur_notify;
            portEXIT_CRITICAL(&s_mux);
        }
        return 0;
    case BLE_GAP_EVENT_MTU:
        portENTER_CRITICAL(&s_mux);
        s_status.mtu = event->mtu.value;
        portEXIT_CRITICAL(&s_mux);
        return 0;
    case BLE_GAP_EVENT_CONN_UPDATE:
        if (!event->conn_update.status) { record_conn_params(event->conn_update.conn_handle); }
        return 0;
    case BLE_GAP_EVENT_PASSKEY_ACTION: {
        struct ble_sm_io io = {.action = event->passkey.params.action};
        if (io.action == BLE_SM_IOACT_DISP) {
            io.passkey = esp_random() % 1000000;
            portENTER_CRITICAL(&s_mux);
            s_status.passkey = io.passkey;
            s_status.passkey_active = true;
            portEXIT_CRITICAL(&s_mux);
        } else if (io.action == BLE_SM_IOACT_NUMCMP) {
            io.numcmp_accept = 0;  /* display-only: never confirm a number we cannot show a choice for */
        } else {
            /* Display-only cannot supply INPUT or OOB data; never inject passkey 0. */
            (void)ble_gap_terminate(event->passkey.conn_handle, BLE_ERR_AUTH_FAIL);
            return 0;
        }
        ble_sm_inject_io(event->passkey.conn_handle, &io);
        return 0;
    }
    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        /* The phone forgot its bond ("Forget This Device"): drop ours and pair again with a new passkey.
         * Never drop a registered HID peer bond from the peripheral path. */
        struct ble_gap_conn_desc desc;
        if (!ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc)) {
            td_ble_addr_t pa = {.type = td_ble_addr_norm_type(desc.peer_id_addr.type)};
            memcpy(pa.val, desc.peer_id_addr.val, sizeof(pa.val));
            if (td_ble_hid_is_known_peer(&pa)) {
                return BLE_GAP_REPEAT_PAIRING_IGNORE;
            }
            ble_store_util_delete_peer(&desc.peer_id_addr);
        }
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }
    default:
        return 0;
    }
}
static void advertise(void)
{
    if (s_adv_hold || td_ble_phone_is_connected()) { set_flag(&s_status.advertising, false); return; }
    struct ble_hs_adv_fields adv = {0}, rsp = {0};
    adv.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    adv.uuids128 = (ble_uuid128_t *)&s_svc_uuid;
    adv.num_uuids128 = 1;
    adv.uuids128_is_complete = 1;
    const char *name = ble_svc_gap_device_name();
    rsp.name = (const uint8_t *)name;
    rsp.name_len = strlen(name);
    rsp.name_is_complete = 1;
    struct ble_gap_adv_params params = {.conn_mode = BLE_GAP_CONN_MODE_UND, .disc_mode = BLE_GAP_DISC_MODE_GEN,
                                        .itvl_min = BLE_GAP_ADV_FAST_INTERVAL2_MIN,
                                        .itvl_max = BLE_GAP_ADV_FAST_INTERVAL2_MAX};
    bool ok = !ble_gap_adv_set_fields(&adv) && !ble_gap_adv_rsp_set_fields(&rsp) &&
              !ble_gap_adv_start(s_addr_type, NULL, BLE_HS_FOREVER, &params, gap_event, NULL);
    set_flag(&s_status.advertising, ok);
}
bool td_ble_phone_is_connected(void)
{
    portENTER_CRITICAL(&s_mux);
    bool conn = s_status.connected;
    portEXIT_CRITICAL(&s_mux);
    return conn;
}
void td_ble_phone_adv_hold(bool hold)
{
    s_adv_hold = hold;
}
void td_ble_phone_adv_resume(void)
{
    if (!s_adv_hold && !td_ble_phone_is_connected() && !ble_gap_adv_active()) {
        advertise();
    }
}
static void on_sync(void)
{
    if (ble_hs_util_ensure_addr(0) || ble_hs_id_infer_auto(0, &s_addr_type)) { return; }
    int bonds = -1;
    ble_store_util_count(BLE_STORE_OBJ_TYPE_OUR_SEC, &bonds);
    portENTER_CRITICAL(&s_mux);
    s_status.bonds = bonds;
    portEXIT_CRITICAL(&s_mux);
    advertise();
    td_ble_hid_on_sync(s_addr_type);
}
static void host_task(void *unused)
{
    (void)unused;
    nimble_port_run();
    nimble_port_freertos_deinit();
}
static uint32_t *drop_reason_locked(uint32_t session)
{
    return session != s_session  ? &s_status.drop_stale
         : !s_status.connected   ? &s_status.drop_link
         : !s_status.subscribed  ? &s_status.drop_unsubscribed : NULL;
}
#define TX_WAIT_TRIES 200      /* 10 ms each: at most about 2 s of waiting for msys_1 before a piece is given up */
#define TX_WAIT_MS 10
static void send_line(uint16_t conn, uint16_t mtu, const line_t *line)
{
    uint8_t data[TD_BLE_LINE_MAX + 1];
    size_t len = strlcpy((char *)data, line->text, TD_BLE_LINE_MAX);
    data[len++] = '\n';
    size_t payload = mtu > 3 ? mtu - 3u : 20u;
    const uint8_t *piece;
    size_t n;
    for (size_t i = 0; (n = td_ble_tx_piece(data, len, payload, i, &piece)); i++) {
        for (int tries = 0;; tries++) {
            portENTER_CRITICAL(&s_mux);
            uint32_t *why = drop_reason_locked(line->session);
            if (why) { (*why)++; s_status.tx_dropped++; }
            portEXIT_CRITICAL(&s_mux);
            if (why) { return; }  /* the connection ended mid-line: the rest of the line is dropped, counted once */

            int rc = BLE_HS_ENOMEM;
            int used = os_msys_count() - os_msys_num_free();  /* all msys pools; msys_2 is idle */
            if (td_ble_tx_has_headroom(CONFIG_BT_NIMBLE_MSYS_1_BLOCK_COUNT, used)) {
                struct os_mbuf *om = ble_hs_mbuf_from_flat(piece, n);
                rc = om ? ble_gatts_notify_custom(conn, s_tx_handle, om) : BLE_HS_ENOMEM;
            }
            if (!rc) { break; }
            if (rc == BLE_HS_ENOMEM && tries < TX_WAIT_TRIES) {
                portENTER_CRITICAL(&s_mux);
                s_status.tx_waits++;
                if ((uint32_t)tries + 1 > s_status.tx_wait_max) { s_status.tx_wait_max = (uint32_t)tries + 1; }
                portEXIT_CRITICAL(&s_mux);
                vTaskDelay(pdMS_TO_TICKS(TX_WAIT_MS));  /* host buffers drain as the link sends */
                continue;
            }
            portENTER_CRITICAL(&s_mux);
            why = drop_reason_locked(line->session);
            if (why) { (*why)++; }
            s_status.tx_dropped++;
            s_status.tx_last_rc = rc;
            if (rc == BLE_HS_ENOMEM) { s_status.tx_giveups++; }
            else if (rc == BLE_HS_ETIMEOUT_HCI) { s_status.tx_timeouts++; }
            else { s_status.tx_errors++; }
            portEXIT_CRITICAL(&s_mux);
            return;
        }
    }
}
static void tx_task(void *unused)
{
    (void)unused;
    line_t line;
    for (;;) {
        xQueueReceive(s_replies, &line, portMAX_DELAY);
        portENTER_CRITICAL(&s_mux);
        uint32_t *why = drop_reason_locked(line.session);
        if (why) { (*why)++; s_status.tx_dropped++; }
        uint16_t conn = s_conn, mtu = s_status.mtu;
        portEXIT_CRITICAL(&s_mux);
        if (!why) { send_line(conn, mtu, &line); }
    }
}
/* Name suffix and persistence: NVS namespace "tdongle". Without usable NVS, a fresh name each boot. */
static void choose_name(void)
{
    static const char alphabet[] = "abcdefghjkmnpqrstuvwxyz23456789";
    char suffix[5] = "";
    nvs_handle_t nvs;
    bool stored = false;
    if (s_status.persistent && !nvs_open("tdongle", NVS_READWRITE, &nvs)) {
        size_t n = sizeof(suffix);
        stored = !nvs_get_str(nvs, "ble_suffix", suffix, &n) && strlen(suffix) == 4;
        if (!stored) {
            for (int i = 0; i < 4; i++) { suffix[i] = alphabet[esp_random() % (sizeof(alphabet) - 1)]; }
            suffix[4] = 0;
            stored = !nvs_set_str(nvs, "ble_suffix", suffix) && !nvs_commit(nvs);
        }
        nvs_close(nvs);
    }
    if (strlen(suffix) != 4) {
        for (int i = 0; i < 4; i++) { suffix[i] = alphabet[esp_random() % (sizeof(alphabet) - 1)]; }
        suffix[4] = 0;
    }
    snprintf(s_status.name, sizeof(s_status.name), "TDongle-%s", suffix);
}
void ble_store_config_init(void);
esp_err_t td_ble_start(void)
{
    if (s_status.started) { return ESP_ERR_INVALID_STATE; }
    s_commands = xQueueCreate(4, sizeof(line_t));
    s_replies = xQueueCreate(8, sizeof(line_t));
    if (!s_commands || !s_replies) { return ESP_ERR_NO_MEM; }
    /* Never erase: the partition may still hold factory data. Without NVS, bonds last until power-off. */
    s_status.persistent = nvs_flash_init() == ESP_OK;
    s_status.bonds = -1;
    choose_name();
    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) { return err; }
    err = td_ble_hid_init(s_status.persistent);
    if (err != ESP_OK) { return err; }
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.store_status_cb = td_ble_hid_store_status_cb;
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_DISPLAY_ONLY;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 1;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_svc_gap_init();
    ble_svc_gatt_init();
    if (ble_gatts_count_cfg(s_services) || ble_gatts_add_svcs(s_services) ||
        ble_svc_gap_device_name_set(s_status.name)) {
        return ESP_FAIL;
    }
    ble_store_config_init();
    TaskHandle_t tx;
    if (xTaskCreatePinnedToCore(tx_task, "td_ble_tx", 3072, NULL, 4, &tx, 1) != pdPASS) { return ESP_ERR_NO_MEM; }
    nimble_port_freertos_init(host_task);
    s_status.started = true;
    return ESP_OK;
}
void td_ble_set_disconnect_hook(void (*hook)(void)) { s_disconnect_hook = hook; }
void td_ble_status(td_ble_status_t *out)
{
    portENTER_CRITICAL(&s_mux);
    *out = s_status;
    portEXIT_CRITICAL(&s_mux);
}
bool td_ble_command(char *out, size_t n, uint32_t wait_ms, uint32_t *session)
{
    line_t line;
    if (!s_commands || !out || !n || !session ||
        xQueueReceive(s_commands, &line, pdMS_TO_TICKS(wait_ms)) != pdTRUE) { return false; }
    portENTER_CRITICAL(&s_mux);
    bool current = line.session == s_session && s_status.connected;
    portEXIT_CRITICAL(&s_mux);
    if (!current) { return false; }
    strlcpy(out, line.text, n);
    *session = line.session;
    return true;
}
esp_err_t td_ble_reply(const char *line, uint32_t wait_ms, uint32_t session)
{
    if (!s_replies || !line || strlen(line) >= TD_BLE_LINE_MAX) { return ESP_ERR_INVALID_ARG; }
    portENTER_CRITICAL(&s_mux);
    uint32_t *why = drop_reason_locked(session);
    if (why) { (*why)++; s_status.tx_dropped++; }
    portEXIT_CRITICAL(&s_mux);
    if (why) { return ESP_ERR_INVALID_STATE; }
    line_t reply = {.session = session};
    strlcpy(reply.text, line, sizeof(reply.text));
    if (xQueueSend(s_replies, &reply, pdMS_TO_TICKS(wait_ms)) == pdTRUE) { return ESP_OK; }
    portENTER_CRITICAL(&s_mux);
    why = drop_reason_locked(session);
    if (why) { (*why)++; }
    s_status.tx_dropped++;
    portEXIT_CRITICAL(&s_mux);
    return why ? ESP_ERR_INVALID_STATE : ESP_ERR_TIMEOUT;
}
