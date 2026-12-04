// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native macOS CoreBluetooth + IOBluetooth helper interface for unixnu-coverd.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool bt_powered_on;
    bool paired;
    bool connected;
    bool hid_ready;
    int battery_percent; // -1 if unknown
    uint32_t rx_packets;
    uint32_t connect_count;
    char state[48];
} CoverNativeBtStatus;

typedef void (*coverd_bt_hid_cb)(uint8_t report_id, const uint8_t *data, size_t len);

// CLI subcommands (executed when unixnu-coverd is invoked with --bt-*)
int coverd_bt_cli_status(void);
int coverd_bt_cli_power(int on);
int coverd_bt_cli_discoverable(int on);
int coverd_bt_cli_scan(int seconds);
int coverd_bt_cli_pair(const char *mac_str, bool is_ble);
int coverd_bt_cli_unpair(const char *mac_str);
int coverd_bt_cli_disconnect(const char *mac_str);

// Daemon-mode native Bluetooth dual-mode coordinator (never touches /dev/cu.BLTH)
void coverd_bt_set_hid_callback(coverd_bt_hid_cb cb);
void coverd_bt_init(void);
void coverd_bt_query(const char *cover_mac, CoverNativeBtStatus *out);
void coverd_bt_on_wired_attached(const char *cover_mac);
void coverd_bt_on_detached(const char *cover_mac, CoverNativeBtStatus *out);
void coverd_bt_reset_backoff(void);
void coverd_bt_shutdown(void);

#ifdef __cplusplus
}
#endif
