/* The HID producer: one task pinned to core 1 steps a script run, a phone live session's actions, or forwarded BLE HID
 * receiver reports on a millisecond clock and submits each report to td_usb_hid (core 0 sends it). One activation at a
 * time: a script run, a live session, or the BLE HID receiver.
 *
 * Script run: the command task reads and compiles the whole script, then hid_runner_run opens the gate and hands the
 * operations over. Each report is submitted once the gate is checked open; a full queue (ESP_ERR_TIMEOUT) keeps the
 * report and submits it again before stepping on, so a release is never lost. Once the gate closes (any stop) the run
 * is abandoned, any report not yet submitted is discarded, and the stop's reason is the result. Once the last report
 * is accepted the task stops with TD_HID_STOP_FINISHED, which keeps the queued reports and appends the releases.
 *
 * Live session: the first live command opens the gate for the phone (TD_HID_SRC_PHONE); its actions (hid_cmd.h) run
 * in order. It closes with `hid stop`, after HID_LIVE_TIMEOUT_MS without a live command once the last action is out
 * (TD_HID_STOP_TIMEOUT), when the phone disconnects (hid_runner_link_lost), or with any other stop.
 *
 * BLE HID receiver: hid_runner_rx_sink() is registered via td_ble_hid_set_sink() on core 1. It never blocks (queues
 * non-blocking into s_rx_q, dropping on full or while a script/live session holds the gate). The runner lazily opens
 * the gate with TD_HID_SRC_RECEIVER on the first non-zero report, has no 5 s live-idle timeout, closes with
 * TD_HID_STOP_LINK only once no BLE HID device remains connected (or TD_HID_STOP_FINISHED if receiver mode leaves ON),
 * polls td_usb_hid_leds() every ~100 ms to drive td_ble_hid_set_leds(), and applies hid_stop_pauses_receiver() on
 * every gate stop. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "hid_cmd.h"
#include "td_hid.h"
#include "td_usb_hid.h"

esp_err_t hid_runner_init(void);

/* Open the gate for source and run ops[count] (malloc; the runner wipes and frees it, also on a refusal). name is the
 * script's, for the status. ESP_ERR_INVALID_STATE while an activation holds the gate. */
esp_err_t hid_runner_run(const char *name, td_hid_op_t *ops, size_t count, td_hid_source_t source);

/* Queue one live action (the runner takes it, also on a refusal), opening a live session for the phone first if none
 * is open. ESP_ERR_INVALID_STATE while a script or the BLE receiver holds the gate or a session is closing,
 * ESP_ERR_TIMEOUT when HID_RUNNER_LIVE_QUEUE actions already wait. */
#define HID_RUNNER_LIVE_QUEUE 4U
#define HID_RUNNER_RX_QUEUE 32U
esp_err_t hid_runner_live(hid_action_t *action);

/* Non-blocking sink callback for td_ble_hid_set_sink(hid_runner_rx_sink, NULL). Runs on the NimBLE host task. */
void hid_runner_rx_sink(const td_hid_report_t *report, void *ctx);

/* Snapshot of the receiver sink counters (queued, dropped_full, dropped_busy). */
void hid_runner_rx_stats(hid_rx_sink_stats_t *out);

/* A run that never started (a refused or unreadable script, a held gate): recorded for the status. */
void hid_runner_refused(const char *name, const char *result, uint32_t line, const char *detail);

/* `hid stop`: stop whatever the gate is open for (TD_HID_STOP_COMMAND; the releases are sent even when nothing is),
 * pause the BLE HID receiver per hid_stop_pauses_receiver(TD_HID_STOP_COMMAND), then wait briefly for the runner to
 * finish the activation, so the status that follows shows it ended. */
void hid_runner_stop(void);

/* The phone's link went down (the Bluetooth host task): stop the output if the phone opened the gate. */
void hid_runner_link_lost(void);

void hid_runner_status(hid_status_t *out);
