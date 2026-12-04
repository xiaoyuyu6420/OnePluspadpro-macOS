// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2404 OnePlus Pad Pro Keyboard dual-mode companion daemon (wired + BLE)
// and Apple native accessory battery publisher (IOPSCreatePowerSource).
#include <CommonCrypto/CommonCryptor.h>
#include "../PadCoverProtocol.h"
#include "coverd_bt.h"
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/reboot.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define COVER_ID_PATH   "/private/var/ngpu/etc/cover-identity.bin"
#define COVER_BOND_PATH "/private/var/ngpu/etc/cover-ble-bond.bin"
#define STATUS_PATH     "/private/var/run/unixnu-coverd.status"
#define STATUS_TMP      "/private/var/run/unixnu-coverd.status.tmp"
#define CTL_SOCK_PATH   "/private/var/run/unixnu-coverd.sock"
#define BLTH_DEV        "/dev/cu.BLTH"

#define COVER_VID 0x22d9
#define COVER_PID 0x3869
#define BOND_MAGIC 0x4f504244u /* "OPBD" */

typedef IOReturn (*iops_create_fn)(CFTypeRef *out);
typedef IOReturn (*iops_set_fn)(CFTypeRef ps, CFDictionaryRef details);
typedef IOReturn (*iops_release_fn)(CFTypeRef ps);

static iops_create_fn fn_iops_create;
static iops_set_fn fn_iops_set;
static iops_release_fn fn_iops_release;

static volatile sig_atomic_t g_stop = 0;
static void on_signal(int sig) { (void)sig; g_stop = 1; }

static double now_mono(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void format_mac_le(const uint8_t le[6], char out[18]) {
    snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x",
             le[5], le[4], le[3], le[2], le[1], le[0]);
}

/* ---------- Persistent identity & BLE bond storage ---------- */

typedef struct {
    uint32_t magic;
    uint8_t addr_le[6];
    uint8_t addr_type;
    uint8_t reserved;
    uint8_t ltk[16];
    uint16_t ediv;
    uint8_t rand[8];
} CoverBond;

static void ensure_etc_dir(void) {
    mkdir("/private/var/ngpu", 0755);
    mkdir("/private/var/ngpu/etc", 0700);
}

static bool load_saved_identity(uint8_t addr_le[6]) {
    int fd = open(COVER_ID_PATH, O_RDONLY);
    if (fd < 0) return false;
    ssize_t n = read(fd, addr_le, 6);
    close(fd);
    return n == 6;
}

static void save_identity(const uint8_t addr_le[6]) {
    uint8_t cur[6];
    if (load_saved_identity(cur) && memcmp(cur, addr_le, 6) == 0) return;
    ensure_etc_dir();
    int fd = open(COVER_ID_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) {
        (void)write(fd, addr_le, 6);
        close(fd);
    }
}

static bool load_bond(const uint8_t addr_le[6], CoverBond *bond) {
    int fd = open(COVER_BOND_PATH, O_RDONLY);
    if (fd < 0) return false;
    ssize_t n = read(fd, bond, sizeof(*bond));
    close(fd);
    if (n != (ssize_t)sizeof(*bond) || bond->magic != BOND_MAGIC) return false;
    return memcmp(bond->addr_le, addr_le, 6) == 0;
}

static void save_bond(const CoverBond *bond) {
    ensure_etc_dir();
    char temporary[] = COVER_BOND_PATH ".XXXXXX";
    int fd = mkstemp(temporary);
    if (fd < 0) return;
    bool stored = write(fd, bond, sizeof(*bond)) == (ssize_t)sizeof(*bond) && fsync(fd) == 0;
    if (close(fd) != 0 || !stored || rename(temporary, COVER_BOND_PATH) != 0)
        unlink(temporary);
}

/* ---------- Kernel wireless cover sysctl bridge ---------- */

static int kernel_wireless_cmd(const uint8_t *buf, size_t len) {
    if (sysctlbyname("hw.opd2404_cover_wireless", NULL, NULL, (void *)buf, len) == 0)
        return 0;
    return errno ? errno : EIO;
}

static int kernel_wireless_attach(const char *serial, const uint8_t *map, size_t length) {
    if (strlen(serial) != kPadCoverSerialBytes || !length || length > kPadCoverMaxMap)
        return EINVAL;
    uint8_t buf[kPadCoverCommandBytes] = {kPadCoverAttachMap};
    memcpy(buf + 1, serial, kPadCoverSerialBytes);
    memcpy(buf + 1 + kPadCoverSerialBytes, map, length);
    return kernel_wireless_cmd(buf, 1 + kPadCoverSerialBytes + length);
}

static int kernel_wireless_attach_native(const char *serial) {
    if (!serial || strlen(serial) != kPadCoverSerialBytes) return EINVAL;
    uint8_t buf[1 + kPadCoverSerialBytes];
    buf[0] = kPadCoverAttachNative;
    memcpy(buf + 1, serial, kPadCoverSerialBytes);
    return kernel_wireless_cmd(buf, sizeof(buf));
}

static bool g_native_kernel_attached = false;
static uint16_t g_ble_pad_active_mask = 0;

static void kernel_wireless_detach(void) {
    g_ble_pad_active_mask = 0;
    const uint8_t cmd = kPadCoverDetach;
    (void)kernel_wireless_cmd(&cmd, 1);
}

static void kernel_wireless_battery(uint8_t level, uint8_t charge_state) {
    uint8_t buf[3] = {kPadCoverBattery, level, charge_state};
    (void)kernel_wireless_cmd(buf, sizeof(buf));
}

static void on_native_ble_hid_report(uint8_t report_id, const uint8_t *data, size_t len) {
    if (!__atomic_load_n(&g_native_kernel_attached, __ATOMIC_ACQUIRE) || !data || !len) return;
    if (report_id == 1 && len >= 8) {
        // Standard 8-byte USB HID keyboard report -> PadPogoKeyboard report ID 1
        uint8_t buf[10];
        buf[0] = kPadCoverInput;
        buf[1] = 1;
        memcpy(buf + 2, data, 8);
        (void)kernel_wireless_cmd(buf, sizeof(buf));
    } else if (report_id == 2 && len >= 2) {
        // 9-bit Consumer bitmask from 2A4B:
        // bit 0..8 -> 0x6f, 0x70, 0xb6, 0xcd, 0xb5, 0xe2, 0xe9, 0xea, 0x224
        static const uint16_t kConsumerUsages[9] = {
            0x006f, 0x0070, 0x00b6, 0x00cd, 0x00b5, 0x00e2, 0x00e9, 0x00ea, 0x0224
        };
        const uint16_t mask = (uint16_t)data[0] | ((uint16_t)data[1] << 8);
        uint16_t usage = 0;
        for (int i = 0; i < 9; ++i) {
            if (mask & (1u << i)) { usage = kConsumerUsages[i]; break; }
        }
        uint8_t buf[4] = {
            kPadCoverInput, 3,
            (uint8_t)(usage & 0xff), (uint8_t)((usage >> 8) & 0xff)
        };
        (void)kernel_wireless_cmd(buf, sizeof(buf));
    } else if (report_id == 3 && len >= 26) {
        // 5-finger Precision Touchpad (5 * 5 bytes = 25 bytes + count + [scantime] + button)
        // BLE report 3 is a full 5-slot snapshot; repack into PadPogoTrackpad::update()
        // format [5*N records, count, button] and explicitly emit lifts for any
        // previously-active finger IDs that disappeared so fingers never stick down.
        uint8_t out[1 + 27];
        out[0] = kPadCoverTrackpad;
        size_t pos = 1;
        uint8_t out_cnt = 0;
        uint16_t cur_mask = 0;
        uint16_t emitted_mask = 0;
        for (int i = 0; i < 5; ++i) {
            const uint8_t *rec = data + 5 * i;
            if (rec[0] & 0x02u) {
                uint8_t id = (uint8_t)(rec[0] >> 4);
                if (!(emitted_mask & (uint16_t)(1u << id))) {
                    memcpy(out + pos, rec, 5);
                    pos += 5;
                    out_cnt++;
                    cur_mask |= (uint16_t)(1u << id);
                    emitted_mask |= (uint16_t)(1u << id);
                }
            }
        }
        uint8_t btn = (len >= 27) ? (data[len - 1] & 0x03u) : 0u;
        uint16_t lifted = (uint16_t)(g_ble_pad_active_mask & ~cur_mask);
        if (cur_mask == 0 && btn == 0) {
            g_ble_pad_active_mask = 0;
            uint8_t lift_all[2] = {kPadCoverTrackpad, 0xff};
            (void)kernel_wireless_cmd(lift_all, sizeof(lift_all));
            return;
        }
        for (uint8_t id = 0; id < 16 && out_cnt < 5 && lifted; ++id) {
            if (lifted & (uint16_t)(1u << id)) {
                out[pos + 0] = (uint8_t)(id << 4);
                out[pos + 1] = 0;
                out[pos + 2] = 0;
                out[pos + 3] = 0;
                out[pos + 4] = 0;
                pos += 5;
                out_cnt++;
                lifted &= (uint16_t)~(1u << id);
            }
        }
        g_ble_pad_active_mask = cur_mask;
        out[pos++] = out_cnt;
        out[pos++] = btn;
        (void)kernel_wireless_cmd(out, pos);
    }
}

/* ---------- IORegistry queries ---------- */

typedef struct {
    bool wired_attached;
    bool has_addr;
    uint8_t addr_le[6];
    char serial[24];
    bool has_battery;
    int battery_level;
    int charge_state;
    int charge_ma;
} WiredCoverInfo;

static bool cf_dict_get_int(CFDictionaryRef d, CFStringRef key, int *out) {
    CFTypeRef v = CFDictionaryGetValue(d, key);
    if (!v || CFGetTypeID(v) != CFNumberGetTypeID()) return false;
    return CFNumberGetValue((CFNumberRef)v, kCFNumberIntType, out);
}

static bool query_native_bt_uart_mode(void) {
    io_registry_entry_t entry = IORegistryEntryFromPath(0, "IODeviceTree:/arm-io/bluetooth");
    if (!entry) return false;
    bool native = false;
    CFTypeRef prop = IORegistryEntryCreateCFProperty(entry, CFSTR("transport-encoding"),
                                                     kCFAllocatorDefault, 0);
    if (prop && CFGetTypeID(prop) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)prop) == 4) {
        uint32_t enc = 0;
        memcpy(&enc, CFDataGetBytePtr((CFDataRef)prop), 4);
        native = (enc == 3u);
    }
    if (prop) CFRelease(prop);
    IOObjectRelease(entry);
    return native;
}

static bool query_last_contact_addr(uint8_t addr_le[6]) {
    io_registry_entry_t entry = IORegistryEntryFromPath(0, "IODeviceTree:/arm-io/bluetooth");
    if (!entry) return false;
    bool ok = false;
    CFTypeRef prop = IORegistryEntryCreateCFProperty(entry, CFSTR("CaihongLastContactCoverIdentity"),
                                                     kCFAllocatorDefault, 0);
    if (prop && CFGetTypeID(prop) == CFDictionaryGetTypeID()) {
        CFTypeRef raw = CFDictionaryGetValue((CFDictionaryRef)prop, CFSTR("AddressLE"));
        if (raw && CFGetTypeID(raw) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)raw) == 6) {
            memcpy(addr_le, CFDataGetBytePtr((CFDataRef)raw), 6);
            ok = true;
        }
    }
    if (prop) CFRelease(prop);
    IOObjectRelease(entry);
    return ok;
}

static void query_wired_cover(WiredCoverInfo *info) {
    memset(info, 0, sizeof(*info));
    info->battery_level = -1;
    io_iterator_t iter = 0;
    if (IOServiceGetMatchingServices(0, IOServiceMatching("PadPogoKeyboard"), &iter) != KERN_SUCCESS)
        return;
    io_object_t obj;
    while ((obj = IOIteratorNext(iter)) != 0) {
        CFTypeRef trans = IORegistryEntryCreateCFProperty(obj, CFSTR("Transport"), kCFAllocatorDefault, 0);
        bool is_serial = false;
        if (trans && CFGetTypeID(trans) == CFStringGetTypeID()) {
            char tbuf[32];
            if (CFStringGetCString((CFStringRef)trans, tbuf, sizeof(tbuf), kCFStringEncodingUTF8)) {
                is_serial = (strcmp(tbuf, "Serial") == 0);
            }
        }
        if (trans) CFRelease(trans);
        if (!is_serial) {
            IOObjectRelease(obj);
            continue;
        }
        info->wired_attached = true;

        CFTypeRef ser = IORegistryEntryCreateCFProperty(obj, CFSTR("SerialNumber"), kCFAllocatorDefault, 0);
        if (ser && CFGetTypeID(ser) == CFStringGetTypeID()) {
            CFStringGetCString((CFStringRef)ser, info->serial, sizeof(info->serial), kCFStringEncodingUTF8);
        }
        if (ser) CFRelease(ser);

        CFTypeRef idp = IORegistryEntryCreateCFProperty(obj, CFSTR("CaihongCoverBluetoothIdentity"),
                                                        kCFAllocatorDefault, 0);
        if (idp && CFGetTypeID(idp) == CFDictionaryGetTypeID()) {
            CFTypeRef raw = CFDictionaryGetValue((CFDictionaryRef)idp, CFSTR("AddressLE"));
            if (raw && CFGetTypeID(raw) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)raw) == 6) {
                memcpy(info->addr_le, CFDataGetBytePtr((CFDataRef)raw), 6);
                info->has_addr = true;
            }
        }
        if (idp) CFRelease(idp);

        CFTypeRef bat = IORegistryEntryCreateCFProperty(obj, CFSTR("CaihongCoverBattery"),
                                                        kCFAllocatorDefault, 0);
        if (bat && CFGetTypeID(bat) == CFDictionaryGetTypeID()) {
            int lvl = -1, cs = 0, ma = 0;
            if (cf_dict_get_int((CFDictionaryRef)bat, CFSTR("Level"), &lvl) && lvl >= 0 && lvl <= 100) {
                info->has_battery = true;
                info->battery_level = lvl;
                (void)cf_dict_get_int((CFDictionaryRef)bat, CFSTR("ChargeState"), &cs);
                (void)cf_dict_get_int((CFDictionaryRef)bat, CFSTR("ChargeCurrentMa"), &ma);
                info->charge_state = cs;
                info->charge_ma = ma;
            }
        }
        if (bat) CFRelease(bat);

        if (!info->has_battery) {
            CFTypeRef bp = IORegistryEntryCreateCFProperty(obj, CFSTR("BatteryPercent"),
                                                           kCFAllocatorDefault, 0);
            if (bp && CFGetTypeID(bp) == CFNumberGetTypeID()) {
                int lvl = -1;
                if (CFNumberGetValue((CFNumberRef)bp, kCFNumberIntType, &lvl) && lvl >= 0 && lvl <= 100) {
                    info->has_battery = true;
                    info->battery_level = lvl;
                }
            }
            if (bp) CFRelease(bp);
        }

        IOObjectRelease(obj);
        break;
    }
    IOObjectRelease(iter);
}

/* ---------- Apple Native Accessory Battery Publisher ---------- */

typedef struct {
    CFTypeRef ps;
    bool active;
    bool wireless;
    int level;
    bool charging;
    char serial[24];
    IOReturn last_rc;
} NativeBatteryState;

static void battery_publisher_init(void) {
    fn_iops_create = (iops_create_fn)dlsym(RTLD_DEFAULT, "IOPSCreatePowerSource");
    fn_iops_set = (iops_set_fn)dlsym(RTLD_DEFAULT, "IOPSSetPowerSourceDetails");
    fn_iops_release = (iops_release_fn)dlsym(RTLD_DEFAULT, "IOPSReleasePowerSource");
}

static void battery_publisher_clear(NativeBatteryState *st) {
    if (st->ps && fn_iops_release) {
        fn_iops_release(st->ps);
        st->ps = NULL;
    }
    st->active = false;
}

static void battery_publisher_update(NativeBatteryState *st, bool present, bool wireless,
                                     int level, bool charging, const char *serial) {
    if (!fn_iops_create || !fn_iops_set || !fn_iops_release) return;
    if (!present || level < 0 || level > 100) {
        battery_publisher_clear(st);
        return;
    }
    const char *id_str = (serial && serial[0]) ? serial : "oneplus-pad-pro-keyboard";
    if (st->active && st->wireless == wireless && st->level == level &&
        st->charging == charging && strcmp(st->serial, id_str) == 0) {
        return;
    }
    if (!st->ps) {
        IOReturn rc = fn_iops_create(&st->ps);
        st->last_rc = rc;
        if (rc != kIOReturnSuccess || !st->ps) {
            st->ps = NULL;
            return;
        }
    }
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 16, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!d) return;

    int max_cap = 100, vid = COVER_VID, pid = COVER_PID;
    CFNumberRef n_cur = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &level);
    CFNumberRef n_max = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &max_cap);
    CFNumberRef n_vid = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &vid);
    CFNumberRef n_pid = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &pid);
    CFStringRef s_id = CFStringCreateWithCString(kCFAllocatorDefault, id_str, kCFStringEncodingUTF8);

    CFDictionarySetValue(d, CFSTR("Name"), CFSTR("OnePlus Pad Pro Keyboard"));
    CFDictionarySetValue(d, CFSTR("Type"), CFSTR("Accessory Source"));
    CFDictionarySetValue(d, CFSTR("Accessory Category"), CFSTR("Keyboard"));
    CFDictionarySetValue(d, CFSTR("Transport Type"), wireless ? CFSTR("Bluetooth LE") : CFSTR("Serial"));
    if (s_id) {
        CFDictionarySetValue(d, CFSTR("Accessory Identifier"), s_id);
        CFDictionarySetValue(d, CFSTR("Group Identifier"), s_id);
    }
    CFDictionarySetValue(d, CFSTR("Part Identifier"), CFSTR("Single"));
    if (n_vid) CFDictionarySetValue(d, CFSTR("Vendor ID"), n_vid);
    if (n_pid) CFDictionarySetValue(d, CFSTR("Product ID"), n_pid);
    if (n_cur) CFDictionarySetValue(d, CFSTR("Current Capacity"), n_cur);
    if (n_max) CFDictionarySetValue(d, CFSTR("Max Capacity"), n_max);
    CFDictionarySetValue(d, CFSTR("Is Present"), kCFBooleanTrue);
    CFDictionarySetValue(d, CFSTR("Is Charging"),
                         (!wireless && charging) ? kCFBooleanTrue : kCFBooleanFalse);
    CFDictionarySetValue(d, CFSTR("Power Source State"),
                         (!wireless && charging) ? CFSTR("AC Power") : CFSTR("Battery Power"));

    st->last_rc = fn_iops_set(st->ps, d);
    if (st->last_rc == kIOReturnSuccess) {
        st->active = true;
        st->wireless = wireless;
        st->level = level;
        st->charging = charging;
        snprintf(st->serial, sizeof(st->serial), "%s", id_str);
    }
    if (n_cur) CFRelease(n_cur);
    if (n_max) CFRelease(n_max);
    if (n_vid) CFRelease(n_vid);
    if (n_pid) CFRelease(n_pid);
    if (s_id) CFRelease(s_id);
    CFRelease(d);
}

/* ---------- Status file ---------- */

typedef struct {
    const char *mode;
    const char *ble_state;
    char serial[24];
    int battery_level;
    bool charging;
    int charge_ma;
    bool iops_active;
    int iops_rc;
    uint32_t ble_rx_pkts;
    uint32_t ble_connects;
    bool bonded;
    const char *dock_pairing;
    const char *association_stage;
    int association_code, peer_io, peer_auth, peer_oob, peer_key_size;
} DaemonStatus;

static void write_status(const DaemonStatus *s) {
    // The wired MCU can keep the same state for hours. Publish transitions
    // atomically without rewriting the Data volume on every heartbeat.
    static char previous[384];
    char contents[sizeof(previous)];
    int length = snprintf(contents, sizeof(contents),
            "mode=%s\n"
            "ble_state=%s\n"
            "cover_mac=%s\n"
            "battery_percent=%d\n"
            "charging=%d\n"
            "charge_ma=%d\n"
            "iops_accessory_active=%d\n"
            "iops_rc=%d\n"
            "bonded=%d\n"
            "ble_connects=%u\n"
            "dock_pairing=%s\n"
            "association=%s status=%d io=%d auth=%d oob=%d key_size=%d\n"
            "ble_rx_pkts=%u\n",
            s->mode, s->ble_state, s->serial[0] ? s->serial : "unknown",
            s->battery_level, s->charging ? 1 : 0, s->charge_ma,
            s->iops_active ? 1 : 0, s->iops_rc, s->bonded ? 1 : 0,
            s->ble_connects, s->dock_pairing ? s->dock_pairing : "pending",
            s->association_stage ? s->association_stage : "idle", s->association_code,
            s->peer_io, s->peer_auth, s->peer_oob, s->peer_key_size, s->ble_rx_pkts);
    if (length <= 0 || (size_t)length >= sizeof(contents) || strcmp(contents, previous) == 0)
        return;
    FILE *f = fopen(STATUS_TMP, "w");
    if (!f) return;
    bool complete = fwrite(contents, 1, (size_t)length, f) == (size_t)length;
    if (fclose(f) == 0 && complete && rename(STATUS_TMP, STATUS_PATH) == 0)
        memcpy(previous, contents, (size_t)length + 1);
}

/* ---------- BLE SMP Crypto (Core Spec Vol 3 Part H: e, c1, s1) ---------- */

static void swap16(const uint8_t in[16], uint8_t out[16]) {
    for (int i = 0; i < 16; ++i) out[i] = in[15 - i];
}

static bool smp_aes_e(const uint8_t key_le[16], const uint8_t plain_le[16], uint8_t out_le[16]) {
    uint8_t k[16], p[16], c[16];
    swap16(key_le, k);
    swap16(plain_le, p);
    size_t out_len = 0;
    CCCryptorStatus st = CCCrypt(kCCEncrypt, kCCAlgorithmAES128, kCCOptionECBMode,
                                 k, 16, NULL, p, 16, c, 16, &out_len);
    if (st != kCCSuccess || out_len != 16) return false;
    swap16(c, out_le);
    return true;
}

static bool smp_c1(const uint8_t tk_le[16], const uint8_t r_le[16],
                   const uint8_t preq[7], const uint8_t pres[7],
                   uint8_t iat, const uint8_t ia_le[6],
                   uint8_t rat, const uint8_t ra_le[6],
                   uint8_t out_le[16]) {
    /* p1 (LSB->MSB) = iat(1) || rat(1) || preq(7) || pres(7) */
    uint8_t p1[16], p2[16], tmp[16], t1[16];
    p1[0] = iat & 1u;
    p1[1] = rat & 1u;
    memcpy(p1 + 2, preq, 7);
    memcpy(p1 + 9, pres, 7);

    /* p2 (LSB->MSB) = ra(6) || ia(6) || 0(4) */
    memcpy(p2, ra_le, 6);
    memcpy(p2 + 6, ia_le, 6);
    memset(p2 + 12, 0, 4);

    for (int i = 0; i < 16; ++i) tmp[i] = r_le[i] ^ p1[i];
    if (!smp_aes_e(tk_le, tmp, t1)) return false;
    for (int i = 0; i < 16; ++i) tmp[i] = t1[i] ^ p2[i];
    return smp_aes_e(tk_le, tmp, out_le);
}

static bool smp_s1(const uint8_t tk_le[16], const uint8_t srand_le[16],
                   const uint8_t mrand_le[16], uint8_t out_le[16]) {
    uint8_t rp[16];
    memcpy(rp, mrand_le, 8);
    memcpy(rp + 8, srand_le, 8);
    return smp_aes_e(tk_le, rp, out_le);
}

/* ---------- HCI H4 & L2CAP / ATT / SMP over /dev/cu.BLTH ---------- */

typedef struct {
    int fd;
    uint8_t rx[4096];
    size_t rx_len;
    uint8_t local_addr_le[6];
    bool has_local_addr;
    bool use_ext_scan;

    /* Active connection */
    bool connected;
    uint16_t handle;
    uint8_t peer_addr_le[6];
    uint8_t peer_addr_type;
    bool encrypted;
    bool kernel_attached;

    /* L2CAP reassembly */
    uint8_t sdu[512];
    uint16_t sdu_expected;
    uint16_t sdu_have;
    uint16_t sdu_cid;

    /* SMP state */
    uint8_t preq[7];
    uint8_t pres[7];
    uint8_t mrand[16];
    uint8_t sconfirm[16];
    uint8_t srand_peer[16];
    bool smp_active;
    bool stk_requested, pairing_failed;
    const char *association_stage;
    int association_code, peer_io, peer_auth, peer_oob, peer_key_size;
    bool bond_received_ltk;
    bool bond_received_mid;
    CoverBond pending_bond;
    bool tried_saved_bond;

    /* GATT discovery */
    uint16_t hid_start, hid_end;
    uint16_t bat_start, bat_end;
    uint16_t map_handle;
    uint8_t report_map[kPadCoverMaxMap];
    size_t map_length;
    uint16_t bat_val, bat_cccd;
    struct {
        uint16_t val_handle;
        uint16_t cccd_handle;
        uint16_t ref_handle;
        uint8_t report_id;
        uint8_t report_type;
        bool subscribed;
        uint16_t end_handle;
    } hid_reps[8];
    int hid_rep_count;

    int battery_level;
    bool has_battery;
    uint32_t rx_pkts;
    double last_bat_poll;
} BleSession;

static bool hci_write_all(int fd, const uint8_t *buf, size_t len) {
    size_t off = 0;
    double deadline = now_mono() + 2.0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n > 0) {
            off += (size_t)n;
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) {
            if (now_mono() >= deadline) return false;
            fd_set wfds;
            FD_ZERO(&wfds);
            FD_SET(fd, &wfds);
            struct timeval tv = {0, 100000};
            select(fd + 1, NULL, &wfds, NULL, &tv);
            continue;
        }
        return false;
    }
    return true;
}

static bool hci_send_cmd(BleSession *b, uint16_t op, const uint8_t *args, uint8_t alen) {
    uint8_t pkt[260];
    pkt[0] = 0x01;
    pkt[1] = (uint8_t)(op & 0xffu);
    pkt[2] = (uint8_t)((op >> 8) & 0xffu);
    pkt[3] = alen;
    if (alen && args) memcpy(pkt + 4, args, alen);
    return hci_write_all(b->fd, pkt, 4u + alen);
}

static bool hci_send_l2cap(BleSession *b, uint16_t cid, const uint8_t *pdu, uint16_t len) {
    if (!b->connected || len > 251) return false;
    uint8_t pkt[264];
    uint16_t acl_len = (uint16_t)(len + 4u);
    pkt[0] = 0x02;
    pkt[1] = (uint8_t)(b->handle & 0xffu);
    pkt[2] = (uint8_t)((b->handle >> 8) & 0x0fu); /* PB=00 first non-flushable, BC=00 */
    pkt[3] = (uint8_t)(acl_len & 0xffu);
    pkt[4] = (uint8_t)((acl_len >> 8) & 0xffu);
    pkt[5] = (uint8_t)(len & 0xffu);
    pkt[6] = (uint8_t)((len >> 8) & 0xffu);
    pkt[7] = (uint8_t)(cid & 0xffu);
    pkt[8] = (uint8_t)((cid >> 8) & 0xffu);
    memcpy(pkt + 9, pdu, len);
    return hci_write_all(b->fd, pkt, 9u + len);
}

/* Read one complete H4 packet (event 0x04 or ACL 0x02), waiting up to timeout_ms. */
static int hci_read_frame(BleSession *b, uint8_t *out, size_t max_out, int timeout_ms) {
    double deadline = now_mono() + (double)timeout_ms / 1000.0;
    for (;;) {
        while (b->rx_len > 0) {
            uint8_t t = b->rx[0];
            if (t != 0x04 && t != 0x02) {
                memmove(b->rx, b->rx + 1, --b->rx_len);
                continue;
            }
            size_t hdr = (t == 0x04) ? 3u : 5u;
            if (b->rx_len < hdr) break;
            size_t plen = (t == 0x04) ? b->rx[2] : (size_t)(b->rx[3] | ((size_t)b->rx[4] << 8));
            size_t total = hdr + plen;
            if (total > sizeof(b->rx)) {
                b->rx_len = 0;
                return -1;
            }
            if (b->rx_len < total) break;
            if (total <= max_out) memcpy(out, b->rx, total);
            memmove(b->rx, b->rx + total, b->rx_len - total);
            b->rx_len -= total;
            return (total <= max_out) ? (int)total : 0;
        }
        double rem = deadline - now_mono();
        if (rem <= 0.0 || g_stop) return 0;
        int wait_us = (int)(rem * 1e6);
        if (wait_us > 200000) wait_us = 200000;
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(b->fd, &rfds);
        struct timeval tv = {wait_us / 1000000, wait_us % 1000000};
        int r = select(b->fd + 1, &rfds, NULL, NULL, &tv);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) continue;
        if (b->rx_len >= sizeof(b->rx)) b->rx_len = 0;
        ssize_t n = read(b->fd, b->rx + b->rx_len, sizeof(b->rx) - b->rx_len);
        if (n > 0) {
            b->rx_len += (size_t)n;
        } else if (n == 0 || (errno != EAGAIN && errno != EINTR)) {
            return -1;
        }
    }
}

static int hci_cmd_sync(BleSession *b, uint16_t op, const uint8_t *args, uint8_t alen,
                        uint8_t *ret_params, size_t max_ret) {
    if (!hci_send_cmd(b, op, args, alen)) return -1;
    uint8_t frame[512];
    double deadline = now_mono() + 3.0;
    while (now_mono() < deadline && !g_stop) {
        int n = hci_read_frame(b, frame, sizeof(frame), 300);
        if (n < 0) return -1;
        if (n == 0) continue;
        if (n >= 7 && frame[0] == 0x04 && frame[1] == 0x0e) {
            uint16_t rop = (uint16_t)(frame[4] | ((uint16_t)frame[5] << 8));
            if (rop == op) {
                size_t rlen = (size_t)(n - 6);
                if (ret_params && max_ret > 0) {
                    size_t cp = rlen < max_ret ? rlen : max_ret;
                    memcpy(ret_params, frame + 6, cp);
                }
                return (int)frame[6]; /* HCI status byte */
            }
        }
    }
    return -1;
}

static bool ble_open_and_init(BleSession *b) {
    memset(b, 0, sizeof(*b));
    b->association_code = b->peer_io = b->peer_auth = b->peer_oob = b->peer_key_size = -1;
    b->fd = open(BLTH_DEV, O_RDWR | O_NONBLOCK | O_NOCTTY);
    if (b->fd < 0) return false;
    b->battery_level = -1;

    uint8_t resp[32];
    int st = hci_cmd_sync(b, 0x1001, NULL, 0, resp, sizeof(resp));
    if (st != 0) {
        close(b->fd);
        b->fd = -1;
        return false;
    }
    if (hci_cmd_sync(b, 0x1009, NULL, 0, resp, sizeof(resp)) == 0) {
        memcpy(b->local_addr_le, resp + 1, 6);
        b->has_local_addr = true;
    }
    const uint8_t ev_mask[8] = {0xff, 0xff, 0xfb, 0xff, 0x07, 0xf8, 0xbf, 0x3d};
    const uint8_t le_mask[8] = {0x1f, 0x1e, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    if (hci_cmd_sync(b, 0x0c01, ev_mask, 8, NULL, 0) != 0 ||
        hci_cmd_sync(b, 0x2001, le_mask, 8, NULL, 0) != 0) {
        close(b->fd);
        b->fd = -1;
        return false;
    }
    return true;
}

static void ble_close(BleSession *b) {
    if (b->fd >= 0) {
        if (b->connected) {
            uint8_t disc[3] = {(uint8_t)(b->handle & 0xffu), (uint8_t)(b->handle >> 8), 0x13};
            (void)hci_send_cmd(b, 0x0406, disc, 3);
            usleep(50000);
        }
        close(b->fd);
        b->fd = -1;
    }
    if (b->kernel_attached) {
        kernel_wireless_detach();
        b->kernel_attached = false;
    }
    b->connected = false;
    b->encrypted = false;
}

/* Parse connectable LE advertisement matching target addr_le. Returns addr_type (0/1) or -1. */
static int match_cover_adv(const uint8_t *f, int n, const uint8_t target_le[6]) {
    if (n < 5 || f[0] != 0x04 || f[1] != 0x3e) return -1;
    uint8_t sub = f[3];
    uint8_t cnt = f[4];
    if (sub != 2 && sub != 13) return -1;
    bool ext = (sub == 13);
    int at = 5;
    for (uint8_t i = 0; i < cnt; ++i) {
        int hdr = ext ? 24 : 9;
        if (at + hdr > n) return -1;
        uint16_t flags = ext ? (uint16_t)(f[at] | ((uint16_t)f[at + 1] << 8)) : f[at];
        int type_at = at + (ext ? 2 : 1);
        uint8_t atype = f[type_at];
        uint8_t dlen = f[at + hdr - 1];
        int next = at + hdr + dlen + (ext ? 0 : 1);
        if (next > n) return -1;
        bool connectable = ext ? ((flags & 9u) == 1u) : (flags == 0u || flags == 1u);
        if (atype <= 1 && connectable && memcmp(f + type_at + 1, target_le, 6) == 0) {
            return (int)atype;
        }
        at = next;
    }
    return -1;
}

static bool ble_scan_for_cover(BleSession *b, const uint8_t target_le[6], uint8_t *out_type, bool docked) {
    /* Try Extended LE Scan first (as verified on WCN7850), fallback to Legacy */
    const uint8_t ext_params[8] = {0, 0, 1, 0, 0x20, 0x00, 0x20, 0x00};
    const uint8_t ext_on[6] = {1, 0, 0, 0, 0, 0};
    const uint8_t ext_off[6] = {0, 0, 0, 0, 0, 0};
    const uint8_t leg_params[7] = {0, 0x20, 0x00, 0x20, 0x00, 0, 0};
    const uint8_t leg_on[2] = {1, 0};
    const uint8_t leg_off[2] = {0, 0};

    bool ext = (hci_cmd_sync(b, 0x2041, ext_params, 8, NULL, 0) == 0);
    if (!ext && hci_cmd_sync(b, 0x200b, leg_params, 7, NULL, 0) != 0)
        return false;
    b->use_ext_scan = ext;
    if (hci_cmd_sync(b, ext ? 0x2042 : 0x200c, ext ? ext_on : leg_on, ext ? 6 : 2, NULL, 0) != 0)
        return false;

    bool found = false;
    uint8_t frame[512];
    double deadline = now_mono() + 6.0;
    double last_wired_check = now_mono();
    while (now_mono() < deadline && !g_stop) {
        if (now_mono() - last_wired_check >= 0.5) {
            WiredCoverInfo wi;
            query_wired_cover(&wi);
            if (wi.wired_attached != docked || (docked && (!wi.has_addr || memcmp(wi.addr_le, target_le, 6)))) break;
            last_wired_check = now_mono();
        }
        int n = hci_read_frame(b, frame, sizeof(frame), 250);
        if (n < 0) break;
        if (n == 0) continue;
        int at = match_cover_adv(frame, n, target_le);
        if (at >= 0) {
            *out_type = (uint8_t)at;
            found = true;
            break;
        }
    }
    (void)hci_cmd_sync(b, ext ? 0x2042 : 0x200c, ext ? ext_off : leg_off, ext ? 6 : 2, NULL, 0);
    return found;
}

static bool ble_connect(BleSession *b, const uint8_t peer_le[6], uint8_t peer_type) {
    uint16_t op = b->use_ext_scan ? 0x2043 : 0x200d;
    uint8_t params[26];
    uint8_t plen = 0;
    if (b->use_ext_scan) {
        params[0] = 0; /* filter policy */
        params[1] = 0; /* own addr type */
        params[2] = peer_type;
        memcpy(params + 3, peer_le, 6);
        params[9] = 1; /* LE 1M PHY */
        params[10] = 48; params[11] = 0; /* scan interval */
        params[12] = 48; params[13] = 0; /* scan window */
        params[14] = 12; params[15] = 0; /* conn interval min (15ms) */
        params[16] = 24; params[17] = 0; /* conn interval max (30ms) */
        params[18] = 0;  params[19] = 0; /* latency */
        params[20] = 0x2c; params[21] = 0x01; /* supervision 300 (3s) */
        params[22] = 0;  params[23] = 0; /* min CE */
        params[24] = 0;  params[25] = 0; /* max CE */
        plen = 26;
    } else {
        params[0] = 48; params[1] = 0;
        params[2] = 48; params[3] = 0;
        params[4] = 0;
        params[5] = peer_type;
        memcpy(params + 6, peer_le, 6);
        params[12] = 0;
        params[13] = 12; params[14] = 0;
        params[15] = 24; params[16] = 0;
        params[17] = 0;  params[18] = 0;
        params[19] = 0x2c; params[20] = 0x01;
        params[21] = 0;  params[22] = 0;
        params[23] = 0;  params[24] = 0;
        plen = 25;
    }
    if (!hci_send_cmd(b, op, params, plen)) return false;

    uint8_t frame[512];
    double deadline = now_mono() + 8.0;
    while (now_mono() < deadline && !g_stop) {
        int n = hci_read_frame(b, frame, sizeof(frame), 300);
        if (n < 0) return false;
        if (n == 0) continue;
        if (n == 7 && frame[0] == 0x04 && frame[1] == 0x0f) {
            uint16_t rop = (uint16_t)(frame[5] | ((uint16_t)frame[6] << 8));
            if (rop == op && frame[3] != 0) return false;
        } else if (n >= 22 && frame[0] == 0x04 && frame[1] == 0x3e &&
                   (frame[3] == 1 || frame[3] == 10)) {
            if (frame[4] != 0) return false;
            if (frame[7] != 0 || frame[8] != peer_type || memcmp(frame + 9, peer_le, 6) != 0)
                continue;
            b->handle = (uint16_t)(frame[5] | ((uint16_t)frame[6] << 8));
            b->peer_addr_type = frame[8];
            memcpy(b->peer_addr_le, frame + 9, 6);
            b->connected = true;
            return true;
        }
    }
    (void)hci_cmd_sync(b, 0x200e, NULL, 0, NULL, 0); /* LE Create Connection Cancel */
    return false;
}

static bool ble_start_encryption(BleSession *b, const uint8_t rand8[8], uint16_t ediv,
                                 const uint8_t ltk16[16]) {
    uint8_t p[28];
    p[0] = (uint8_t)(b->handle & 0xffu);
    p[1] = (uint8_t)(b->handle >> 8);
    memcpy(p + 2, rand8, 8);
    p[10] = (uint8_t)(ediv & 0xffu);
    p[11] = (uint8_t)(ediv >> 8);
    memcpy(p + 12, ltk16, 16);
    return hci_send_cmd(b, 0x2019, p, 28);
}

static void ble_begin_smp_pairing(BleSession *b) {
    /* Legacy Just-Works bonding: NoInputNoOutput, Bonding=1, MaxKey=16, RespKeyDist=EncKey */
    b->preq[0] = 0x01;
    b->preq[1] = 0x03;
    b->preq[2] = 0x00;
    b->preq[3] = 0x01;
    b->preq[4] = 0x10;
    b->preq[5] = 0x00; /* This central receives the peripheral key; it distributes no keys. */
    b->preq[6] = 0x01;
    b->smp_active = true;
    b->stk_requested = false;
    b->bond_received_ltk = false;
    b->bond_received_mid = false;
    memset(&b->pending_bond, 0, sizeof(b->pending_bond));
    b->pending_bond.magic = BOND_MAGIC;
    memcpy(b->pending_bond.addr_le, b->peer_addr_le, 6);
    b->pending_bond.addr_type = b->peer_addr_type;
    (void)hci_send_l2cap(b, 0x0006, b->preq, 7);
}

static void ble_handle_smp(BleSession *b, const uint8_t *pdu, uint16_t len) {
    if (len < 1) return;
    uint8_t code = pdu[0];
    if (code == 0x05) {
        b->association_stage = "peer_pairing_failed";
        b->association_code = len >= 2 ? pdu[1] : -1;
        b->pairing_failed = true;
    } else if (code == 0x0b && len == 2) { /* Security Request from peripheral */
        if (!b->encrypted && !b->smp_active && !b->tried_saved_bond && !(pdu[1] & 4))
            ble_begin_smp_pairing(b);
    } else if (code == 0x02 && len == 7 && b->smp_active) { /* Pairing Response */
        b->association_stage = "pairing_response";
        b->peer_io = pdu[1];
        b->peer_auth = pdu[3];
        b->peer_oob = pdu[2];
        b->peer_key_size = pdu[4];
        // This board-side client supports a 128-bit legacy Just Works bond only.
        // An OOB, passkey or other authenticated association needs an interactive host.
        if (!b->has_local_addr || pdu[2] || (pdu[3] & 4) || pdu[4] != 16) {
            const uint8_t failed[] = {0x05, pdu[4] == 16 ? 0x03 : 0x06};
            b->association_stage = "association_unsupported";
            b->association_code = failed[1];
            (void)hci_send_l2cap(b, 0x0006, failed, sizeof(failed));
            b->pairing_failed = true;
            return;
        }
        memcpy(b->pres, pdu, 7);
        arc4random_buf(b->mrand, 16);
        uint8_t tk[16] = {0};
        uint8_t mconf[16];
        if (smp_c1(tk, b->mrand, b->preq, b->pres, 0, b->local_addr_le,
                   b->peer_addr_type, b->peer_addr_le, mconf)) {
            uint8_t out[17];
            out[0] = 0x03;
            memcpy(out + 1, mconf, 16);
            (void)hci_send_l2cap(b, 0x0006, out, 17);
        }
    } else if (code == 0x03 && len >= 17 && b->smp_active) { /* Pairing Confirm */
        b->association_stage = "peer_confirm";
        memcpy(b->sconfirm, pdu + 1, 16);
        uint8_t out[17];
        out[0] = 0x04;
        memcpy(out + 1, b->mrand, 16);
        (void)hci_send_l2cap(b, 0x0006, out, 17);
    } else if (code == 0x04 && len >= 17 && b->smp_active) { /* Pairing Random */
        memcpy(b->srand_peer, pdu + 1, 16);
        uint8_t tk[16] = {0}, check[16], stk[16];
        if (smp_c1(tk, b->srand_peer, b->preq, b->pres, 0, b->local_addr_le,
                   b->peer_addr_type, b->peer_addr_le, check) &&
            memcmp(check, b->sconfirm, 16) == 0 &&
            smp_s1(tk, b->srand_peer, b->mrand, stk)) {
            uint8_t zero8[8] = {0};
            b->stk_requested = ble_start_encryption(b, zero8, 0, stk);
            b->association_stage = "start_encryption";
        } else {
            b->association_stage = "confirm_failed";
            b->pairing_failed = true;
        }
    } else if (code == 0x06 && len == 17 && b->encrypted && b->stk_requested && (b->pres[6] & 1)) {
        memcpy(b->pending_bond.ltk, pdu + 1, 16);
        b->bond_received_ltk = true;
        if (b->bond_received_mid) save_bond(&b->pending_bond);
    } else if (code == 0x07 && len == 11 && b->encrypted && b->stk_requested && (b->pres[6] & 1)) {
        b->pending_bond.ediv = (uint16_t)(pdu[1] | ((uint16_t)pdu[2] << 8));
        memcpy(b->pending_bond.rand, pdu + 3, 8);
        b->bond_received_mid = true;
        if (b->bond_received_ltk) save_bond(&b->pending_bond);
    }
}

/* Synchronously exchange one ATT request and return response in resp_out. */
static int ble_att_txrx(BleSession *b, const uint8_t *req, uint16_t req_len,
                        uint8_t *resp, size_t max_resp, int timeout_ms) {
    if (!hci_send_l2cap(b, 0x0004, req, req_len)) return -1;
    uint8_t frame[512];
    double deadline = now_mono() + (double)timeout_ms / 1000.0;
    while (now_mono() < deadline && !g_stop && b->connected && !b->pairing_failed) {
        int n = hci_read_frame(b, frame, sizeof(frame), 250);
        if (n < 0) return -1;
        if (n == 0) continue;
        if (frame[0] == 0x04 && frame[1] == 0x05 && n >= 7) {
            uint16_t h = (uint16_t)(frame[4] | ((uint16_t)frame[5] << 8));
            if (h == b->handle) { b->connected = false; return -1; }
        } else if (frame[0] == 0x02 && n >= 5) {
            uint16_t fl = (uint16_t)(frame[1] | ((uint16_t)frame[2] << 8));
            if ((fl & 0x0fffu) != b->handle) continue;
            uint8_t pb = (uint8_t)((fl >> 12) & 3u);
            const uint8_t *pay = frame + 5;
            size_t plen = (size_t)(n - 5);
            if (pb == 1) {
                if (!b->sdu_expected) continue;
            } else {
                if (plen < 4) continue;
                b->sdu_expected = (uint16_t)(pay[0] | ((uint16_t)pay[1] << 8));
                b->sdu_cid = (uint16_t)(pay[2] | ((uint16_t)pay[3] << 8));
                b->sdu_have = 0;
                pay += 4;
                plen -= 4;
                if (b->sdu_expected > sizeof(b->sdu)) { b->sdu_expected = 0; continue; }
            }
            if (b->sdu_have + plen > b->sdu_expected) { b->sdu_expected = 0; continue; }
            memcpy(b->sdu + b->sdu_have, pay, plen);
            b->sdu_have = (uint16_t)(b->sdu_have + plen);
            if (b->sdu_have < b->sdu_expected) continue;
            uint16_t cid = b->sdu_cid, slen = b->sdu_expected;
            b->sdu_expected = 0;
            if (cid == 0x0006) {
                ble_handle_smp(b, b->sdu, slen);
            } else if (cid == 0x0004 && slen >= 1) {
                if (b->sdu[0] == 0x02 && slen == 3) {
                    uint8_t mtu_rsp[3] = {0x03, 247, 0};
                    (void)hci_send_l2cap(b, 0x0004, mtu_rsp, 3);
                    continue;
                }
                if (b->sdu[0] == 0x1b) continue; /* ignore early notifications during setup */
                size_t cp = slen < max_resp ? slen : max_resp;
                memcpy(resp, b->sdu, cp);
                return (int)cp;
            }
        }
    }
    return 0;
}

static bool ble_encrypt_link(BleSession *b) {
    CoverBond bond;
    bool have_bond = load_bond(b->peer_addr_le, &bond) && b->peer_addr_type == bond.addr_type;
    b->tried_saved_bond = have_bond;
    b->association_stage = have_bond ? "resume_encryption" : "pairing_request";
    if (have_bond) {
        (void)ble_start_encryption(b, bond.rand, bond.ediv, bond.ltk);
    } else {
        ble_begin_smp_pairing(b);
    }

    uint8_t frame[512];
    double deadline = now_mono() + 10.0;
    while (now_mono() < deadline && !g_stop && b->connected && !b->pairing_failed) {
        int n = hci_read_frame(b, frame, sizeof(frame), 300);
        if (n < 0) return false;
        if (n == 0) continue;
        if (frame[0] == 0x04 && frame[1] == 0x05 && n >= 7) {
            uint16_t h = (uint16_t)(frame[4] | ((uint16_t)frame[5] << 8));
            if (h == b->handle) {
                b->association_code = frame[6]; /* HCI disconnect reason at the last completed stage. */
                b->connected = false;
                return false;
            }
        } else if (frame[0] == 0x04 && frame[1] == 0x08 && n >= 7) {
            /* Encryption Change */
            uint16_t h = (uint16_t)(frame[4] | ((uint16_t)frame[5] << 8));
            if (h == b->handle) {
                if (frame[3] == 0 && frame[6] != 0 && (b->tried_saved_bond || b->stk_requested)) {
                    b->encrypted = true;
                    b->association_stage = "encrypted";
                    b->smp_active = false;
                    /* Briefly drain SMP key distribution frames (LTK + EDIV/Rand) */
                    double drain_end = now_mono() + 0.35;
                    while (now_mono() < drain_end && b->connected) {
                        int m = hci_read_frame(b, frame, sizeof(frame), 100);
                        if (m > 5 && frame[0] == 0x02) {
                            uint16_t fl = (uint16_t)(frame[1] | ((uint16_t)frame[2] << 8));
                            if ((fl & 0x0fffu) == b->handle && m >= 9) {
                                uint16_t cid = (uint16_t)(frame[7] | ((uint16_t)frame[8] << 8));
                                if (cid == 0x0006) ble_handle_smp(b, frame + 9, (uint16_t)(m - 9));
                            }
                        }
                    }
                    return true;
                } else if (b->tried_saved_bond && frame[3] == 0x06) {
                    /* HCI PIN or Key Missing. Keep the old record until replacement succeeds. */
                    b->tried_saved_bond = false;
                    ble_begin_smp_pairing(b);
                } else {
                    return false;
                }
            }
        } else if (frame[0] == 0x02 && n >= 9) {
            uint16_t fl = (uint16_t)(frame[1] | ((uint16_t)frame[2] << 8));
            if ((fl & 0x0fffu) == b->handle) {
                uint16_t cid = (uint16_t)(frame[7] | ((uint16_t)frame[8] << 8));
                if (cid == 0x0006) ble_handle_smp(b, frame + 9, (uint16_t)(n - 9));
            }
        }
    }
    return false;
}

static bool read_hid_map(BleSession *b, size_t mtu) {
    if (!b->map_handle) return false;
    uint8_t response[247];
    size_t used = 0;
    for (;;) {
        const uint8_t req[] = {used ? 0x0c : 0x0a, (uint8_t)b->map_handle,
            (uint8_t)(b->map_handle >> 8), (uint8_t)used, (uint8_t)(used >> 8)};
        int n = ble_att_txrx(b, req, used ? 5 : 3, response, sizeof(response), 1500);
        if (used && n == 5 && response[0] == 1 && response[1] == 0x0c &&
            (response[4] == 0x07 || response[4] == 0x0b)) break;
        if (n < 1 || response[0] != req[0] + 1 || (size_t)n > mtu ||
            (size_t)(n - 1) > sizeof(b->report_map) - used) return false;
        memcpy(b->report_map + used, response + 1, (size_t)n - 1);
        used += (size_t)n - 1;
        if ((size_t)n < mtu || used == sizeof(b->report_map)) break;
    }
    b->map_length = used;
    return used > 0;
}

static bool ble_discover_and_subscribe(BleSession *b) {
    uint8_t resp[256];
    /* 1. Exchange MTU */
    uint8_t mtu_req[3] = {0x02, 247, 0};
    size_t mtu = 23;
    int exchanged = ble_att_txrx(b, mtu_req, 3, resp, sizeof(resp), 1500);
    if (exchanged == 3 && resp[0] == 0x03) {
        unsigned remote = resp[1] | ((unsigned)resp[2] << 8);
        if (remote < 23) return false;
        mtu = remote < 247 ? remote : 247;
    }
    unsigned inputs = 0;

    /* 2. Discover Primary Services (0x1812 HID, 0x180F Battery) */
    uint16_t start = 1;
    while (start != 0 && start < 0xffff && b->connected) {
        uint8_t req[7] = {0x10, (uint8_t)start, (uint8_t)(start >> 8), 0xff, 0xff, 0x00, 0x28};
        int n = ble_att_txrx(b, req, 7, resp, sizeof(resp), 1500);
        if (n < 2 || resp[0] != 0x11) break;
        uint8_t dlen = resp[1];
        if (dlen < 6) break;
        uint16_t last_end = start;
        for (int off = 2; off + dlen <= n; off += dlen) {
            uint16_t s = (uint16_t)(resp[off] | ((uint16_t)resp[off + 1] << 8));
            uint16_t e = (uint16_t)(resp[off + 2] | ((uint16_t)resp[off + 3] << 8));
            last_end = e;
            if (dlen == 6) {
                uint16_t uuid = (uint16_t)(resp[off + 4] | ((uint16_t)resp[off + 5] << 8));
                if (uuid == 0x1812) { b->hid_start = s; b->hid_end = e; }
                if (uuid == 0x180f) { b->bat_start = s; b->bat_end = e; }
            }
        }
        if (last_end == 0xffff || last_end < start) break;
        start = (uint16_t)(last_end + 1);
    }

    /* 3. Discover Characteristics in HID service */
    if (b->hid_start && b->hid_end >= b->hid_start) {
        uint16_t cur = b->hid_start;
        while (cur <= b->hid_end && b->connected) {
            uint8_t req[7] = {0x08, (uint8_t)cur, (uint8_t)(cur >> 8),
                              (uint8_t)b->hid_end, (uint8_t)(b->hid_end >> 8), 0x03, 0x28};
            int n = ble_att_txrx(b, req, 7, resp, sizeof(resp), 1500);
            if (n < 2 || resp[0] != 0x09) break;
            uint8_t plen = resp[1];
            if (plen < 7) break;
            uint16_t last_h = cur;
            for (int off = 2; off + plen <= n; off += plen) {
                uint16_t decl_h = (uint16_t)(resp[off] | ((uint16_t)resp[off + 1] << 8));
                uint16_t val_h = (uint16_t)(resp[off + 3] | ((uint16_t)resp[off + 4] << 8));
                last_h = val_h > decl_h ? val_h : decl_h;
                if (b->hid_rep_count && b->hid_reps[b->hid_rep_count - 1].end_handle == b->hid_end)
                    b->hid_reps[b->hid_rep_count - 1].end_handle = (uint16_t)(decl_h - 1);
                if (plen == 7) {
                    uint16_t uuid = (uint16_t)(resp[off + 5] | ((uint16_t)resp[off + 6] << 8));
                    if (uuid == 0x2a4b) {
                        b->map_handle = val_h;
                    } else if (uuid == 0x2a4d) {
                        if (b->hid_rep_count == 8) return false;
                        b->hid_reps[b->hid_rep_count].val_handle = val_h;
                        b->hid_reps[b->hid_rep_count].end_handle = b->hid_end;
                        b->hid_rep_count++;
                    }
                }
            }
            if (last_h >= b->hid_end) break;
            cur = (uint16_t)(last_h + 1);
        }

        /* Find CCCD (0x2902) and Report Reference (0x2908) for each 0x2A4D */
        if (!read_hid_map(b, mtu)) return false;
        for (int i = 0; i < b->hid_rep_count && b->connected; ++i) {
            uint16_t s = (uint16_t)(b->hid_reps[i].val_handle + 1);
            uint16_t e = b->hid_reps[i].end_handle;
            if (s > e) return false;
            uint8_t req[5] = {0x04, (uint8_t)s, (uint8_t)(s >> 8), (uint8_t)e, (uint8_t)(e >> 8)};
            int n = ble_att_txrx(b, req, 5, resp, sizeof(resp), 1500);
            if (n >= 6 && resp[0] == 0x05 && resp[1] == 1) {
                for (int off = 2; off + 4 <= n; off += 4) {
                    uint16_t h = (uint16_t)(resp[off] | ((uint16_t)resp[off + 1] << 8));
                    uint16_t u = (uint16_t)(resp[off + 2] | ((uint16_t)resp[off + 3] << 8));
                    if (u == 0x2902) b->hid_reps[i].cccd_handle = h;
                    if (u == 0x2908) b->hid_reps[i].ref_handle = h;
                }
            }
            if (b->hid_reps[i].ref_handle) {
                uint8_t rreq[3] = {0x0a, (uint8_t)b->hid_reps[i].ref_handle,
                                   (uint8_t)(b->hid_reps[i].ref_handle >> 8)};
                int rn = ble_att_txrx(b, rreq, 3, resp, sizeof(resp), 1500);
                if (rn >= 3 && resp[0] == 0x0b) {
                    b->hid_reps[i].report_id = resp[1];
                    b->hid_reps[i].report_type = resp[2];
                }
            }
            if (!b->hid_reps[i].report_type) return false;
            if (b->hid_reps[i].report_type == 1) {
                if (!b->hid_reps[i].cccd_handle) return false;
                uint8_t wreq[5] = {0x12, (uint8_t)b->hid_reps[i].cccd_handle,
                                   (uint8_t)(b->hid_reps[i].cccd_handle >> 8), 0x01, 0x00};
                int written = ble_att_txrx(b, wreq, 5, resp, sizeof(resp), 1500);
                if (written != 1 || resp[0] != 0x13) return false;
                b->hid_reps[i].subscribed = true;
                ++inputs;
            }
        }
    }

    /* 4. Discover Battery Service (0x180F -> 0x2A19) */
    if (b->bat_start && b->bat_end >= b->bat_start && b->connected) {
        uint8_t req[7] = {0x08, (uint8_t)b->bat_start, (uint8_t)(b->bat_start >> 8),
                          (uint8_t)b->bat_end, (uint8_t)(b->bat_end >> 8), 0x03, 0x28};
        int n = ble_att_txrx(b, req, 7, resp, sizeof(resp), 1500);
        if (n >= 9 && resp[0] == 0x09 && resp[1] == 7) {
            for (int off = 2; off + 7 <= n; off += 7) {
                uint16_t val_h = (uint16_t)(resp[off + 3] | ((uint16_t)resp[off + 4] << 8));
                uint16_t uuid = (uint16_t)(resp[off + 5] | ((uint16_t)resp[off + 6] << 8));
                if (uuid == 0x2a19) {
                    b->bat_val = val_h;
                    break;
                }
            }
        }
        if (b->bat_val) {
            uint8_t rreq[3] = {0x0a, (uint8_t)b->bat_val, (uint8_t)(b->bat_val >> 8)};
            int rn = ble_att_txrx(b, rreq, 3, resp, sizeof(resp), 1500);
            if (rn >= 2 && resp[0] == 0x0b && resp[1] <= 100) {
                b->battery_level = resp[1];
                b->has_battery = true;
            }
            if (b->bat_val + 1 <= b->bat_end) {
                uint8_t freq[5] = {0x04, (uint8_t)(b->bat_val + 1), (uint8_t)((b->bat_val + 1) >> 8),
                                   (uint8_t)b->bat_end, (uint8_t)(b->bat_end >> 8)};
                int fn = ble_att_txrx(b, freq, 5, resp, sizeof(resp), 1500);
                if (fn >= 6 && resp[0] == 0x05 && resp[1] == 1) {
                    for (int off = 2; off + 4 <= fn; off += 4) {
                        uint16_t h = (uint16_t)(resp[off] | ((uint16_t)resp[off + 1] << 8));
                        uint16_t u = (uint16_t)(resp[off + 2] | ((uint16_t)resp[off + 3] << 8));
                        if (u == 0x2902) {
                            b->bat_cccd = h;
                            uint8_t wreq[5] = {0x12, (uint8_t)h, (uint8_t)(h >> 8), 0x01, 0x00};
                            (void)ble_att_txrx(b, wreq, 5, resp, sizeof(resp), 1500);
                            break;
                        }
                    }
                }
            }
        }
    }
    b->last_bat_poll = now_mono();
    return b->connected && inputs > 0;
}

static void ble_dispatch_notification(BleSession *b, uint16_t attr_h,
                                      const uint8_t *val, size_t len) {
    b->rx_pkts++;
    if (b->bat_val && attr_h == b->bat_val && len >= 1 && val[0] <= 100) {
        b->battery_level = val[0];
        b->has_battery = true;
        if (b->kernel_attached) kernel_wireless_battery(val[0], 0);
        return;
    }
    if (!b->kernel_attached) return;
    for (int i = 0; i < b->hid_rep_count; ++i) {
        if (!b->hid_reps[i].subscribed || b->hid_reps[i].val_handle != attr_h) continue;
        uint8_t buf[1 + kPadCoverMaxInput] = {kPadCoverInput};
        size_t pos = 1;
        if (b->hid_reps[i].report_id) buf[pos++] = b->hid_reps[i].report_id;
        if (!len || len > sizeof(buf) - pos) return;
        memcpy(buf + pos, val, len);
        if (kernel_wireless_cmd(buf, pos + len) != 0) ble_close(b);
        return;
    }
}

// The accessory's normal first pairing begins while docked. Keep wired HID
// and its power source registered throughout. Only the physically identified
// peer can be enrolled; input switches when the UART subsequently detaches.
static const char *pair_docked_cover(BleSession *b, const uint8_t address[6]) {
    if (!ble_open_and_init(b)) return "radio_unavailable";
    uint8_t type;
    const char *result = "no_advertisement";
    if (ble_scan_for_cover(b, address, &type, true)) {
        result = "connect_failed";
        if (ble_connect(b, address, type)) {
            result = "pairing_incomplete";
            if (ble_encrypt_link(b)) {
                CoverBond bond;
                result = load_bond(address, &bond) ? "bonded" : "no_bond_received";
            }
        }
    }
    ble_close(b);
    return result;
}

static bool record_association(DaemonStatus *status, const BleSession *b) {
    if (!b->association_stage) return false;
    status->association_stage = b->association_stage;
    status->association_code = b->association_code;
    status->peer_io = b->peer_io;
    status->peer_auth = b->peer_auth;
    status->peer_oob = b->peer_oob;
    status->peer_key_size = b->peer_key_size;
    return strcmp(b->association_stage, "association_unsupported") == 0 &&
           (b->peer_oob > 0 || (b->peer_auth >= 0 && (b->peer_auth & 4)));
}

/* ---------- Admin-gated Unix control socket (/private/var/run/unixnu-coverd.sock) ---------- */

static bool peer_is_admin(int fd) {
    uid_t euid = (uid_t)-1;
    gid_t egid = (gid_t)-1;
    if (getpeereid(fd, &euid, &egid) != 0) return false;
    if (euid == 0 || egid == 80) return true;
    struct passwd *pw = getpwuid(euid);
    if (!pw) return false;
    int groups[64];
    int ngroups = 64;
    if (getgrouplist(pw->pw_name, (int)pw->pw_gid, groups, &ngroups) < 0) return false;
    for (int i = 0; i < ngroups; ++i) {
        if (groups[i] == 80) return true; /* macOS admin group */
    }
    return false;
}

static int ctl_socket_open(void) {
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    if (s < 0) return -1;
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", CTL_SOCK_PATH);
    unlink(CTL_SOCK_PATH);
    if (bind(s, (struct sockaddr *)&sa, sizeof(sa)) != 0 || listen(s, 4) != 0) {
        close(s);
        return -1;
    }
    (void)chown(CTL_SOCK_PATH, 0, 80);
    (void)chmod(CTL_SOCK_PATH, 0660);
    int fl = fcntl(s, F_GETFL, 0);
    if (fl >= 0) (void)fcntl(s, F_SETFL, fl | O_NONBLOCK);
    return s;
}

static int ctl_cli_request(const char *req) {
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    if (s < 0) { perror("socket"); return 1; }
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", CTL_SOCK_PATH);
    if (connect(s, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        perror("connect " CTL_SOCK_PATH);
        close(s);
        return 1;
    }
    char line[128];
    int n = snprintf(line, sizeof(line), "%s\n", req);
    if (n <= 0 || write(s, line, (size_t)n) != n) {
        perror("write");
        close(s);
        return 1;
    }
    char resp[256];
    ssize_t r = read(s, resp, sizeof(resp) - 1);
    close(s);
    if (r <= 0) {
        fprintf(stderr, "no response from unixnu-coverd\n");
        return 1;
    }
    resp[r] = '\0';
    fputs(resp, stdout);
    return strncmp(resp, "OK", 2) == 0 ? 0 : 2;
}

static void ctl_handle_one(int ctl_fd, const char *cover_mac, bool native_bt_uart,
                           bool *force_bt_refresh) {
    int cfd = accept(ctl_fd, NULL, NULL);
    if (cfd < 0) return;
    if (!peer_is_admin(cfd)) {
        const char *deny = "ERR permission denied\n";
        (void)write(cfd, deny, strlen(deny));
        close(cfd);
        return;
    }
    struct timeval tv = {1, 0};
    (void)setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    char buf[128];
    ssize_t n = read(cfd, buf, sizeof(buf) - 1);
    if (n <= 0) { close(cfd); return; }
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = '\0';

    char reply[160];
    bool do_reboot = false;
    if (strcmp(buf, "pogo_power 0") == 0 || strcmp(buf, "pogo_power 1") == 0) {
        int32_t val = (buf[11] == '1') ? 1 : 0;
        if (sysctlbyname("hw.opd2404_pogo_power", NULL, NULL, &val, sizeof(val)) == 0) {
            snprintf(reply, sizeof(reply), "OK pogo_power=%d\n", val);
            if (force_bt_refresh) *force_bt_refresh = true;
        } else {
            snprintf(reply, sizeof(reply), "ERR sysctl errno=%d\n", errno);
        }
    } else if (strcmp(buf, "pogo_power ?") == 0 || strcmp(buf, "pogo_power get") == 0) {
        int32_t val = -1;
        size_t sz = sizeof(val);
        if (sysctlbyname("hw.opd2404_pogo_power", &val, &sz, NULL, 0) == 0) {
            snprintf(reply, sizeof(reply), "OK pogo_power=%d\n", val);
        } else {
            snprintf(reply, sizeof(reply), "ERR sysctl errno=%d\n", errno);
        }
    } else if (strcmp(buf, "bt_disconnect") == 0) {
        if (native_bt_uart) coverd_bt_on_wired_attached(cover_mac);
        snprintf(reply, sizeof(reply), "OK bt_disconnected\n");
        if (force_bt_refresh) *force_bt_refresh = true;
    } else if (strcmp(buf, "bt_reconnect") == 0) {
        if (native_bt_uart) coverd_bt_reset_backoff();
        snprintf(reply, sizeof(reply), "OK bt_reconnect_scheduled\n");
        if (force_bt_refresh) *force_bt_refresh = true;
    } else if (strcmp(buf, "reboot") == 0) {
        snprintf(reply, sizeof(reply), "OK rebooting\n");
        do_reboot = true;
    } else {
        snprintf(reply, sizeof(reply), "ERR unknown command: %s\n", buf);
    }
    (void)write(cfd, reply, strlen(reply));
    close(cfd);
    if (do_reboot) {
        usleep(250000);
        pid_t pid = fork();
        if (pid == 0) {
            setsid();
            execl("/sbin/shutdown", "shutdown", "-r", "now", (char *)NULL);
            sync();
            reboot(RB_AUTOBOOT);
            _exit(127);
        } else if (pid < 0) {
            sync();
            reboot(RB_AUTOBOOT);
        }
    }
}

static void daemon_wait_ms(int ctl_fd, int ms, const char *cover_mac,
                           bool native_bt_uart, bool *force_bt_refresh) {
    if (ctl_fd < 0) {
        usleep((useconds_t)ms * 1000u);
        return;
    }
    double deadline = now_mono() + (double)ms / 1000.0;
    while (!g_stop) {
        double rem = deadline - now_mono();
        if (rem <= 0.0) break;
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(ctl_fd, &rfds);
        struct timeval tv;
        tv.tv_sec = (time_t)rem;
        tv.tv_usec = (suseconds_t)((rem - (double)tv.tv_sec) * 1e6);
        int r = select(ctl_fd + 1, &rfds, NULL, NULL, &tv);
        if (r > 0 && FD_ISSET(ctl_fd, &rfds)) {
            ctl_handle_one(ctl_fd, cover_mac, native_bt_uart, force_bt_refresh);
            if (force_bt_refresh && *force_bt_refresh) break;
        } else if (r < 0 && errno != EINTR) {
            break;
        }
    }
}

/* ---------- Main event loop ---------- */

int main(int argc, char **argv) {
    if (argc >= 2) {
        if (strcmp(argv[1], "--bt-status") == 0) return coverd_bt_cli_status();
        if (strcmp(argv[1], "--bt-power") == 0 && argc >= 3) return coverd_bt_cli_power(atoi(argv[2]));
        if (strcmp(argv[1], "--bt-discoverable") == 0 && argc >= 3) return coverd_bt_cli_discoverable(atoi(argv[2]));
        if (strcmp(argv[1], "--bt-scan") == 0) return coverd_bt_cli_scan(argc >= 3 ? atoi(argv[2]) : 6);
        if (strcmp(argv[1], "--bt-pair") == 0 && argc >= 3) {
            bool is_ble = (argc >= 4 && strcmp(argv[3], "--classic") == 0) ? false : true;
            return coverd_bt_cli_pair(argv[2], is_ble);
        }
        if (strcmp(argv[1], "--bt-unpair") == 0 && argc >= 3) return coverd_bt_cli_unpair(argv[2]);
        if (strcmp(argv[1], "--bt-disconnect") == 0 && argc >= 3) return coverd_bt_cli_disconnect(argv[2]);
        if (strcmp(argv[1], "--pogo-power") == 0 && argc >= 3) {
            char cmd[64];
            snprintf(cmd, sizeof(cmd), "pogo_power %s", argv[2]);
            return ctl_cli_request(cmd);
        }
        if (strcmp(argv[1], "--bt-reconnect") == 0) return ctl_cli_request("bt_reconnect");
        if (strcmp(argv[1], "--reboot") == 0) return ctl_cli_request("reboot");
    }
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGPIPE, SIG_IGN);

    battery_publisher_init();
    kernel_wireless_detach(); // Release a previous daemon session before opening HCI.
    int ctl_fd = ctl_socket_open();

    uint8_t cover_addr[6] = {0};
    bool have_addr = load_saved_identity(cover_addr);
    if (!have_addr && query_last_contact_addr(cover_addr)) {
        have_addr = true;
        save_identity(cover_addr);
    }

    NativeBatteryState nat = {0};
    BleSession ble;
    memset(&ble, 0, sizeof(ble));
    ble.fd = -1;
    ble.battery_level = -1;

    DaemonStatus st = {0};
    st.association_code = st.peer_io = st.peer_auth = st.peer_oob = st.peer_key_size = -1;
    st.mode = "idle";
    st.ble_state = "idle";
    st.battery_level = -1;

    double next_ble_try = 0.0;
    double next_docked_pair = 0.0;
    double next_wired_bt_check = 0.0;
    bool needs_authentication = false, was_wired = false, initialized_wired = false;
    bool force_bt_refresh = false;
    const bool native_bt_uart = query_native_bt_uart_mode();
    if (native_bt_uart) {
        coverd_bt_set_hid_callback(on_native_ble_hid_report);
        coverd_bt_init();
    }

    while (!g_stop) {
        WiredCoverInfo wi;
        query_wired_cover(&wi);
        bool transition = (!initialized_wired || wi.wired_attached != was_wired);
        if (transition) {
            initialized_wired = true;
            was_wired = wi.wired_attached;
            needs_authentication = false;
            next_docked_pair = next_ble_try = next_wired_bt_check = 0.0;
            if (native_bt_uart && !wi.wired_attached) coverd_bt_reset_backoff();
        }

        if (wi.has_addr && (!have_addr || memcmp(cover_addr, wi.addr_le, 6) != 0)) {
            memcpy(cover_addr, wi.addr_le, 6);
            have_addr = true;
            save_identity(cover_addr);
            next_docked_pair = 0.0;
            next_wired_bt_check = 0.0;
            st.dock_pairing = NULL;
            needs_authentication = false;
            st.association_stage = NULL;
            st.association_code = st.peer_io = st.peer_auth = st.peer_oob = st.peer_key_size = -1;
        } else if (!have_addr && query_last_contact_addr(cover_addr)) {
            have_addr = true;
            save_identity(cover_addr);
        }

        if (have_addr) format_mac_le(cover_addr, st.serial);

        if (wi.wired_attached) {
            /* Wired pogo mode owns the keyboard; release any wireless link cleanly. */
            if (__atomic_load_n(&g_native_kernel_attached, __ATOMIC_ACQUIRE)) {
                __atomic_store_n(&g_native_kernel_attached, false, __ATOMIC_RELEASE);
                kernel_wireless_detach();
            }
            if (ble.fd >= 0 || ble.kernel_attached) {
                ble_close(&ble);
            }
            bool do_bt_poll = (transition || force_bt_refresh || now_mono() >= next_wired_bt_check);
            if (native_bt_uart && do_bt_poll) {
                force_bt_refresh = false;
                if (have_addr) {
                    coverd_bt_on_wired_attached(st.serial);
                }
                CoverNativeBtStatus nst;
                coverd_bt_query(have_addr ? st.serial : NULL, &nst);
                st.bonded = nst.paired;
                next_wired_bt_check = now_mono() + 15.0;
            }
            bool chg = (wi.charge_state == 1 || wi.charge_ma > 0);
            const char *ser = wi.serial[0] ? wi.serial : st.serial;
            battery_publisher_update(&nat, wi.has_battery, false, wi.battery_level, chg, ser);

            st.mode = "wired";
            st.ble_state = native_bt_uart ? "native_standby" : "standby";
            st.battery_level = wi.has_battery ? wi.battery_level : -1;
            st.charging = chg;
            st.charge_ma = wi.charge_ma;
            st.iops_active = nat.active;
            st.iops_rc = (int)nat.last_rc;
            if (!native_bt_uart) {
                CoverBond tmp;
                st.bonded = have_addr && load_bond(cover_addr, &tmp);
            }
            write_status(&st);
            if (!native_bt_uart && wi.has_addr && !st.bonded && !needs_authentication && now_mono() >= next_docked_pair) {
                st.ble_state = "docked_pairing";
                write_status(&st);
                st.dock_pairing = pair_docked_cover(&ble, cover_addr);
                needs_authentication = record_association(&st, &ble);
                if (needs_authentication) st.dock_pairing = "authenticated_pairing_required";
                next_docked_pair = now_mono() + 60.0;
            }

            daemon_wait_ms(ctl_fd, 500, have_addr ? st.serial : NULL, native_bt_uart, &force_bt_refresh);
            continue;
        }

        if (native_bt_uart) {
            /* Native macOS bluetoothd owns /dev/cu.BLTH; coordinate dual-mode over CoreBluetooth/IOBluetooth. */
            if (ble.fd >= 0 || ble.kernel_attached) ble_close(&ble);
            force_bt_refresh = false;
            CoverNativeBtStatus nst;
            if (have_addr) {
                coverd_bt_on_detached(st.serial, &nst);
            } else {
                coverd_bt_query(NULL, &nst);
            }
            if (nst.connected) {
                if (nst.paired && have_addr &&
                    !__atomic_load_n(&g_native_kernel_attached, __ATOMIC_ACQUIRE)) {
                    if (kernel_wireless_attach_native(st.serial) == 0) {
                        __atomic_store_n(&g_native_kernel_attached, true, __ATOMIC_RELEASE);
                    }
                }
                if (nst.battery_percent >= 0) {
                    battery_publisher_update(&nat, true, true, nst.battery_percent, false, st.serial);
                    if (__atomic_load_n(&g_native_kernel_attached, __ATOMIC_ACQUIRE)) {
                        kernel_wireless_battery((uint8_t)nst.battery_percent, 0);
                    }
                } else {
                    battery_publisher_clear(&nat);
                }
                st.mode = "wireless";
                st.ble_state = nst.state;
                st.battery_level = nst.battery_percent;
                st.charging = false;
                st.charge_ma = 0;
                st.iops_active = nat.active;
                st.iops_rc = (int)nat.last_rc;
                st.bonded = nst.paired;
                st.ble_connects = nst.connect_count;
                st.ble_rx_pkts = nst.rx_packets;
            } else {
                if (__atomic_load_n(&g_native_kernel_attached, __ATOMIC_ACQUIRE)) {
                    __atomic_store_n(&g_native_kernel_attached, false, __ATOMIC_RELEASE);
                    kernel_wireless_detach();
                }
                battery_publisher_clear(&nat);
                st.mode = "detached";
                st.ble_state = nst.state;
                st.battery_level = -1;
                st.charging = false;
                st.charge_ma = 0;
                st.iops_active = false;
                st.bonded = nst.paired;
                st.ble_connects = nst.connect_count;
                st.ble_rx_pkts = nst.rx_packets;
            }
            write_status(&st);
            daemon_wait_ms(ctl_fd, 500, have_addr ? st.serial : NULL, native_bt_uart, &force_bt_refresh);
            continue;
        }

        /* Wired pogo is detached. If wireless is active, service its ACL/event stream. */
        if (ble.connected && ble.fd >= 0) {
            uint8_t frame[512];
            double slice_end = now_mono() + 0.5;
            while (now_mono() < slice_end && ble.connected && !g_stop) {
                int n = hci_read_frame(&ble, frame, sizeof(frame), 120);
                if (n < 0) { ble_close(&ble); break; }
                if (n == 0) continue;
                if (frame[0] == 0x04 && frame[1] == 0x05 && n >= 7) {
                    uint16_t h = (uint16_t)(frame[4] | ((uint16_t)frame[5] << 8));
                    if (h == ble.handle) { ble_close(&ble); break; }
                } else if (frame[0] == 0x02 && n >= 5) {
                    uint16_t fl = (uint16_t)(frame[1] | ((uint16_t)frame[2] << 8));
                    if ((fl & 0x0fffu) != ble.handle) continue;
                    uint8_t pb = (uint8_t)((fl >> 12) & 3u);
                    const uint8_t *pay = frame + 5;
                    size_t plen = (size_t)(n - 5);
                    if (pb == 1) {
                        if (!ble.sdu_expected) continue;
                    } else {
                        if (plen < 4) continue;
                        ble.sdu_expected = (uint16_t)(pay[0] | ((uint16_t)pay[1] << 8));
                        ble.sdu_cid = (uint16_t)(pay[2] | ((uint16_t)pay[3] << 8));
                        ble.sdu_have = 0;
                        pay += 4;
                        plen -= 4;
                        if (ble.sdu_expected > sizeof(ble.sdu)) { ble.sdu_expected = 0; continue; }
                    }
                    if (ble.sdu_have + plen > ble.sdu_expected) { ble.sdu_expected = 0; continue; }
                    memcpy(ble.sdu + ble.sdu_have, pay, plen);
                    ble.sdu_have = (uint16_t)(ble.sdu_have + plen);
                    if (ble.sdu_have < ble.sdu_expected) continue;
                    uint16_t cid = ble.sdu_cid, slen = ble.sdu_expected;
                    ble.sdu_expected = 0;
                    if (cid == 0x0006) {
                        ble_handle_smp(&ble, ble.sdu, slen);
                    } else if (cid == 0x0004 && slen >= 3 && ble.sdu[0] == 0x1b) {
                        uint16_t ah = (uint16_t)(ble.sdu[1] | ((uint16_t)ble.sdu[2] << 8));
                        ble_dispatch_notification(&ble, ah, ble.sdu + 3, (size_t)(slen - 3));
                    } else if (cid == 0x0004 && slen >= 2 && ble.sdu[0] == 0x0b && ble.bat_val) {
                        if (ble.sdu[1] <= 100) {
                            ble.battery_level = ble.sdu[1];
                            ble.has_battery = true;
                            if (ble.kernel_attached) kernel_wireless_battery(ble.sdu[1], 0);
                        }
                    }
                }
            }
            if (ble.connected && ble.bat_val && now_mono() - ble.last_bat_poll >= 60.0) {
                uint8_t rreq[3] = {0x0a, (uint8_t)ble.bat_val, (uint8_t)(ble.bat_val >> 8)};
                (void)hci_send_l2cap(&ble, 0x0004, rreq, 3);
                ble.last_bat_poll = now_mono();
            }
            if (ble.connected) {
                battery_publisher_update(&nat, ble.has_battery, true, ble.battery_level, false, st.serial);
                st.mode = "wireless";
                st.ble_state = "connected";
                st.battery_level = ble.has_battery ? ble.battery_level : -1;
                st.charging = false;
                st.charge_ma = 0;
                st.iops_active = nat.active;
                st.iops_rc = (int)nat.last_rc;
                st.ble_rx_pkts = ble.rx_pkts;
                CoverBond tmp;
                st.bonded = load_bond(cover_addr, &tmp);
                write_status(&st);
                continue;
            }
        }

        /* Detached and not connected over BLE yet */
        battery_publisher_clear(&nat);
        st.mode = "detached";
        st.battery_level = -1;
        st.charging = false;
        st.charge_ma = 0;
        st.iops_active = false;

        if (!have_addr) {
            st.ble_state = "no_bound_identity";
            write_status(&st);
            sleep(2);
            continue;
        }

        if (needs_authentication) {
            CoverBond existing;
            if (!load_bond(cover_addr, &existing)) {
                st.ble_state = "authenticated_pairing_required";
                write_status(&st);
                sleep(2);
                continue;
            }
            needs_authentication = false;
        }
        if (now_mono() < next_ble_try) {
            st.ble_state = "scanning_wait";
            write_status(&st);
            usleep(500000);
            continue;
        }

        st.ble_state = "scanning";
        write_status(&st);
        if (ble_open_and_init(&ble)) {
            uint8_t atype = 0;
            if (ble_scan_for_cover(&ble, cover_addr, &atype, false)) {
                st.ble_state = "connecting";
                write_status(&st);
                if (ble_connect(&ble, cover_addr, atype)) {
                    st.ble_state = "pairing";
                    write_status(&st);
                    bool encrypted = ble_encrypt_link(&ble);
                    needs_authentication = record_association(&st, &ble);
                    if (encrypted) {
                        st.ble_state = "discovering";
                        write_status(&st);
                        if (ble_discover_and_subscribe(&ble) &&
                            kernel_wireless_attach(st.serial, ble.report_map, ble.map_length) == 0) {
                            ble.kernel_attached = true;
                            st.ble_connects++;
                            if (ble.has_battery) {
                                kernel_wireless_battery((uint8_t)ble.battery_level, 0);
                                battery_publisher_update(&nat, true, true, ble.battery_level,
                                                         false, st.serial);
                            }
                            continue;
                        }
                    }
                }
            }
            ble_close(&ble);
        } else {
            st.ble_state = "blth_busy";
        }
        next_ble_try = now_mono() + 3.0;
        write_status(&st);
    }

    ble_close(&ble);
    if (ctl_fd >= 0) {
        close(ctl_fd);
        unlink(CTL_SOCK_PATH);
    }
    if (native_bt_uart) coverd_bt_shutdown();
    battery_publisher_clear(&nat);
    return 0;
}
