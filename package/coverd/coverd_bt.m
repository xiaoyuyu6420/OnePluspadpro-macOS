// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native macOS CoreBluetooth + IOBluetooth dual-mode cover manager & BT CLI.
#import <Foundation/Foundation.h>
#import <CoreBluetooth/CoreBluetooth.h>
#import <IOBluetooth/IOBluetooth.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <ctype.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "coverd_bt.h"

static void normalize_mac(const char *in, char out[18]) {
    if (!in) { out[0] = '\0'; return; }
    size_t j = 0;
    for (size_t i = 0; in[i] && j < 17; ++i) {
        char c = in[i];
        if (c == '-') c = ':';
        out[j++] = (char)tolower((unsigned char)c);
    }
    out[j] = '\0';
}

static void mac_to_dash(const char *in, char out[18]) {
    normalize_mac(in, out);
    for (size_t i = 0; out[i]; ++i) {
        if (out[i] == ':') out[i] = '-';
    }
}

#define COVER_BLE_UUID_PATH "/private/var/ngpu/etc/cover-ble-uuid.txt"

static void save_cover_uuid(NSUUID *uid) {
    if (!uid) return;
    NSString *s = uid.UUIDString;
    if (s.length != 36) return;
    (void)mkdir("/private/var/ngpu/etc", 0755);
    FILE *f = fopen(COVER_BLE_UUID_PATH, "w");
    if (f) {
        fprintf(f, "%s\n", [s UTF8String]);
        fclose(f);
    }
}

static NSUUID *load_cover_uuid(void) {
    FILE *f = fopen(COVER_BLE_UUID_PATH, "r");
    if (!f) return nil;
    char buf[64] = {0};
    if (fgets(buf, sizeof(buf), f)) {
        size_t len = strlen(buf);
        while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r' || buf[len - 1] == ' ')) {
            buf[--len] = '\0';
        }
    }
    fclose(f);
    if (strlen(buf) != 36) return nil;
    return [[NSUUID alloc] initWithUUIDString:[NSString stringWithUTF8String:buf]];
}

static bool is_cover_name(NSString *name) {
    if (!name || name.length == 0) return false;
    NSString *low = [name lowercaseString];
    return ([low containsString:@"oneplus"] ||
            [low containsString:@"oppo"] ||
            [low containsString:@"aprc"]) &&
           [low containsString:@"keyboard"];
}

/* ---------- IOBluetooth preference C symbols (used by macOS Settings / blueutil) ---------- */

typedef int (*iobt_pref_get_fn)(void);
typedef void (*iobt_pref_set_fn)(int);

static int iobt_get_power(void) {
    iobt_pref_get_fn fn = (iobt_pref_get_fn)dlsym(RTLD_DEFAULT, "IOBluetoothPreferenceGetControllerPowerState");
    return fn ? fn() : -1;
}

static int iobt_set_power(int on) {
    iobt_pref_set_fn fn = (iobt_pref_set_fn)dlsym(RTLD_DEFAULT, "IOBluetoothPreferenceSetControllerPowerState");
    if (!fn) return -1;
    fn(on ? 1 : 0);
    return 0;
}

static int iobt_get_discoverable(void) {
    iobt_pref_get_fn fn = (iobt_pref_get_fn)dlsym(RTLD_DEFAULT, "IOBluetoothPreferenceGetDiscoverableState");
    return fn ? fn() : -1;
}

static int iobt_set_discoverable(int on) {
    iobt_pref_set_fn fn = (iobt_pref_set_fn)dlsym(RTLD_DEFAULT, "IOBluetoothPreferenceSetDiscoverableState");
    if (!fn) return -1;
    fn(on ? 1 : 0);
    return 0;
}

/* ---------- CoreBluetooth Private CBPairingAgent SPI ---------- */

@protocol CoverCBPairingAgentDelegate <NSObject>
@optional
- (void)pairingAgent:(id)pairingAgent peerDidCompletePairing:(CBPeer *)peer;
- (void)pairingAgent:(id)pairingAgent peerDidFailToCompletePairing:(CBPeer *)peer error:(NSError *)error;
- (void)pairingAgent:(id)pairingAgent peerDidUnpair:(CBPeer *)peer;
- (void)pairingAgent:(id)pairingAgent peerDidRequestPairing:(CBPeer *)peer type:(NSInteger)pairingType passkey:(NSNumber *)passkey;
@end

static id cb_shared_pairing_agent(CBCentralManager *cm) {
    if (!cm) return nil;
    SEL sel = NSSelectorFromString(@"sharedPairingAgent");
    if (![cm respondsToSelector:sel]) return nil;
    return ((id (*)(id, SEL))objc_msgSend)(cm, sel);
}

static BOOL cb_agent_is_paired(id agent, CBPeer *peer) {
    if (!agent || !peer) return NO;
    SEL sel = NSSelectorFromString(@"isPeerPaired:");
    if (![agent respondsToSelector:sel]) return NO;
    return ((BOOL (*)(id, SEL, id))objc_msgSend)(agent, sel, peer);
}

static NSArray *cb_agent_paired_peers(id agent) {
    if (!agent) return @[];
    SEL sel = NSSelectorFromString(@"retrievePairedPeers");
    if (![agent respondsToSelector:sel]) return @[];
    NSArray *arr = ((id (*)(id, SEL))objc_msgSend)(agent, sel);
    return arr ?: @[];
}

static void cb_agent_set_delegate(id agent, id del) {
    if (!agent) return;
    SEL sel = NSSelectorFromString(@"setDelegate:");
    if ([agent respondsToSelector:sel]) {
        ((void (*)(id, SEL, id))objc_msgSend)(agent, sel, del);
    }
}

static void cb_agent_pair(id agent, CBPeer *peer) {
    if (!agent || !peer) return;
    SEL sel = NSSelectorFromString(@"pairPeer:");
    if ([agent respondsToSelector:sel]) {
        ((void (*)(id, SEL, id))objc_msgSend)(agent, sel, peer);
    }
}

static void cb_agent_unpair(id agent, CBPeer *peer) {
    if (!agent || !peer) return;
    SEL sel = NSSelectorFromString(@"unpairPeer:");
    if ([agent respondsToSelector:sel]) {
        ((void (*)(id, SEL, id))objc_msgSend)(agent, sel, peer);
    }
}

static void cb_agent_respond(id agent, CBPeer *peer, NSInteger type, BOOL accept, NSDictionary *data) {
    if (!agent || !peer) return;
    SEL sel = NSSelectorFromString(@"respondToPairingRequest:type:accept:data:");
    if ([agent respondsToSelector:sel]) {
        ((void (*)(id, SEL, id, NSInteger, BOOL, id))objc_msgSend)(agent, sel, peer, type, accept, data);
    }
}

static coverd_bt_hid_cb g_hid_cb;

void coverd_bt_set_hid_callback(coverd_bt_hid_cb cb) {
    __atomic_store_n(&g_hid_cb, cb, __ATOMIC_RELEASE);
}

/* ---------- CoreBluetooth BLE Central Manager Delegate ---------- */

@interface CoverBtCentral : NSObject <CBCentralManagerDelegate, CBPeripheralDelegate, CoverCBPairingAgentDelegate>
@property (nonatomic, strong) CBCentralManager *central;
@property (nonatomic, strong) id pairingAgent;
@property (nonatomic, strong) CBPeripheral *activePeripheral;
@property (nonatomic, strong) NSMutableDictionary<NSUUID *, CBPeripheral *> *found;
@property (nonatomic, strong) NSMutableDictionary<NSValue *, NSNumber *> *reportIds;
@property (nonatomic, assign) CBManagerState state;
@property (nonatomic, assign) BOOL verbose;
@property (nonatomic, assign) BOOL connectToCover;
@property (nonatomic, assign) BOOL inspectGatt;
@property (nonatomic, assign) BOOL isScanning;
@property (nonatomic, assign) BOOL connected;
@property (nonatomic, assign) BOOL paired;
@property (nonatomic, assign) BOOL pairRequested;
@property (nonatomic, assign) BOOL mapRead;
@property (nonatomic, assign) int batteryLevel;
@property (nonatomic, assign) uint32_t hidSubscribedCount;
@property (nonatomic, assign) uint32_t rxPackets;
@property (nonatomic, assign) uint32_t connectCount;
@property (nonatomic, assign) NSTimeInterval lastConnectAttempt;
@property (nonatomic, copy) NSString *targetHint;
@property (nonatomic, copy) NSString *lastEvent;
@end

@implementation CoverBtCentral

- (instancetype)initWithVerbose:(BOOL)verbose queue:(dispatch_queue_t)queue {
    self = [super init];
    if (self) {
        _verbose = verbose;
        _found = [NSMutableDictionary dictionary];
        _reportIds = [NSMutableDictionary dictionary];
        _batteryLevel = -1;
        _lastEvent = @"init";
        _central = [[CBCentralManager alloc] initWithDelegate:self queue:queue];
        _pairingAgent = cb_shared_pairing_agent(_central);
        cb_agent_set_delegate(_pairingAgent, self);
    }
    return self;
}

- (instancetype)initWithVerbose:(BOOL)verbose {
    return [self initWithVerbose:verbose queue:nil];
}

- (void)triggerPairingIfNeeded:(CBPeripheral *)peripheral {
    if (!peripheral || !self.pairingAgent) return;
    if (cb_agent_is_paired(self.pairingAgent, peripheral)) {
        self.paired = YES;
        return;
    }
    if (self.pairRequested) return;
    self.pairRequested = YES;
    self.lastEvent = @"pairing_requested";
    if (self.verbose) {
        printf("BLE_PAIR_REQUEST uuid=%s\n", [peripheral.identifier.UUIDString UTF8String]);
        fflush(stdout);
    }
    cb_agent_pair(self.pairingAgent, peripheral);
}

- (void)pairingAgent:(id)pairingAgent
peerDidRequestPairing:(CBPeer *)peer
                type:(NSInteger)pairingType
             passkey:(NSNumber *)passkey {
    if (self.verbose) {
        printf("BLE_PAIR_PROMPT uuid=%s type=%ld passkey=%s -> accepting\n",
               [peer.identifier.UUIDString UTF8String], (long)pairingType,
               passkey ? [[passkey description] UTF8String] : "none");
        fflush(stdout);
    }
    cb_agent_respond(pairingAgent, peer, pairingType, YES, nil);
}

- (void)pairingAgent:(id)pairingAgent peerDidCompletePairing:(CBPeer *)peer {
    (void)pairingAgent;
    self.paired = YES;
    self.lastEvent = @"paired";
    if (self.verbose) {
        printf("BLE_PAIR_COMPLETE uuid=%s\n", [peer.identifier.UUIDString UTF8String]);
        fflush(stdout);
    }
    if (self.activePeripheral && [self.activePeripheral.identifier isEqual:peer.identifier]) {
        if (self.inspectGatt) {
            [self.activePeripheral discoverServices:nil];
        } else {
            [self.activePeripheral discoverServices:@[[CBUUID UUIDWithString:@"180F"],
                                                      [CBUUID UUIDWithString:@"1812"],
                                                      [CBUUID UUIDWithString:@"180A"]]];
        }
    }
}

- (void)pairingAgent:(id)pairingAgent peerDidFailToCompletePairing:(CBPeer *)peer error:(NSError *)error {
    (void)pairingAgent;
    self.pairRequested = NO;
    self.lastEvent = @"pair_failed";
    if (self.verbose) {
        printf("BLE_PAIR_FAILED uuid=%s err=%s\n",
               [peer.identifier.UUIDString UTF8String],
               error ? [[error description] UTF8String] : "none");
        fflush(stdout);
    }
}

- (void)pairingAgent:(id)pairingAgent peerDidUnpair:(CBPeer *)peer {
    (void)pairingAgent;
    if (self.activePeripheral && [self.activePeripheral.identifier isEqual:peer.identifier]) {
        self.paired = NO;
        self.pairRequested = NO;
    }
    if (self.verbose) {
        printf("BLE_UNPAIRED uuid=%s\n", [peer.identifier.UUIDString UTF8String]);
        fflush(stdout);
    }
}

- (void)centralManagerDidUpdateState:(CBCentralManager *)central {
    self.state = central.state;
    if (self.verbose) {
        printf("BLE CBCentralManager state=%ld (%s)\n", (long)self.state,
               self.state == CBManagerStatePoweredOn ? "PoweredOn" :
               self.state == CBManagerStatePoweredOff ? "PoweredOff" : "Other");
        fflush(stdout);
    } else {
        fprintf(stderr, "coverd_bt: state=%ld\n", (long)self.state);
        fflush(stderr);
    }
}

- (BOOL)matchesTargetPeripheral:(CBPeripheral *)peripheral name:(NSString *)name hasHid:(BOOL)hasHid {
    if (self.targetHint.length > 0) {
        if ([peripheral.identifier.UUIDString caseInsensitiveCompare:self.targetHint] == NSOrderedSame) {
            return YES;
        }
        if (name && [[name lowercaseString] containsString:[self.targetHint lowercaseString]]) {
            return YES;
        }
    }
    if (is_cover_name(name)) return YES;
    // In interactive CLI mode with an explicit MAC/hint like "hid", allow matching any 0x1812 HID peripheral
    if (self.inspectGatt && hasHid && self.targetHint.length > 0 &&
        [self.targetHint caseInsensitiveCompare:@"hid"] == NSOrderedSame) {
        return YES;
    }
    return NO;
}

- (void)centralManager:(CBCentralManager *)central
 didDiscoverPeripheral:(CBPeripheral *)peripheral
     advertisementData:(NSDictionary<NSString *, id> *)advertisementData
                  RSSI:(NSNumber *)RSSI {
    NSString *name = peripheral.name ?: advertisementData[CBAdvertisementDataLocalNameKey];
    NSArray<CBUUID *> *svcs = advertisementData[CBAdvertisementDataServiceUUIDsKey];
    NSNumber *conn = advertisementData[CBAdvertisementDataIsConnectable];
    BOOL hasHid = NO;
    NSMutableString *svcStr = [NSMutableString string];
    for (CBUUID *u in svcs) {
        if (svcStr.length > 0) [svcStr appendString:@","];
        [svcStr appendString:u.UUIDString];
        if ([[u.UUIDString uppercaseString] isEqualToString:@"1812"]) hasHid = YES;
    }
    BOOL isNew = (self.found[peripheral.identifier] == nil);
    self.found[peripheral.identifier] = peripheral;
    if (self.verbose && (isNew || hasHid || is_cover_name(name))) {
        printf("BLE_FOUND uuid=%s rssi=%d conn=%d hid=%d svcs=[%s] name=%s\n",
               [peripheral.identifier.UUIDString UTF8String],
               [RSSI intValue], conn ? [conn intValue] : -1, hasHid ? 1 : 0,
               [svcStr UTF8String],
               name ? [name UTF8String] : "<unnamed>");
        fflush(stdout);
    }
    if (self.connectToCover && !self.connected &&
        [self matchesTargetPeripheral:peripheral name:name hasHid:hasHid]) {
        NSTimeInterval now = [NSDate timeIntervalSinceReferenceDate];
        if (!self.activePeripheral || (now - self.lastConnectAttempt >= 3.0)) {
            if (self.verbose) {
                printf("BLE_CONNECTING uuid=%s name=%s\n",
                       [peripheral.identifier.UUIDString UTF8String],
                       name ? [name UTF8String] : "<unnamed>");
                fflush(stdout);
            } else {
                fprintf(stderr, "coverd_bt: discovered cover uuid=%s name=%s -> connecting\n",
                        [peripheral.identifier.UUIDString UTF8String],
                        name ? [name UTF8String] : "<unnamed>");
                fflush(stderr);
            }
            self.activePeripheral = peripheral;
            self.activePeripheral.delegate = self;
            self.lastConnectAttempt = now;
            self.lastEvent = @"connecting";
            [central stopScan];
            self.isScanning = NO;
            [central connectPeripheral:peripheral options:nil];
        }
    }
}

- (void)centralManager:(CBCentralManager *)central didConnectPeripheral:(CBPeripheral *)peripheral {
    self.isScanning = NO;
    [central stopScan];
    if (!self.verbose && !self.connectToCover) {
        fprintf(stderr, "coverd_bt: ignoring stale connect while wired uuid=%s -> cancel\n",
                [peripheral.identifier.UUIDString UTF8String]);
        fflush(stderr);
        [central cancelPeripheralConnection:peripheral];
        self.activePeripheral = nil;
        self.connected = NO;
        return;
    }
    self.connected = YES;
    self.connectCount += 1;
    self.pairRequested = NO;
    self.hidSubscribedCount = 0;
    [self.reportIds removeAllObjects];
    self.paired = cb_agent_is_paired(self.pairingAgent, peripheral);
    self.lastEvent = @"connected";
    save_cover_uuid(peripheral.identifier);
    if (self.verbose) {
        printf("BLE_CONNECTED uuid=%s name=%s paired=%d\n",
               [peripheral.identifier.UUIDString UTF8String],
               peripheral.name ? [peripheral.name UTF8String] : "<unnamed>",
               self.paired ? 1 : 0);
        fflush(stdout);
    } else {
        fprintf(stderr, "coverd_bt: connected uuid=%s name=%s paired=%d\n",
                [peripheral.identifier.UUIDString UTF8String],
                peripheral.name ? [peripheral.name UTF8String] : "<unnamed>",
                self.paired ? 1 : 0);
        fflush(stderr);
    }
    peripheral.delegate = self;
    if (!self.paired) {
        [self triggerPairingIfNeeded:peripheral];
    }
    if (self.inspectGatt) {
        [peripheral discoverServices:nil];
    } else {
        // Discover Battery (180F), HID (1812), and Device Info (180A) so we can
        // subscribe to 0x2A4D reports (Keyboard, Consumer, 5-finger PTP trackpad)
        // and 0x2A19 battery over stock macOS bluetoothd.
        [peripheral discoverServices:@[[CBUUID UUIDWithString:@"180F"],
                                       [CBUUID UUIDWithString:@"1812"],
                                       [CBUUID UUIDWithString:@"180A"]]];
    }
}

- (void)centralManager:(CBCentralManager *)central
didFailToConnectPeripheral:(CBPeripheral *)peripheral
                 error:(NSError *)error {
    (void)central;
    self.connected = NO;
    self.hidSubscribedCount = 0;
    [self.reportIds removeAllObjects];
    self.activePeripheral = nil;
    self.lastEvent = @"connect_failed";
    if (self.verbose) {
        printf("BLE_CONNECT_FAILED uuid=%s err=%s\n",
               [peripheral.identifier.UUIDString UTF8String],
               error ? [[error description] UTF8String] : "none");
        fflush(stdout);
    } else {
        fprintf(stderr, "coverd_bt: connect_failed uuid=%s err=%s\n",
                [peripheral.identifier.UUIDString UTF8String],
                error ? [[error description] UTF8String] : "none");
        fflush(stderr);
    }
}

- (void)centralManager:(CBCentralManager *)central
didDisconnectPeripheral:(CBPeripheral *)peripheral
                 error:(NSError *)error {
    (void)central;
    self.connected = NO;
    self.hidSubscribedCount = 0;
    [self.reportIds removeAllObjects];
    self.activePeripheral = nil;
    self.lastEvent = @"disconnected";
    if (self.verbose) {
        printf("BLE_DISCONNECTED uuid=%s err=%s\n",
               [peripheral.identifier.UUIDString UTF8String],
               error ? [[error description] UTF8String] : "none");
        fflush(stdout);
    } else {
        fprintf(stderr, "coverd_bt: disconnected uuid=%s err=%s\n",
                [peripheral.identifier.UUIDString UTF8String],
                error ? [[error description] UTF8String] : "none");
        fflush(stderr);
    }
}

- (void)peripheral:(CBPeripheral *)peripheral didDiscoverServices:(NSError *)error {
    if (error) {
        if (self.verbose) {
            printf("BLE_SERVICES_ERR %s\n", [[error description] UTF8String]);
            fflush(stdout);
        }
        return;
    }
    for (CBService *svc in peripheral.services) {
        if (self.verbose) {
            printf("BLE_SVC %s\n", [svc.UUID.UUIDString UTF8String]);
            fflush(stdout);
        }
        [peripheral discoverCharacteristics:nil forService:svc];
    }
}

- (void)peripheral:(CBPeripheral *)peripheral
didDiscoverCharacteristicsForService:(CBService *)service
             error:(NSError *)error {
    if (error) {
        if (self.verbose) {
            printf("BLE_CHARS_ERR svc=%s err=%s\n",
                   [service.UUID.UUIDString UTF8String], [[error description] UTF8String]);
            fflush(stdout);
        }
        return;
    }
    for (CBCharacteristic *ch in service.characteristics) {
        NSString *u = [ch.UUID.UUIDString uppercaseString];
        if (self.verbose) {
            printf("BLE_CHAR svc=%s char=%s props=0x%lx\n",
                   [service.UUID.UUIDString UTF8String],
                   [u UTF8String], (unsigned long)ch.properties);
            fflush(stdout);
        }
        if (self.inspectGatt) {
            [peripheral discoverDescriptorsForCharacteristic:ch];
            if ([u isEqualToString:@"2A4B"] || [u isEqualToString:@"2A19"] ||
                [u isEqualToString:@"2A4A"] || [u isEqualToString:@"2A4E"] ||
                [u isEqualToString:@"2A50"] || [u isEqualToString:@"2A29"] ||
                [u isEqualToString:@"2A24"] || [u isEqualToString:@"2A26"]) {
                [peripheral readValueForCharacteristic:ch];
            }
            if (([u isEqualToString:@"2A19"] || [u isEqualToString:@"2A4D"]) &&
                (ch.properties & CBCharacteristicPropertyNotify)) {
                [peripheral setNotifyValue:YES forCharacteristic:ch];
            }
        } else {
            if ([u isEqualToString:@"2A19"]) {
                [peripheral readValueForCharacteristic:ch];
                if (ch.properties & CBCharacteristicPropertyNotify) {
                    [peripheral setNotifyValue:YES forCharacteristic:ch];
                }
            } else if ([u isEqualToString:@"2A4E"]) {
                // Ensure Report Protocol mode (0x01)
                uint8_t reportMode = 0x01;
                NSData *md = [NSData dataWithBytes:&reportMode length:1];
                if (ch.properties & CBCharacteristicPropertyWriteWithoutResponse) {
                    [peripheral writeValue:md forCharacteristic:ch type:CBCharacteristicWriteWithoutResponse];
                }
            } else if ([u isEqualToString:@"2A4D"]) {
                [peripheral discoverDescriptorsForCharacteristic:ch];
            }
        }
    }
}

- (void)peripheral:(CBPeripheral *)peripheral
didDiscoverDescriptorsForCharacteristic:(CBCharacteristic *)characteristic
             error:(NSError *)error {
    if (error) return;
    for (CBDescriptor *d in characteristic.descriptors) {
        NSString *du = [d.UUID.UUIDString uppercaseString];
        if (self.verbose) {
            printf("BLE_DESC char=%s desc=%s\n",
                   [characteristic.UUID.UUIDString UTF8String], [du UTF8String]);
            fflush(stdout);
        }
        if ([du isEqualToString:@"2908"] || (self.verbose && [du isEqualToString:@"2902"])) {
            [peripheral readValueForDescriptor:d];
        }
    }
}

- (void)peripheral:(CBPeripheral *)peripheral
didUpdateValueForDescriptor:(CBDescriptor *)descriptor
             error:(NSError *)error {
    NSString *du = [descriptor.UUID.UUIDString uppercaseString];
    if (error) {
        if (self.verbose) {
            printf("BLE_DESC_ERR char=%s desc=%s err=%s\n",
                   [descriptor.characteristic.UUID.UUIDString UTF8String],
                   [du UTF8String],
                   [[error description] UTF8String]);
            fflush(stdout);
        }
        if (error.code == CBATTErrorInsufficientAuthentication ||
            error.code == CBATTErrorInsufficientEncryption) {
            [self triggerPairingIfNeeded:peripheral];
        }
        return;
    }
    id val = descriptor.value;
    if ([du isEqualToString:@"2908"] && [val isKindOfClass:[NSData class]]) {
        NSData *d = (NSData *)val;
        if (d.length >= 2) {
            const uint8_t *b = (const uint8_t *)d.bytes;
            uint8_t repId = b[0];
            uint8_t repType = b[1];
            CBCharacteristic *ch = descriptor.characteristic;
            if (repType == 1 && (ch.properties & CBCharacteristicPropertyNotify)) {
                NSValue *key = [NSValue valueWithPointer:(__bridge const void *)ch];
                if (!self.reportIds[key]) {
                    self.reportIds[key] = @(repId);
                    self.hidSubscribedCount += 1;
                }
                if (!self.inspectGatt) {
                    fprintf(stderr, "coverd_bt: subscribe 2A4D repId=%u count=%u\n",
                            (unsigned)repId, self.hidSubscribedCount);
                    fflush(stderr);
                    [peripheral setNotifyValue:YES forCharacteristic:ch];
                }
            }
        }
    }
    if (!self.verbose) return;
    if ([val isKindOfClass:[NSData class]]) {
        NSData *d = (NSData *)val;
        printf("BLE_DESC_VAL char=%s desc=%s hex=",
               [descriptor.characteristic.UUID.UUIDString UTF8String],
               [descriptor.UUID.UUIDString UTF8String]);
        const uint8_t *b = (const uint8_t *)d.bytes;
        for (NSUInteger i = 0; i < d.length; ++i) printf("%02x", b[i]);
        printf("\n");
    } else {
        printf("BLE_DESC_VAL char=%s desc=%s val=%s\n",
               [descriptor.characteristic.UUID.UUIDString UTF8String],
               [descriptor.UUID.UUIDString UTF8String],
               val ? [[val description] UTF8String] : "null");
    }
    fflush(stdout);
}

- (void)peripheral:(CBPeripheral *)peripheral
didUpdateValueForCharacteristic:(CBCharacteristic *)characteristic
             error:(NSError *)error {
    NSString *u = [characteristic.UUID.UUIDString uppercaseString];
    if (error) {
        if (self.verbose) {
            printf("BLE_VAL_ERR char=%s err=%s\n", [u UTF8String], [[error description] UTF8String]);
            fflush(stdout);
        }
        if (error.code == CBATTErrorInsufficientAuthentication ||
            error.code == CBATTErrorInsufficientEncryption) {
            [self triggerPairingIfNeeded:peripheral];
        }
        return;
    }
    NSData *d = characteristic.value;
    if ([u isEqualToString:@"2A19"] && d.length >= 1) {
        uint8_t pct = ((const uint8_t *)d.bytes)[0];
        if (pct <= 100) {
            if (!self.verbose && self.batteryLevel != (int)pct) {
                fprintf(stderr, "coverd_bt: battery=%u%%\n", (unsigned)pct);
                fflush(stderr);
            }
            self.batteryLevel = (int)pct;
        }
    } else if ([u isEqualToString:@"2A4D"] && d.length > 0 && !self.inspectGatt) {
        NSValue *key = [NSValue valueWithPointer:(__bridge const void *)characteristic];
        NSNumber *repNum = self.reportIds[key];
        coverd_bt_hid_cb cb = __atomic_load_n(&g_hid_cb, __ATOMIC_ACQUIRE);
        if (repNum && cb) {
            self.rxPackets += 1;
            if (!self.verbose && self.rxPackets <= 10) {
                fprintf(stderr, "coverd_bt: rx #%u repId=%u len=%lu hex=",
                        self.rxPackets, (unsigned)[repNum unsignedCharValue], (unsigned long)d.length);
                const uint8_t *b = (const uint8_t *)d.bytes;
                for (NSUInteger i = 0; i < d.length && i < 32; ++i) fprintf(stderr, "%02x", b[i]);
                fprintf(stderr, "\n");
                fflush(stderr);
            }
            cb((uint8_t)[repNum unsignedCharValue], (const uint8_t *)d.bytes, d.length);
        }
    }
    if ([u isEqualToString:@"2A4B"]) {
        self.mapRead = YES;
        self.lastEvent = @"report_map_read";
    }
    if (self.verbose) {
        printf("BLE_VAL char=%s len=%lu hex=", [u UTF8String], (unsigned long)d.length);
        const uint8_t *b = (const uint8_t *)d.bytes;
        for (NSUInteger i = 0; i < d.length; ++i) printf("%02x", b[i]);
        printf("\n");
        fflush(stdout);
    }
}

@end

/* ---------- IOBluetooth Classic Inquiry & Pairing Delegates ---------- */

@interface CoverClassicInq : NSObject <IOBluetoothDeviceInquiryDelegate>
@property (nonatomic, assign) BOOL done;
@end

@implementation CoverClassicInq
- (void)deviceInquiryDeviceFound:(IOBluetoothDeviceInquiry *)sender device:(IOBluetoothDevice *)device {
    (void)sender;
    printf("CLASSIC_FOUND addr=%s name=%s paired=%d connected=%d\n",
           device.addressString ? [device.addressString UTF8String] : "?",
           device.name ? [device.name UTF8String] : "<unnamed>",
           device.isPaired ? 1 : 0, device.isConnected ? 1 : 0);
    fflush(stdout);
}
- (void)deviceInquiryComplete:(IOBluetoothDeviceInquiry *)sender error:(IOReturn)error aborted:(BOOL)aborted {
    (void)sender;
    printf("CLASSIC_INQ_DONE err=0x%x aborted=%d\n", (unsigned)error, aborted ? 1 : 0);
    fflush(stdout);
    self.done = YES;
}
@end

@interface CoverClassicPair : NSObject <IOBluetoothDevicePairDelegate>
@property (nonatomic, assign) BOOL done;
@property (nonatomic, assign) IOReturn result;
@end

@implementation CoverClassicPair
- (void)devicePairingStarted:(id)sender { (void)sender; printf("PAIR_STARTED\n"); fflush(stdout); }
- (void)devicePairingConnecting:(id)sender { (void)sender; printf("PAIR_CONNECTING\n"); fflush(stdout); }
- (void)devicePairingConnected:(id)sender { (void)sender; printf("PAIR_CONNECTED\n"); fflush(stdout); }
- (void)devicePairingUserConfirmationRequest:(id)sender numericValue:(BluetoothNumericValue)numericValue {
    printf("PAIR_CONFIRM numeric=%06u -> accepting\n", (unsigned)numericValue);
    fflush(stdout);
    [(IOBluetoothDevicePair *)sender replyUserConfirmation:YES];
}
- (void)devicePairingFinished:(id)sender error:(IOReturn)error {
    (void)sender;
    printf("PAIR_FINISHED err=0x%x\n", (unsigned)error);
    fflush(stdout);
    self.result = error;
    self.done = YES;
}
@end

/* ---------- CLI entrypoints ---------- */

int coverd_bt_cli_status(void) {
    @autoreleasepool {
        printf("IOBluetoothPreference power=%d discoverable=%d\n",
               iobt_get_power(), iobt_get_discoverable());

        IOBluetoothHostController *hc = [IOBluetoothHostController defaultController];
        printf("IOBluetoothHostController addr=%s name=%s power=%d\n",
               hc.addressAsString ? [hc.addressAsString UTF8String] : "null",
               hc.nameAsString ? [hc.nameAsString UTF8String] : "null",
               (int)hc.powerState);

        NSArray *paired = [IOBluetoothDevice pairedDevices];
        printf("Paired devices: %lu\n", (unsigned long)paired.count);
        for (IOBluetoothDevice *d in paired) {
            printf("  PAIRED addr=%s name=%s connected=%d\n",
                   d.addressString ? [d.addressString UTF8String] : "?",
                   d.name ? [d.name UTF8String] : "<unnamed>",
                   d.isConnected ? 1 : 0);
        }

        CoverBtCentral *cb = [[CoverBtCentral alloc] initWithVerbose:YES];
        NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:3.0];
        while (cb.state == CBManagerStateUnknown && [deadline timeIntervalSinceNow] > 0) {
            [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                                     beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
        }
        NSArray<CBPeripheral *> *hidConn =
            [cb.central retrieveConnectedPeripheralsWithServices:@[[CBUUID UUIDWithString:@"1812"]]];
        printf("Connected BLE HID (0x1812) peripherals: %lu\n", (unsigned long)hidConn.count);
        for (CBPeripheral *p in hidConn) {
            printf("  BLE_HID_CONNECTED uuid=%s name=%s state=%ld paired=%d\n",
                   [p.identifier.UUIDString UTF8String],
                   p.name ? [p.name UTF8String] : "<unnamed>",
                   (long)p.state,
                   cb_agent_is_paired(cb.pairingAgent, p) ? 1 : 0);
        }
        NSArray *blePaired = cb_agent_paired_peers(cb.pairingAgent);
        printf("Paired BLE peers (CBPairingAgent): %lu\n", (unsigned long)blePaired.count);
        for (CBPeer *peer in blePaired) {
            NSString *uid = peer.identifier ? peer.identifier.UUIDString : @"?";
            NSString *nm = [peer respondsToSelector:@selector(name)] ? [(id)peer name] : nil;
            printf("  BLE_PAIRED uuid=%s name=%s\n",
                   [uid UTF8String], nm ? [nm UTF8String] : "<unnamed>");
        }
        return 0;
    }
}

int coverd_bt_cli_power(int on) {
    @autoreleasepool {
        int before = iobt_get_power();
        int target = on ? 1 : 0;
        if (iobt_set_power(target) != 0) {
            fprintf(stderr, "IOBluetoothPreferenceSetControllerPowerState unavailable\n");
            return 1;
        }
        NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:6.0];
        int cur = before;
        while ([deadline timeIntervalSinceNow] > 0) {
            [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                                     beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.1]];
            cur = iobt_get_power();
            if (cur == target) break;
        }
        CoverBtCentral *cb = [[CoverBtCentral alloc] initWithVerbose:NO];
        NSDate *cbwait = [NSDate dateWithTimeIntervalSinceNow:3.0];
        CBManagerState want = target ? CBManagerStatePoweredOn : CBManagerStatePoweredOff;
        while (cb.state != want && [cbwait timeIntervalSinceNow] > 0) {
            [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                                     beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
        }
        printf("BT power: before=%d target=%d after=%d cb_state=%ld\n",
               before, target, cur, (long)cb.state);
        return (cur == target && cb.state == want) ? 0 : 2;
    }
}

int coverd_bt_cli_discoverable(int on) {
    @autoreleasepool {
        int before = iobt_get_discoverable();
        int target = on ? 1 : 0;
        if (iobt_set_discoverable(target) != 0) {
            fprintf(stderr, "IOBluetoothPreferenceSetDiscoverableState unavailable\n");
            return 1;
        }
        NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:3.0];
        int cur = before;
        while ([deadline timeIntervalSinceNow] > 0) {
            [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                                     beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.1]];
            cur = iobt_get_discoverable();
            if (cur == target) break;
        }
        printf("BT discoverable: before=%d target=%d after=%d\n", before, target, cur);
        return cur == target ? 0 : 2;
    }
}

int coverd_bt_cli_scan(int seconds) {
    @autoreleasepool {
        if (seconds < 1) seconds = 5;
        if (seconds > 30) seconds = 30;
        CoverBtCentral *cb = [[CoverBtCentral alloc] initWithVerbose:YES];
        NSDate *readyBy = [NSDate dateWithTimeIntervalSinceNow:3.0];
        while (cb.state != CBManagerStatePoweredOn && [readyBy timeIntervalSinceNow] > 0) {
            [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                                     beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
        }
        if (cb.state == CBManagerStatePoweredOn) {
            [cb.central scanForPeripheralsWithServices:nil
                                               options:@{CBCentralManagerScanOptionAllowDuplicatesKey: @NO}];
        }
        CoverClassicInq *inqDel = [[CoverClassicInq alloc] init];
        IOBluetoothDeviceInquiry *inq = [IOBluetoothDeviceInquiry inquiryWithDelegate:inqDel];
        inq.inquiryLength = (uint8_t)(seconds < 10 ? seconds : 10);
        IOReturn irc = [inq start];
        printf("Classic inquiry start rc=0x%x\n", (unsigned)irc);
        fflush(stdout);

        NSDate *end = [NSDate dateWithTimeIntervalSinceNow:(double)seconds];
        while ([end timeIntervalSinceNow] > 0) {
            [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                                     beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.1]];
        }
        [cb.central stopScan];
        [inq stop];
        return 0;
    }
}

int coverd_bt_cli_pair(const char *mac_str, bool is_ble) {
    @autoreleasepool {
        if (is_ble) {
            CoverBtCentral *cb = [[CoverBtCentral alloc] initWithVerbose:YES];
            cb.connectToCover = YES;
            cb.inspectGatt = YES;
            if (mac_str) cb.targetHint = [NSString stringWithUTF8String:mac_str];
            NSDate *readyBy = [NSDate dateWithTimeIntervalSinceNow:3.0];
            while (cb.state != CBManagerStatePoweredOn && [readyBy timeIntervalSinceNow] > 0) {
                [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                                         beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
            }
            if (cb.state != CBManagerStatePoweredOn) {
                fprintf(stderr, "CBCentralManager not powered on (state=%ld)\n", (long)cb.state);
                return 1;
            }
            // Check if already connected via macOS HID or if targetHint is a known UUID.
            NSArray<CBPeripheral *> *already =
                [cb.central retrieveConnectedPeripheralsWithServices:@[[CBUUID UUIDWithString:@"1812"]]];
            for (CBPeripheral *p in already) {
                printf("ALREADY_CONNECTED_HID uuid=%s name=%s\n",
                       [p.identifier.UUIDString UTF8String],
                       p.name ? [p.name UTF8String] : "<unnamed>");
                if (!cb.activePeripheral && [cb matchesTargetPeripheral:p name:p.name hasHid:YES]) {
                    cb.activePeripheral = p;
                    p.delegate = cb;
                    [cb.central connectPeripheral:p options:nil];
                }
            }
            if (!cb.activePeripheral && cb.targetHint.length == 36) {
                NSUUID *u = [[NSUUID alloc] initWithUUIDString:cb.targetHint];
                if (u) {
                    NSArray<CBPeripheral *> *known = [cb.central retrievePeripheralsWithIdentifiers:@[u]];
                    if (known.count > 0) {
                        CBPeripheral *p = known[0];
                        printf("BLE_KNOWN_UUID uuid=%s name=%s -> connecting\n",
                               [p.identifier.UUIDString UTF8String],
                               p.name ? [p.name UTF8String] : "<unnamed>");
                        cb.activePeripheral = p;
                        p.delegate = cb;
                        [cb.central connectPeripheral:p options:nil];
                    }
                }
            }
            if (!cb.activePeripheral) {
                [cb.central scanForPeripheralsWithServices:nil
                                                   options:@{CBCentralManagerScanOptionAllowDuplicatesKey: @YES}];
            }
            NSDate *end = [NSDate dateWithTimeIntervalSinceNow:18.0];
            while ([end timeIntervalSinceNow] > 0 && !cb.mapRead) {
                [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                                         beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.1]];
            }
            [cb.central stopScan];
            // Give macOS HID stack 4s to settle descriptor reads/notifications/bond persistence
            NSDate *settle = [NSDate dateWithTimeIntervalSinceNow:4.0];
            while ([settle timeIntervalSinceNow] > 0) {
                [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                                         beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.1]];
            }
            printf("BLE_PAIR_SUMMARY connected=%d paired=%d mapRead=%d battery=%d last=%s\n",
                   cb.connected ? 1 : 0, cb.paired ? 1 : 0, cb.mapRead ? 1 : 0, cb.batteryLevel,
                   [cb.lastEvent UTF8String]);
            return (cb.connected && cb.paired) ? 0 : (cb.connected ? 0 : 2);
        } else {
            char dash[18];
            mac_to_dash(mac_str, dash);
            IOBluetoothDevice *dev = [IOBluetoothDevice deviceWithAddressString:
                                      [NSString stringWithUTF8String:dash]];
            if (!dev) {
                fprintf(stderr, "Invalid Bluetooth address: %s\n", mac_str ? mac_str : "null");
                return 1;
            }
            CoverClassicPair *del = [[CoverClassicPair alloc] init];
            IOBluetoothDevicePair *pair = [IOBluetoothDevicePair pairWithDevice:dev];
            pair.delegate = del;
            IOReturn rc = [pair start];
            printf("IOBluetoothDevicePair start(%s) rc=0x%x\n", dash, (unsigned)rc);
            fflush(stdout);
            if (rc != kIOReturnSuccess) return 2;
            NSDate *end = [NSDate dateWithTimeIntervalSinceNow:20.0];
            while (!del.done && [end timeIntervalSinceNow] > 0) {
                [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                                         beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.1]];
            }
            return (del.done && del.result == kIOReturnSuccess) ? 0 : 3;
        }
    }
}

int coverd_bt_cli_unpair(const char *mac_str) {
    @autoreleasepool {
        if (!mac_str || !mac_str[0]) return 1;
        // Try BLE CBPairingAgent unpair first if target matches a paired BLE peer UUID or name
        CoverBtCentral *cb = [[CoverBtCentral alloc] initWithVerbose:YES];
        NSDate *readyBy = [NSDate dateWithTimeIntervalSinceNow:2.0];
        while (cb.state == CBManagerStateUnknown && [readyBy timeIntervalSinceNow] > 0) {
            [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                                     beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
        }
        NSString *hint = [NSString stringWithUTF8String:mac_str];
        for (CBPeer *peer in cb_agent_paired_peers(cb.pairingAgent)) {
            NSString *uid = peer.identifier ? peer.identifier.UUIDString : @"";
            NSString *nm = [peer respondsToSelector:@selector(name)] ? [(id)peer name] : @"";
            if ([uid caseInsensitiveCompare:hint] == NSOrderedSame ||
                (nm.length > 0 && [[nm lowercaseString] containsString:[hint lowercaseString]])) {
                cb_agent_unpair(cb.pairingAgent, peer);
                printf("ble_unpair(%s) invoked unpairPeer\n", [uid UTF8String]);
                [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                                         beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.5]];
                return 0;
            }
        }
        char dash[18];
        mac_to_dash(mac_str, dash);
        IOBluetoothDevice *dev = [IOBluetoothDevice deviceWithAddressString:
                                  [NSString stringWithUTF8String:dash]];
        if (!dev) return 1;
        if (dev.isConnected) [dev closeConnection];
        SEL rem = NSSelectorFromString(@"remove");
        if ([dev respondsToSelector:rem]) {
            ((void (*)(id, SEL))objc_msgSend)(dev, rem);
            printf("unpair(%s) invoked remove() paired=%d\n", dash, dev.isPaired ? 1 : 0);
            return 0;
        }
        fprintf(stderr, "IOBluetoothDevice does not respond to remove\n");
        return 2;
    }
}

int coverd_bt_cli_disconnect(const char *mac_str) {
    @autoreleasepool {
        char dash[18];
        mac_to_dash(mac_str, dash);
        IOBluetoothDevice *dev = [IOBluetoothDevice deviceWithAddressString:
                                  [NSString stringWithUTF8String:dash]];
        if (!dev) return 1;
        IOReturn rc = [dev closeConnection];
        printf("closeConnection(%s) rc=0x%x connected=%d\n", dash, (unsigned)rc, dev.isConnected ? 1 : 0);
        return rc == kIOReturnSuccess ? 0 : 2;
    }
}

/* ---------- Daemon-mode coordinator ---------- */

static CoverBtCentral *g_daemon_cb;
static dispatch_queue_t g_daemon_queue;

void coverd_bt_init(void) {
    @autoreleasepool {
        if (!g_daemon_cb) {
            dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(
                DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
            g_daemon_queue = dispatch_queue_create("org.unixnu.coverd.ble", attr);
            g_daemon_cb = [[CoverBtCentral alloc] initWithVerbose:NO queue:g_daemon_queue];
            NSDate *until = [NSDate dateWithTimeIntervalSinceNow:1.0];
            while (g_daemon_cb.state == CBManagerStateUnknown && [until timeIntervalSinceNow] > 0) {
                usleep(20000);
            }
        }
    }
}

void coverd_bt_reset_backoff(void) {
    if (g_daemon_cb && g_daemon_queue) {
        dispatch_sync(g_daemon_queue, ^{
            g_daemon_cb.lastConnectAttempt = 0.0;
        });
    }
}

static IOBluetoothDevice *find_iobt_cover(const char *cover_mac) {
    if (!cover_mac || !cover_mac[0]) return nil;
    char norm[18];
    normalize_mac(cover_mac, norm);
    for (IOBluetoothDevice *d in [IOBluetoothDevice pairedDevices]) {
        if (!d.addressString) continue;
        char dnorm[18];
        normalize_mac([d.addressString UTF8String], dnorm);
        if (strcmp(dnorm, norm) == 0) return d;
    }
    char dash[18];
    mac_to_dash(cover_mac, dash);
    return [IOBluetoothDevice deviceWithAddressString:[NSString stringWithUTF8String:dash]];
}

static NSUUID *resolve_cover_uuid(const char *cover_mac) {
    NSUUID *saved = load_cover_uuid();
    if (saved) return saved;
    IOBluetoothDevice *dev = find_iobt_cover(cover_mac);
    if (dev && dev.name.length == 36) {
        NSUUID *fromName = [[NSUUID alloc] initWithUUIDString:dev.name];
        if (fromName) return fromName;
    }
    if (g_daemon_cb) {
        for (CBPeer *peer in cb_agent_paired_peers(g_daemon_cb.pairingAgent)) {
            NSString *nm = [peer respondsToSelector:@selector(name)] ? [(id)peer name] : nil;
            if (peer.identifier && is_cover_name(nm)) return peer.identifier;
        }
    }
    return nil;
}

void coverd_bt_query(const char *cover_mac, CoverNativeBtStatus *out) {
    @autoreleasepool {
        memset(out, 0, sizeof(*out));
        out->battery_percent = -1;
        snprintf(out->state, sizeof(out->state), "native_idle");
        if (!g_daemon_cb) coverd_bt_init();
        IOBluetoothDevice *dev = find_iobt_cover(cover_mac);
        NSUUID *knownUid = nil;
        if (dev) {
            out->paired = dev.isPaired ? true : false;
            out->connected = dev.isConnected ? true : false;
            if (dev.name.length == 36) {
                knownUid = [[NSUUID alloc] initWithUUIDString:dev.name];
            }
        }
        if (!knownUid) knownUid = load_cover_uuid();
        dispatch_sync(g_daemon_queue, ^{
            out->bt_powered_on = (g_daemon_cb.state == CBManagerStatePoweredOn);
            if (g_daemon_cb.connected) {
                out->connected = true;
                if (g_daemon_cb.paired) out->paired = true;
                if (g_daemon_cb.hidSubscribedCount > 0) out->hid_ready = true;
                if (g_daemon_cb.batteryLevel >= 0) out->battery_percent = g_daemon_cb.batteryLevel;
            }
            out->rx_packets = g_daemon_cb.rxPackets;
            out->connect_count = g_daemon_cb.connectCount;
            if (out->bt_powered_on) {
                for (CBPeer *peer in cb_agent_paired_peers(g_daemon_cb.pairingAgent)) {
                    NSString *nm = [peer respondsToSelector:@selector(name)] ? [(id)peer name] : nil;
                    if (is_cover_name(nm) || (knownUid && [peer.identifier isEqual:knownUid])) {
                        out->paired = true;
                        break;
                    }
                }
                NSArray<CBPeripheral *> *hid =
                    [g_daemon_cb.central retrieveConnectedPeripheralsWithServices:@[[CBUUID UUIDWithString:@"1812"]]];
                for (CBPeripheral *p in hid) {
                    if (is_cover_name(p.name) || (knownUid && [p.identifier isEqual:knownUid])) {
                        out->connected = true;
                        if (cb_agent_is_paired(g_daemon_cb.pairingAgent, p)) out->paired = true;
                        NSTimeInterval now = [NSDate timeIntervalSinceReferenceDate];
                        if (g_daemon_cb.connectToCover && !g_daemon_cb.connected &&
                            (now - g_daemon_cb.lastConnectAttempt >= 2.0)) {
                            fprintf(stderr, "coverd_bt: attaching already-connected cover uuid=%s\n",
                                    [p.identifier.UUIDString UTF8String]);
                            fflush(stderr);
                            g_daemon_cb.activePeripheral = p;
                            p.delegate = g_daemon_cb;
                            g_daemon_cb.lastConnectAttempt = now;
                            [g_daemon_cb.central connectPeripheral:p options:nil];
                        }
                        break;
                    }
                }
            }
        });
        if (out->connected && out->hid_ready) snprintf(out->state, sizeof(out->state), "native_hid_active");
        else if (out->connected) snprintf(out->state, sizeof(out->state), "native_connected");
        else if (out->paired) snprintf(out->state, sizeof(out->state), "native_paired_standby");
        else if (out->bt_powered_on) snprintf(out->state, sizeof(out->state), "native_bt_on");
        else snprintf(out->state, sizeof(out->state), "native_bt_off");
    }
}

void coverd_bt_on_wired_attached(const char *cover_mac) {
    @autoreleasepool {
        if (!g_daemon_cb || !g_daemon_queue) return;
        dispatch_sync(g_daemon_queue, ^{
            g_daemon_cb.connectToCover = NO;
            g_daemon_cb.lastConnectAttempt = 0.0;
            if (g_daemon_cb.isScanning) {
                [g_daemon_cb.central stopScan];
                g_daemon_cb.isScanning = NO;
            }
            if (g_daemon_cb.activePeripheral) {
                [g_daemon_cb.central cancelPeripheralConnection:g_daemon_cb.activePeripheral];
                g_daemon_cb.activePeripheral = nil;
                g_daemon_cb.connected = NO;
                g_daemon_cb.hidSubscribedCount = 0;
                [g_daemon_cb.reportIds removeAllObjects];
                g_daemon_cb.batteryLevel = -1;
            }
            if (g_daemon_cb.state == CBManagerStatePoweredOn) {
                NSArray<CBPeripheral *> *hid =
                    [g_daemon_cb.central retrieveConnectedPeripheralsWithServices:@[[CBUUID UUIDWithString:@"1812"]]];
                for (CBPeripheral *p in hid) {
                    if (is_cover_name(p.name)) {
                        [g_daemon_cb.central cancelPeripheralConnection:p];
                    }
                }
            }
        });
        IOBluetoothDevice *dev = find_iobt_cover(cover_mac);
        if (dev) {
            [dev closeConnection];
        }
    }
}

void coverd_bt_on_detached(const char *cover_mac, CoverNativeBtStatus *out) {
    @autoreleasepool {
        if (!g_daemon_cb) coverd_bt_init();
        NSUUID *knownUid = resolve_cover_uuid(cover_mac);
        // Enable wireless cover ownership BEFORE querying so that if macOS
        // bluetoothd already auto-reconnected the bonded BLE keyboard,
        // coverd_bt_query() immediately attaches our CBCentralManager and
        // subscribes to 0x2A4D HID reports instead of skipping it!
        dispatch_sync(g_daemon_queue, ^{
            g_daemon_cb.connectToCover = YES;
            if (knownUid) {
                g_daemon_cb.targetHint = knownUid.UUIDString;
            }
        });

        coverd_bt_query(cover_mac, out);
        if (!out->bt_powered_on || (out->connected && out->hid_ready)) return;

        NSTimeInterval now = [NSDate timeIntervalSinceReferenceDate];
        dispatch_sync(g_daemon_queue, ^{
            if (g_daemon_cb.connected && g_daemon_cb.hidSubscribedCount == 0 &&
                g_daemon_cb.activePeripheral && (now - g_daemon_cb.lastConnectAttempt >= 3.0)) {
                fprintf(stderr, "coverd_bt: connected but 0 HID subs -> rediscovering services\n");
                fflush(stderr);
                g_daemon_cb.lastConnectAttempt = now;
                [g_daemon_cb.activePeripheral discoverServices:@[[CBUUID UUIDWithString:@"180F"],
                                                                 [CBUUID UUIDWithString:@"1812"],
                                                                 [CBUUID UUIDWithString:@"180A"]]];
                return;
            }
            if (out->connected) {
                // System bluetoothd holds the BLE link; coverd_bt_query() already
                // initiated connectPeripheral: on the retrieved HID peripheral.
                return;
            }
            // Direct connect to known paired cover UUID (works for directed adv and unnamed cached peers)
            if (knownUid && (!g_daemon_cb.activePeripheral || (now - g_daemon_cb.lastConnectAttempt >= 6.0))) {
                NSArray<CBPeripheral *> *known = [g_daemon_cb.central retrievePeripheralsWithIdentifiers:@[knownUid]];
                if (known.count > 0) {
                    CBPeripheral *p = known[0];
                    fprintf(stderr, "coverd_bt: direct connect known uuid=%s state=%ld\n",
                            [knownUid.UUIDString UTF8String], (long)p.state);
                    fflush(stderr);
                    g_daemon_cb.activePeripheral = p;
                    p.delegate = g_daemon_cb;
                    g_daemon_cb.lastConnectAttempt = now;
                    [g_daemon_cb.central connectPeripheral:p options:nil];
                }
            }
            // Also scan for HID (0x1812) peripherals when not already scanning or mid-connect
            if (!g_daemon_cb.isScanning &&
                (!g_daemon_cb.activePeripheral || (now - g_daemon_cb.lastConnectAttempt >= 2.0))) {
                g_daemon_cb.isScanning = YES;
                fprintf(stderr, "coverd_bt: start HID (1812) scan\n");
                fflush(stderr);
                [g_daemon_cb.central scanForPeripheralsWithServices:@[[CBUUID UUIDWithString:@"1812"]]
                                                            options:@{CBCentralManagerScanOptionAllowDuplicatesKey: @YES}];
            }
        });
        coverd_bt_query(cover_mac, out);
        if (!out->connected) {
            __block BOOL scanning = NO;
            dispatch_sync(g_daemon_queue, ^{ scanning = g_daemon_cb.isScanning || (g_daemon_cb.activePeripheral != nil); });
            if (scanning) snprintf(out->state, sizeof(out->state), "native_scanning");
        }
    }
}

void coverd_bt_shutdown(void) {
    @autoreleasepool {
        if (g_daemon_cb && g_daemon_queue) {
            dispatch_sync(g_daemon_queue, ^{
                [g_daemon_cb.central stopScan];
                if (g_daemon_cb.activePeripheral) {
                    [g_daemon_cb.central cancelPeripheralConnection:g_daemon_cb.activePeripheral];
                }
                g_daemon_cb = nil;
            });
            g_daemon_queue = nil;
        }
    }
}
