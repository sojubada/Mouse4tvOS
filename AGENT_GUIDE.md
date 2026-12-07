# Mouse support for Apple TV apps via an ESP32-C3 bridge

**Implementation guide for AI coding agents.**

If you add the code in this document to a tvOS app, the app gets a working mouse —
pointer movement, left/right/middle buttons and a scroll wheel — from an ordinary
Bluetooth Low Energy mouse, routed through an ESP32-C3 bridge board.

Everything here was verified on real hardware: Apple TV 4K (A15, tvOS 16.6),
ESP32-C3 bridge running the `x1bridge` firmware in this repository, and a
Microsoft Surface / Modern Mobile Mouse (model 1679 / 1679C). The numbers in
§9 come from a 7-minute continuous-use measurement, not from estimation.

---

## 0. TL;DR for an agent in a hurry

1. tvOS has **no system mouse support at all**. No entitlement unlocks it. Do not
   look for `UIPointerInteraction`, `GCMouse`, or a Bluetooth setting — none of
   them exist or work on tvOS.
2. The only route is: the app becomes a **BLE central** and talks to a device that
   exposes the **Citrix X1 mouse GATT profile**. That profile is the one tvOS apps
   are allowed to speak, because the app connects to it directly instead of asking
   the OS for a pointer.
3. An ESP32-C3 board running the firmware in `firmware/x1bridge` is that device.
   It pairs with a real BLE mouse on one side and impersonates an X1 mouse on the
   other. Pre-built firmware and flashing tools are attached to this repository's
   releases.
4. Copy the client in §5 (Objective-C) or §6 (Swift) into the app, draw your own
   cursor (§7), and obey the rules in §8. The rules are not style preferences —
   each one corresponds to a bug that actually shipped.

**The single most common way to get this wrong:** running `CBCentralManager` on
the main queue. Do not. See §8.1.

---

## 1. Why the app has to do this itself

| Thing you might reach for | Reality on tvOS |
|---|---|
| System mouse / trackpad support | Does not exist. iPadOS and macOS only. |
| `UIPointerInteraction`, pointer styles | Not in the tvOS SDK. |
| `GCMouse` (GameController) | Not available on tvOS. Keyboards and gamepads are; mice are not. |
| Pairing the mouse in Settings → Remotes & Devices | A mouse will not pair. Even if the bridge did advertise HID, the OS has no pointer subsystem to hand the reports to. |
| An entitlement or private API | There is no pointer subsystem to enable. This is not a permissions problem. |
| `CBPeripheralManager` (advertise from the Apple TV) | Not functional on tvOS. The Apple TV can only be the central. |

What tvOS *does* give you is `CBCentralManager` in the central role. So the mouse
hardware must sit behind something that looks like a plain BLE GATT peripheral,
and the app reads coordinates out of it like any other sensor. That is the whole
trick.

**Consequence worth internalizing:** the bridge will **not appear in the Apple TV's
Bluetooth settings list**, and that is correct behaviour, not a fault. Users will
report this as a bug. It is not one.

---

## 2. Architecture

```
  BLE mouse  ──BLE HOGP──▶  ESP32-C3 bridge  ──BLE (X1 profile)──▶  tvOS app
  (1679, etc.)              (x1bridge fw)                           (your code)
                 bonded,                      no bonding,
                 encrypted                    plaintext
```

- **Left hop** (mouse → bridge): standard HID-over-GATT. Requires bonding and
  encryption — HOGP peripherals refuse to send input reports otherwise. The
  firmware handles this; you do not.
- **Right hop** (bridge → Apple TV): a custom 128-bit service with HID-style
  characteristics. **Deliberately not encrypted and not bonded**, so the app can
  connect without the user going through OS pairing. Your app lives here.

Only the right hop is your concern. The firmware is a finished component.

### CoreBluetooth budget

tvOS allows **two simultaneous CoreBluetooth connections**. The bridge consumes
one. Keyboards and game controllers are system Bluetooth devices and do **not**
consume a CoreBluetooth slot, so they never conflict. Do not design a second BLE
central connection into the app; you will run out.

---

## 3. Hardware prerequisites

| Item | Requirement | Why |
|---|---|---|
| Board | **ESP32-C3** | The C3 is LE-only. That is fine here *because* the target mouse is BLE. If the mouse is Bluetooth Classic (often sold as "Bluetooth 3.0"), the C3 cannot talk to it and a dual-mode ESP32 is required. 2.4 GHz USB-dongle mice do not work at all — they are not Bluetooth. |
| Power | 5 V USB, data not needed | Apple TV 4K has **no USB port**. Use a wall adapter or a router USB port. The board must stay within BLE range of the mouse, so a router far from the sofa is a bad spot. |
| Mouse | Any **BLE** mouse | The firmware parses the HID Report Map, so button count, coordinate bit width and report-ID usage may all differ. Fixed 8-bit layouts must not be assumed — the 1679 turned out to be 16-bit X and Y. |
| Apple TV | tvOS 16.x–17.x with TrollStore for sideloading | Needed to install the app, not for the mouse itself. |

Pairing-slot caveat: the Surface/Modern Mobile Mouse 1679 has **one** pairing slot,
so bonding it to the bridge evicts its PC pairing. Mice with multiple slots
(Logitech MX family and similar) do not have this problem.

---

## 4. The wire protocol

This is the contract between `firmware/x1bridge/main/x1_profile.c` and your client.
If you change a value on one side, change it on the other.

```
Service  2B080000-BDB5-F6EB-24AE-9D6AB282AB63     (custom 128-bit)
 ├ 0x2A4E  Protocol Mode     read / write / write-without-response
 │          Central writes one byte 0x00 (Boot Protocol) to enter direct mode.
 └ 0x2A4D  Report            read / notify     (appears TWICE — once per channel)
    └ 0x2908  Report Reference   read, 2 bytes
                 byte[0] = report ID, byte[1] = report type (1 = Input)
                 { 0x02, 0x01 }  →  XY channel
                 { 0x01, 0x01 }  →  button + wheel channel
```

**You must read the `0x2908` descriptor to tell the two Report characteristics
apart.** They have the same UUID. Discovery order is not guaranteed, so do not
index into the characteristics array. If you skip the descriptor read, nothing
moves and nothing logs an error — the silent failure mode.

### 4.1 XY report — report ID 2, 3 bytes, 12-bit packed

| Byte | Contents |
|---|---|
| 0 | dx bits 0–7 |
| 1 | low nibble = dx bits 8–11, high nibble = dy bits 0–3 |
| 2 | dy bits 4–11 |

```c
dx = sign_extend_12( b[0] | ((b[1] & 0x0F) << 8) );
dy = sign_extend_12( (b[2] << 4) | (b[1] >> 4) );
```

Range is ±2047 per report. At 1800 DPI with a 15–30 ms connection interval, the
measured saturation count was **zero**, so no divisor or pre-scaling is needed.
Keep a clamp counter anyway and decide from the number, not from intuition.

### 4.2 Button + wheel report — report ID 1, 1 / 2 / 3 / 5 bytes

| Byte | Contents |
|---|---|
| 0 | button bitmask: bit0 = left, bit1 = right, bit2 = middle |
| 1–3 | *(5-byte form only)* XY, same 12-bit packing as §4.1 |
| 4 | *(5-byte form only)* wheel, signed 8-bit |
| 1 | *(2-byte form)* wheel, signed 8-bit |

Accept all lengths. Treat the bitmask as **state**, not as events: derive
press/release by diffing against the previous mask.

### 4.3 Three firmware-side rules, for context

Only relevant if you modify the firmware, but knowing them explains the client's
shape:

1. **Do not advertise `0x1812` (HID Service).** tvOS tries to attach as a system
   HID device, fails, and leaves the connection in a bad state.
2. **Do not require encryption or bonding on the X1 characteristics.** OS-level
   pairing is the most likely reason third-party X1 mice are reported as
   "not working" on Apple TV.
3. **Actually implement the `0x2908` descriptor.** Clients use it to separate the
   channels.

---

## 5. Drop-in client — Objective-C

This is the verified implementation. The full file, with its original comments,
is also in `reference/client-objc/RDX1Mouse.m`; the version below is trimmed of
app-specific dependencies so it compiles against a small protocol of your own.

```objc
// X1Mouse.h
#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>

typedef NS_OPTIONS(NSUInteger, X1ButtonMask) {
    X1ButtonNone   = 0,
    X1ButtonLeft   = 1 << 0,
    X1ButtonRight  = 1 << 1,
    X1ButtonMiddle = 1 << 2,
};

/// Implemented by your app. Every method is called on the MAIN queue.
@protocol X1MouseDelegate <NSObject>
- (void)x1MouseDidMoveBy:(CGPoint)delta;              // accumulated, already scaled
- (void)x1MouseButtonsChanged:(X1ButtonMask)buttons;  // raw state, not click events
- (void)x1MouseWheel:(NSInteger)notches;              // raw notches, not smoothed
- (void)x1MouseAvailable:(BOOL)available name:(NSString *)name;
@end

@interface X1Mouse : NSObject
@property (nonatomic, weak) id<X1MouseDelegate> delegate;
/// 0.4 is the right default for an 1800 DPI mouse. Expose 0.1–2.0 in your settings UI.
@property (nonatomic) CGFloat speed;
@property (nonatomic) BOOL acceleration;      // default YES
@property (nonatomic, readonly) BOOL connected;
- (void)start;
- (void)stop;
@end
```

```objc
// X1Mouse.m
#import "X1Mouse.h"
#import <CoreBluetooth/CoreBluetooth.h>
#import <UIKit/UIKit.h>
#import <os/lock.h>

static NSString *const kX1Service     = @"2B080000-BDB5-F6EB-24AE-9D6AB282AB63";
static NSString *const kCharProto     = @"2A4E";
static NSString *const kCharReport    = @"2A4D";
static NSString *const kDescReportRef = @"2908";

static int16_t sx12(uint16_t v) {              // 12-bit sign extension
    v &= 0x0FFF;
    return (int16_t)((v & 0x0800) ? (int16_t)(v | 0xF000) : (int16_t)v);
}

@interface X1Mouse () <CBCentralManagerDelegate, CBPeripheralDelegate>
@end

@implementation X1Mouse {
    dispatch_queue_t  _btq;                    // see §8.1 — NOT the main queue
    CBCentralManager *_central;
    CBPeripheral     *_peer;
    CBCharacteristic *_xyChar, *_btnChar, *_protoChar;

    os_unfair_lock _accLock;                   // see §8.2 — never dispatch_sync here
    CGFloat        _accDX, _accDY;
    BOOL           _deliveryPending;

    X1ButtonMask _lastButtons;
    BOOL         _wantScan, _loggedFirstReport;
    id           _bgObs, _fgObs;

    uint64_t _xyN, _btnN, _clickN, _mergedN, _deliveries;
    NSTimeInterval _lastStatsAt;
}

- (instancetype)init {
    if ((self = [super init])) {
        _speed = 0.4;
        _acceleration = YES;
        _accLock = OS_UNFAIR_LOCK_INIT;
        _btq = dispatch_queue_create("x1.mouse", DISPATCH_QUEUE_SERIAL);
        // No restore-identifier option: tvOS supports neither background BLE
        // nor central-manager state restoration.
        _central = [[CBCentralManager alloc] initWithDelegate:self queue:_btq];
    }
    return self;
}

- (void)dealloc {
    if (_bgObs) [NSNotificationCenter.defaultCenter removeObserver:_bgObs];
    if (_fgObs) [NSNotificationCenter.defaultCenter removeObserver:_fgObs];
}

- (BOOL)connected {
    return _peer.state == CBPeripheralStateConnected && _xyChar != nil;
}

#pragma mark - Lifecycle

- (void)start {
    _wantScan = YES;
    _lastStatsAt = CFAbsoluteTimeGetCurrent();

    // §8.5: the bridge accepts exactly one Apple TV connection. Give it back when
    // backgrounded, or other apps can never find the bridge again.
    // Use DidEnterBackground, NOT WillResignActive — the latter fires for system overlays.
    __weak typeof(self) ws = self;
    _bgObs = [NSNotificationCenter.defaultCenter
        addObserverForName:UIApplicationDidEnterBackgroundNotification object:nil
                     queue:NSOperationQueue.mainQueue
                usingBlock:^(NSNotification *n) { [ws _release]; }];
    _fgObs = [NSNotificationCenter.defaultCenter
        addObserverForName:UIApplicationDidBecomeActiveNotification object:nil
                     queue:NSOperationQueue.mainQueue
                usingBlock:^(NSNotification *n) { [ws _reacquire]; }];

    dispatch_async(_btq, ^{ [self _scanIfPossible]; });
}

- (void)stop {
    _wantScan = NO;
    dispatch_async(_btq, ^{
        if (self->_central.isScanning) [self->_central stopScan];
        if (self->_peer) [self->_central cancelPeripheralConnection:self->_peer];
    });
}

- (void)_release {
    dispatch_async(_btq, ^{
        if (self->_central.isScanning) [self->_central stopScan];
        if (self->_peer) [self->_central cancelPeripheralConnection:self->_peer];
    });
}

- (void)_reacquire {
    if (!_wantScan) return;
    dispatch_async(_btq, ^{ [self _scanIfPossible]; });
}

#pragma mark - Scan / connect

- (void)_scanIfPossible {
    if (!_wantScan || _central.state != CBManagerStatePoweredOn || _peer) return;
    CBUUID *svc = [CBUUID UUIDWithString:kX1Service];
    NSArray<CBPeripheral *> *known =
        [_central retrieveConnectedPeripheralsWithServices:@[svc]];
    if (known.count > 0) { [self _connect:known.firstObject]; return; }
    [_central scanForPeripheralsWithServices:@[svc]
             options:@{CBCentralManagerScanOptionAllowDuplicatesKey: @NO}];
    NSLog(@"[x1] scan started");
}

- (void)_connect:(CBPeripheral *)p {
    if (_central.isScanning) [_central stopScan];
    _peer = p;
    p.delegate = self;
    // No timeout: leave the connect request standing. It attaches the moment the
    // bridge powers on, and far faster than rescanning would.
    [_central connectPeripheral:p options:nil];
}

- (void)centralManagerDidUpdateState:(CBCentralManager *)central {
    NSLog(@"[x1] bluetooth state=%ld", (long)central.state);
    if (central.state == CBManagerStatePoweredOn) [self _scanIfPossible];
    else [self _notifyAvailable:NO name:nil];
}

- (void)centralManager:(CBCentralManager *)central
 didDiscoverPeripheral:(CBPeripheral *)peripheral
     advertisementData:(NSDictionary<NSString *,id> *)adv
                  RSSI:(NSNumber *)rssi {
    [self _connect:peripheral];
}

- (void)centralManager:(CBCentralManager *)central
  didConnectPeripheral:(CBPeripheral *)peripheral {
    _loggedFirstReport = NO;
    [peripheral discoverServices:@[[CBUUID UUIDWithString:kX1Service]]];
}

- (void)centralManager:(CBCentralManager *)central
didFailToConnectPeripheral:(CBPeripheral *)peripheral error:(NSError *)error {
    NSLog(@"[x1] connect failed: %@", error.localizedDescription);
    _peer = nil;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2 * NSEC_PER_SEC)),
                   _btq, ^{ [self _scanIfPossible]; });
}

- (void)centralManager:(CBCentralManager *)central
didDisconnectPeripheral:(CBPeripheral *)peripheral error:(NSError *)error {
    NSLog(@"[x1] disconnected xy=%llu btn=%llu", _xyN, _btnN);
    _xyChar = _btnChar = _protoChar = nil;
    [self _notifyAvailable:NO name:nil];
    if (_wantScan && peripheral) {
        _peer = peripheral;                    // re-arm, do not rescan
        peripheral.delegate = self;
        [_central connectPeripheral:peripheral options:nil];
    } else {
        _peer = nil;
    }
}

#pragma mark - GATT discovery

- (void)peripheral:(CBPeripheral *)p didDiscoverServices:(NSError *)error {
    if (error) { NSLog(@"[x1] service discovery: %@", error); return; }
    for (CBService *s in p.services) [p discoverCharacteristics:nil forService:s];
}

- (void)peripheral:(CBPeripheral *)p
didDiscoverCharacteristicsForService:(CBService *)service error:(NSError *)error {
    if (error) { NSLog(@"[x1] characteristic discovery: %@", error); return; }
    for (CBCharacteristic *c in service.characteristics) {
        NSString *u = c.UUID.UUIDString.uppercaseString;
        if ([u hasPrefix:kCharProto]) {
            _protoChar = c;
            uint8_t v = 0x00;                  // Boot Protocol = X1 direct mode
            [p writeValue:[NSData dataWithBytes:&v length:1] forCharacteristic:c
                     type:CBCharacteristicWriteWithResponse];
        } else if ([u hasPrefix:kCharReport]) {
            // Both Report characteristics share a UUID. Read 0x2908 to tell
            // them apart — never assume discovery order.
            [p discoverDescriptorsForCharacteristic:c];
        }
    }
}

- (void)peripheral:(CBPeripheral *)p
didDiscoverDescriptorsForCharacteristic:(CBCharacteristic *)c error:(NSError *)error {
    if (error) { NSLog(@"[x1] descriptor discovery: %@", error); return; }
    for (CBDescriptor *d in c.descriptors) {
        if ([d.UUID.UUIDString.uppercaseString hasPrefix:kDescReportRef]) {
            [p readValueForDescriptor:d];
        }
    }
}

- (void)peripheral:(CBPeripheral *)p
didUpdateValueForDescriptor:(CBDescriptor *)descriptor error:(NSError *)error {
    if (error) { NSLog(@"[x1] report-ref read: %@", error); return; }
    // CoreBluetooth hands 0x2908 back as NSData on some releases and NSNumber on
    // others. Handle both or the channels never bind.
    NSData *d = nil;
    if ([descriptor.value isKindOfClass:NSData.class]) {
        d = descriptor.value;
    } else if ([descriptor.value isKindOfClass:NSNumber.class]) {
        uint16_t v = [(NSNumber *)descriptor.value unsignedShortValue];
        d = [NSData dataWithBytes:&v length:2];
    }
    if (d.length < 2) return;
    const uint8_t *b = d.bytes;
    CBCharacteristic *c = descriptor.characteristic;
    NSLog(@"[x1] report ref %02x%02x", b[0], b[1]);

    if (b[0] == 0x02)      { _xyChar  = c; [p setNotifyValue:YES forCharacteristic:c]; }
    else if (b[0] == 0x01) { _btnChar = c; [p setNotifyValue:YES forCharacteristic:c]; }
    else { NSLog(@"[x1] unknown report-ref — ignored"); return; }

    if (_xyChar) [self _notifyAvailable:YES name:(p.name ?: @"X1 Mouse")];
}

#pragma mark - Reports

- (void)peripheral:(CBPeripheral *)p
didUpdateValueForCharacteristic:(CBCharacteristic *)c error:(NSError *)error {
    if (error) { NSLog(@"[x1] notify: %@", error); return; }
    NSData *d = c.value;
    const uint8_t *b = d.bytes;

    if (!_loggedFirstReport && d.length) {     // first raw bytes, once per connection
        _loggedFirstReport = YES;
        NSLog(@"[x1] first report len=%lu bytes=%@", (unsigned long)d.length,
              [d subdataWithRange:NSMakeRange(0, MIN(d.length, 8u))]);
    }

    if (c == _xyChar) {
        if (d.length < 3) return;
        _xyN++;
        [self _applyRawDX:sx12((uint16_t)(b[0] | ((b[1] & 0x0F) << 8)))
                       dy:sx12((uint16_t)((b[2] << 4) | (b[1] >> 4)))];
        [self _logStats:NO];
        return;
    }

    if (c == _btnChar) {
        if (d.length < 1) return;
        _btnN++;
        X1ButtonMask m = X1ButtonNone;
        if (b[0] & 0x01) m |= X1ButtonLeft;
        if (b[0] & 0x02) m |= X1ButtonRight;
        if (b[0] & 0x04) m |= X1ButtonMiddle;

        int wheel = 0;
        if (d.length >= 5) {
            int16_t rx = sx12((uint16_t)(b[1] | ((b[2] & 0x0F) << 8)));
            int16_t ry = sx12((uint16_t)((b[3] << 4) | (b[2] >> 4)));
            if (rx || ry) [self _applyRawDX:rx dy:ry];
            wheel = (int8_t)b[4];
        } else if (d.length >= 2) {
            wheel = (int8_t)b[1];
        }

        BOOL changed = (m != _lastButtons);
        if (changed) { if (m & ~_lastButtons) _clickN++; _lastButtons = m; }
        if (!changed && wheel == 0) return;

        // §8.3: drain pending movement BEFORE the button/wheel, in one main-queue
        // block, so the click lands where the cursor is drawn.
        __weak typeof(self) ws = self;
        dispatch_async(dispatch_get_main_queue(), ^{
            __strong typeof(ws) s = ws;
            if (!s) return;
            [s _drainOnMain];
            if (changed) [s.delegate x1MouseButtonsChanged:m];
            if (wheel)   [s.delegate x1MouseWheel:wheel];
        });
        return;
    }
}

/// §8.4: apply gain PER REPORT, before accumulation. Applying it after the sum
/// blends fast and slow motion together and smears the curve.
- (void)_applyRawDX:(int16_t)rx dy:(int16_t)ry {
    CGFloat mag  = hypot((CGFloat)rx, (CGFloat)ry);
    CGFloat gain = _acceleration
                 ? _speed * MIN(3.0, 1.0 + 0.06 * MAX(0.0, mag - 3.0))
                 : _speed;
    BOOL schedule = NO;
    os_unfair_lock_lock(&_accLock);
    _accDX += rx * gain;
    _accDY += ry * gain;
    if (!_deliveryPending) { _deliveryPending = YES; schedule = YES; }
    else                   { _mergedN++; }
    os_unfair_lock_unlock(&_accLock);

    if (!schedule) return;
    __weak typeof(self) ws = self;
    dispatch_async(dispatch_get_main_queue(), ^{ [ws _drainOnMain]; });
}

/// Main queue only.
- (void)_drainOnMain {
    os_unfair_lock_lock(&_accLock);
    CGPoint delta = CGPointMake(_accDX, _accDY);
    _accDX = _accDY = 0;
    _deliveryPending = NO;
    os_unfair_lock_unlock(&_accLock);
    if (delta.x == 0 && delta.y == 0) return;
    _deliveries++;
    [self.delegate x1MouseDidMoveBy:delta];
}

- (void)_notifyAvailable:(BOOL)available name:(NSString *)name {
    __weak typeof(self) ws = self;
    dispatch_async(dispatch_get_main_queue(), ^{
        [ws.delegate x1MouseAvailable:available name:name];
    });
}

- (void)_logStats:(BOOL)force {
    NSTimeInterval now = CFAbsoluteTimeGetCurrent();
    if (!force && now - _lastStatsAt < 30.0) return;
    _lastStatsAt = now;
    NSLog(@"[x1] stats xy=%llu merged=%llu deliveries=%llu btn=%llu click=%llu "
          @"speed=%.1f conn=%d",
          _xyN, _mergedN, _deliveries, _btnN, _clickN, _speed, (int)self.connected);
}

@end
```

---

## 6. Drop-in client — Swift

Same logic, same rules. Behaviour must match §5 exactly; if you deviate, re-read §8.

```swift
import CoreBluetooth
import UIKit
import os.lock

struct X1Buttons: OptionSet {
    let rawValue: Int
    static let left   = X1Buttons(rawValue: 1 << 0)
    static let right  = X1Buttons(rawValue: 1 << 1)
    static let middle = X1Buttons(rawValue: 1 << 2)
}

/// All callbacks arrive on the main queue.
protocol X1MouseDelegate: AnyObject {
    func x1MouseDidMove(by delta: CGPoint)
    func x1MouseButtonsChanged(_ buttons: X1Buttons)
    func x1MouseWheel(_ notches: Int)
    func x1MouseAvailable(_ available: Bool, name: String?)
}

final class X1Mouse: NSObject {

    private enum UUIDs {
        static let service   = CBUUID(string: "2B080000-BDB5-F6EB-24AE-9D6AB282AB63")
        static let proto     = "2A4E"
        static let report    = "2A4D"
        static let reportRef = "2908"
    }

    weak var delegate: X1MouseDelegate?
    var speed: CGFloat = 0.4          // right default for 1800 DPI
    var acceleration = true

    // Dedicated serial queue. NEVER the main queue — see §8.1.
    private let btq = DispatchQueue(label: "x1.mouse")
    private var central: CBCentralManager!
    private var peer: CBPeripheral?
    private var xyChar: CBCharacteristic?
    private var btnChar: CBCharacteristic?

    // Accumulator guarded by a lock, never by dispatch_sync — see §8.2.
    private var accLock = os_unfair_lock_s()
    private var accDX: CGFloat = 0
    private var accDY: CGFloat = 0
    private var deliveryPending = false

    private var lastButtons: X1Buttons = []
    private var wantScan = false
    private var loggedFirstReport = false
    private var observers: [NSObjectProtocol] = []

    private var xyN: UInt64 = 0, btnN: UInt64 = 0, mergedN: UInt64 = 0
    private var lastStatsAt = Date.timeIntervalSinceReferenceDate

    var isConnected: Bool { peer?.state == .connected && xyChar != nil }

    override init() {
        super.init()
        // No restore identifier: tvOS has no background BLE and no state restoration.
        central = CBCentralManager(delegate: self, queue: btq)
    }

    deinit { observers.forEach(NotificationCenter.default.removeObserver) }

    // MARK: Lifecycle

    func start() {
        wantScan = true
        let nc = NotificationCenter.default
        // DidEnterBackground, not WillResignActive: the latter fires for system overlays.
        observers.append(nc.addObserver(forName: UIApplication.didEnterBackgroundNotification,
                                       object: nil, queue: .main) { [weak self] _ in
            self?.releaseLink()
        })
        observers.append(nc.addObserver(forName: UIApplication.didBecomeActiveNotification,
                                       object: nil, queue: .main) { [weak self] _ in
            self?.reacquire()
        })
        btq.async { self.scanIfPossible() }
    }

    func stop() {
        wantScan = false
        btq.async {
            if self.central.isScanning { self.central.stopScan() }
            if let p = self.peer { self.central.cancelPeripheralConnection(p) }
        }
    }

    private func releaseLink() {
        btq.async {
            if self.central.isScanning { self.central.stopScan() }
            if let p = self.peer { self.central.cancelPeripheralConnection(p) }
        }
    }

    private func reacquire() {
        guard wantScan else { return }
        btq.async { self.scanIfPossible() }
    }

    // MARK: Scan / connect

    private func scanIfPossible() {
        guard wantScan, central.state == .poweredOn, peer == nil else { return }
        let known = central.retrieveConnectedPeripherals(withServices: [UUIDs.service])
        if let first = known.first { connect(first); return }
        central.scanForPeripherals(withServices: [UUIDs.service],
                                   options: [CBCentralManagerScanOptionAllowDuplicatesKey: false])
        print("[x1] scan started")
    }

    private func connect(_ p: CBPeripheral) {
        if central.isScanning { central.stopScan() }
        peer = p
        p.delegate = self
        // Standing connect request, no timeout. Attaches as soon as the bridge powers on.
        central.connect(p, options: nil)
    }

    // MARK: Accumulate / deliver

    /// Gain is applied PER REPORT, before accumulation — see §8.4.
    private func applyRaw(dx: Int16, dy: Int16) {
        let mag = (CGFloat(dx) * CGFloat(dx) + CGFloat(dy) * CGFloat(dy)).squareRoot()
        let gain = acceleration
            ? speed * min(3.0, 1.0 + 0.06 * max(0.0, mag - 3.0))
            : speed
        var schedule = false
        os_unfair_lock_lock(&accLock)
        accDX += CGFloat(dx) * gain
        accDY += CGFloat(dy) * gain
        if !deliveryPending { deliveryPending = true; schedule = true } else { mergedN += 1 }
        os_unfair_lock_unlock(&accLock)
        guard schedule else { return }
        DispatchQueue.main.async { [weak self] in self?.drainOnMain() }
    }

    /// Main queue only.
    private func drainOnMain() {
        os_unfair_lock_lock(&accLock)
        let delta = CGPoint(x: accDX, y: accDY)
        accDX = 0; accDY = 0
        deliveryPending = false
        os_unfair_lock_unlock(&accLock)
        guard delta.x != 0 || delta.y != 0 else { return }
        delegate?.x1MouseDidMove(by: delta)
    }

    private func notify(available: Bool, name: String?) {
        DispatchQueue.main.async { [weak self] in
            self?.delegate?.x1MouseAvailable(available, name: name)
        }
    }

    private static func sx12(_ v: UInt16) -> Int16 {
        let m = v & 0x0FFF
        return (m & 0x0800) != 0 ? Int16(bitPattern: m | 0xF000) : Int16(m)
    }

    private func logStats() {
        let now = Date.timeIntervalSinceReferenceDate
        guard now - lastStatsAt >= 30 else { return }
        lastStatsAt = now
        print("[x1] stats xy=\(xyN) merged=\(mergedN) btn=\(btnN) conn=\(isConnected)")
    }
}

extension X1Mouse: CBCentralManagerDelegate {

    func centralManagerDidUpdateState(_ c: CBCentralManager) {
        print("[x1] bluetooth state=\(c.state.rawValue)")
        if c.state == .poweredOn { scanIfPossible() }
        else { notify(available: false, name: nil) }
    }

    func centralManager(_ c: CBCentralManager, didDiscover p: CBPeripheral,
                        advertisementData: [String: Any], rssi RSSI: NSNumber) {
        connect(p)
    }

    func centralManager(_ c: CBCentralManager, didConnect p: CBPeripheral) {
        loggedFirstReport = false
        p.discoverServices([UUIDs.service])
    }

    func centralManager(_ c: CBCentralManager, didFailToConnect p: CBPeripheral,
                        error: Error?) {
        print("[x1] connect failed: \(error?.localizedDescription ?? "-")")
        peer = nil
        btq.asyncAfter(deadline: .now() + 2) { self.scanIfPossible() }
    }

    func centralManager(_ c: CBCentralManager, didDisconnectPeripheral p: CBPeripheral,
                        error: Error?) {
        print("[x1] disconnected xy=\(xyN) btn=\(btnN)")
        xyChar = nil; btnChar = nil
        notify(available: false, name: nil)
        if wantScan {
            peer = p                      // re-arm, do not rescan
            p.delegate = self
            c.connect(p, options: nil)
        } else {
            peer = nil
        }
    }
}

extension X1Mouse: CBPeripheralDelegate {

    func peripheral(_ p: CBPeripheral, didDiscoverServices error: Error?) {
        guard error == nil else { print("[x1] service discovery: \(error!)"); return }
        p.services?.forEach { p.discoverCharacteristics(nil, for: $0) }
    }

    func peripheral(_ p: CBPeripheral, didDiscoverCharacteristicsFor s: CBService,
                    error: Error?) {
        guard error == nil else { print("[x1] char discovery: \(error!)"); return }
        for c in s.characteristics ?? [] {
            let u = c.uuid.uuidString.uppercased()
            if u.hasPrefix(UUIDs.proto) {
                p.writeValue(Data([0x00]), for: c, type: .withResponse)  // Boot Protocol
            } else if u.hasPrefix(UUIDs.report) {
                // Both Report characteristics share a UUID — read 0x2908 to split them.
                p.discoverDescriptors(for: c)
            }
        }
    }

    func peripheral(_ p: CBPeripheral, didDiscoverDescriptorsFor c: CBCharacteristic,
                    error: Error?) {
        guard error == nil else { print("[x1] descriptor discovery: \(error!)"); return }
        for d in c.descriptors ?? [] where
            d.uuid.uuidString.uppercased().hasPrefix(UUIDs.reportRef) {
            p.readValue(for: d)
        }
    }

    func peripheral(_ p: CBPeripheral, didUpdateValueFor d: CBDescriptor, error: Error?) {
        guard error == nil else { print("[x1] report-ref read: \(error!)"); return }
        // 0x2908 comes back as Data on some releases and NSNumber on others.
        var bytes: [UInt8] = []
        if let data = d.value as? Data { bytes = Array(data) }
        else if let n = d.value as? NSNumber {
            let v = n.uint16Value
            bytes = [UInt8(v & 0xFF), UInt8(v >> 8)]
        }
        guard bytes.count >= 2, let c = d.characteristic else { return }
        print(String(format: "[x1] report ref %02x%02x", bytes[0], bytes[1]))

        switch bytes[0] {
        case 0x02: xyChar  = c; p.setNotifyValue(true, for: c)
        case 0x01: btnChar = c; p.setNotifyValue(true, for: c)
        default:   print("[x1] unknown report-ref — ignored"); return
        }
        if xyChar != nil { notify(available: true, name: p.name ?? "X1 Mouse") }
    }

    func peripheral(_ p: CBPeripheral, didUpdateValueFor c: CBCharacteristic,
                    error: Error?) {
        guard error == nil, let data = c.value, !data.isEmpty else { return }
        let b = Array(data)

        if !loggedFirstReport {
            loggedFirstReport = true
            print("[x1] first report len=\(b.count) bytes=\(b.prefix(8).map { String(format: "%02x", $0) }.joined())")
        }

        if c === xyChar {
            guard b.count >= 3 else { return }
            xyN += 1
            applyRaw(dx: Self.sx12(UInt16(b[0]) | (UInt16(b[1] & 0x0F) << 8)),
                     dy: Self.sx12((UInt16(b[2]) << 4) | (UInt16(b[1]) >> 4)))
            logStats()
            return
        }

        if c === btnChar {
            btnN += 1
            var m: X1Buttons = []
            if b[0] & 0x01 != 0 { m.insert(.left) }
            if b[0] & 0x02 != 0 { m.insert(.right) }
            if b[0] & 0x04 != 0 { m.insert(.middle) }

            var wheel = 0
            if b.count >= 5 {
                let rx = Self.sx12(UInt16(b[1]) | (UInt16(b[2] & 0x0F) << 8))
                let ry = Self.sx12((UInt16(b[3]) << 4) | (UInt16(b[2]) >> 4))
                if rx != 0 || ry != 0 { applyRaw(dx: rx, dy: ry) }
                wheel = Int(Int8(bitPattern: b[4]))
            } else if b.count >= 2 {
                wheel = Int(Int8(bitPattern: b[1]))
            }

            let changed = (m != lastButtons)
            if changed { lastButtons = m }
            guard changed || wheel != 0 else { return }

            // Drain movement BEFORE button/wheel, in one block — see §8.3.
            DispatchQueue.main.async { [weak self] in
                guard let self else { return }
                self.drainOnMain()
                if changed { self.delegate?.x1MouseButtonsChanged(m) }
                if wheel != 0 { self.delegate?.x1MouseWheel(wheel) }
            }
        }
    }
}
```

---

## 7. Wiring it into the app

### 7.1 Hold the cursor yourself, in floating point

The app owns the cursor position. Nothing in the OS does.

```
cursor (CGFloat x, y)  +=  delta from x1MouseDidMoveBy:
clamp to the target rectangle
```

Keep it as `CGFloat`, not integers — accumulated rounding at speed 0.4 is visible
as drift within a minute.

What the "target rectangle" is depends on the app:

- **An app drawing its own content:** the view bounds.
- **A remote-desktop / streaming app:** the *remote* screen in remote pixels. If
  the remote image is letterboxed on the TV, convert using the **drawn rectangle**,
  and never let the cursor leave it.

### 7.2 Send movement once per frame, not once per report

Drive a `CADisplayLink` at 60 fps, mark the cursor dirty on each delta, and emit
at most one move per frame. The reports arrive at ~100 Hz and the screen cannot
show more than 60. Emitting per report just inflates work and, in a networked app,
packets.

**But flush immediately before any button or wheel event** (§8.3).

### 7.3 Draw the cursor in its own layer

Add a cursor view to the top of the window, not composited into your content.
If you blend it into a rendered frame, the cursor lags whenever the frame does.

A 22×34 pt arrow reads well on a 55-inch screen at 3 m. Larger looks clumsy;
smaller disappears.

### 7.4 Hotspot — the mistake everyone makes once

**The click point is the logical cursor position. The image is drawn at
`logical position − hotspot`.** Do not use the image's top-left corner as the click
point. A pointing-hand cursor whose fingertip sits at (10, 3) will click about
10 pt away from where the user aimed.

If a remote host supplies cursor shapes, use the shape **and its hotspot**:
RDP pointer updates carry `hotSpot`; the VNC cursor pseudo-encoding (−239) carries
x, y. When the host hides the cursor (RDP `SYSPTR_NULL`, `SetNull`), hide yours.
For your own built-in arrow, compute the hotspot from the topmost opaque pixel.

### 7.5 Buttons: forward state, do not interpret

Pass press and release through separately. Do **not** collapse them into a single
"click on release". Drag, press-and-hold and text selection all require the two
edges. Likewise, pass wheel notches straight through — if there is a remote host,
smoothing is its job; if the app itself scrolls, do the easing in your own scroll
view, not in the input path.

### 7.6 Do not auto-scroll at screen edges

This is a Siri-Remote trackpad idiom: scroll while the finger sits near an edge,
stop on lift. **A mouse never lifts.** Park the cursor at an edge and the view
scrolls forever. Keep this out of the mouse path entirely.

### 7.7 Modal UI, alerts and the focus engine

tvOS UIKit is focus-driven; there is no hit-testing for a pointer. While your own
alert or settings sheet is up, do not send input to the content. Instead:

- Draw the cursor above the presented view.
- Ask for focus on whatever focusable item is under the cursor, via
  `preferredFocusEnvironments` (override narrowly, on that view controller only).
- Left button = activate the focused item (`sendActionsForControlEvents:
  UIControlEventPrimaryActionTriggered` for a `UIControl`; `didSelectRowAtIndexPath`
  for a cell; match the label and invoke the handler for a `UIAlertAction`).
- Right button = cancel / dismiss.
- Wheel = move focus up and down.
- Discard input while a view controller `isBeingPresented` or `isBeingDismissed`.

The shipped bug this prevents: dropping all mouse input whenever a modal appeared,
which users experienced as "the mouse freezes when a dialog opens".

### 7.8 Offer a gamepad fallback

If the bridge is absent or powered off, let the left analog stick drive the cursor
(velocity ∝ tilt², ~1400 px/s at full tilt, 0.15 deadzone). Disable it
automatically when the bridge connects.

One trap: the Siri Remote's dpad in relative mode does **not** report (0, 0) when
the user lifts their thumb. The last value persists and the cursor drifts forever.
Treat "no new stick value for 120 ms" as a release and zero the vector.

---

## 8. Non-negotiable rules

Each of these is a bug that actually shipped.

### 8.1 Run `CBCentralManager` on a dedicated serial queue

```objc
_btq = dispatch_queue_create("x1.mouse", DISPATCH_QUEUE_SERIAL);
_central = [[CBCentralManager alloc] initWithDelegate:self queue:_btq];
```

On the main queue, whenever the main thread is busy, hundreds of reports queue up
and then land at once. Measured symptom: the pointer froze for 14 s and 34 s, then
every buffered click fired in a burst. Never do synchronous work, waiting, or
run-loop pumping anywhere in the input path.

### 8.2 Coalesce on the Bluetooth queue, guard with `os_unfair_lock`

Sum deltas on the BLE queue and hand them to the main queue only when no delivery
is already pending. Protect the accumulator with `os_unfair_lock` —
**never `dispatch_sync`**, which lets the two queues wait on each other.

### 8.3 Flush pending movement before any button or wheel event

Otherwise the click is processed at a stale position and lands where the cursor is
not. Do the flush and the button dispatch in the **same** main-queue block so they
cannot reorder.

### 8.4 Apply speed and acceleration per report, before summing

```
gain = speed × min(3.0, 1 + 0.06 × max(0, |d| − 3))
```

where `|d|` is the magnitude of that single report. Slow motion keeps the
configured speed for precision; a fast sweep gets up to 3×. Applying gain after
summation mixes fast and slow motion and smears the curve.

Default `speed = 0.4` (equivalent to Moonlight's divisor of 2.5). At 1800 DPI,
1.0 is unusably fast. Expose 0.1–2.0 in 0.1 steps, plus an on/off switch and a
connection indicator.

### 8.5 Release the link in the background, re-acquire on activation

The bridge accepts exactly one Apple TV connection and stops advertising once
connected (NimBLE's two-connection budget = Apple TV + mouse). If your app holds
the link while backgrounded, no other app can ever find the bridge.

Use `UIApplicationDidEnterBackgroundNotification`, **not** `willResignActive` —
the latter fires for system overlays while your app is still the active one.

### 8.6 Re-arm the connection; do not rescan

On disconnect, call `connectPeripheral:` again on the *same* peripheral and leave
the request standing with no timeout (the X1Kit approach). It reattaches far faster
than a rescan. Rescan only after an outright connect *failure*, after ~2 s.

### 8.7 Read `0x2908`; never assume discovery order

Both Report characteristics have UUID `0x2A4D`. Handle both the `NSData` and
`NSNumber` forms of the descriptor value.

### 8.8 Never gate logging behind `#if DEBUG`

On Apple TV, the release build *is* the build under test — installation only works
from a public GitHub release URL, so every log line you forgot costs a whole
release cycle. Keep the logging in and control verbosity at runtime from an
in-app diagnostics screen.

---

## 9. Diagnostics to log from the start

Build these in before the first device test, not after the first bug. One missing
log line equals one extra release.

| Line | Contents |
|---|---|
| `x1 state / scan / connect / reconnect` | Bluetooth state, discovery, connect, standing reconnect |
| `x1 report ref` | The `0x2908` value, once per connection |
| `x1 first report` | First raw bytes, once per connection |
| `x1 stats` (every 30 s) | xy reports, **merged**, deliveries, button reports, clicks, distance, speed, connected |
| `pointer send` (every 30 s) | moves sent, button down/up, wheel notches, clamp count |
| `cursor shape` | Remote cursor change — size, hotspot, hidden — on change only |
| `mouse modal` / `mouse focus` | Input over your own UI; always log a focus failure |

**`merged` is the health metric.** Zero means the main queue has headroom; a large
value means it is falling behind. Decide from the number rather than by feel.

Reference figures from a verified 7-minute session (firmware 0.6.0):

| Value | Result | Meaning |
|---|---|---|
| `subscribed=6/12` | all 6 input reports | the other 6 are Output/Feature reports with no CCCD — normal |
| `rx=6687 fwd=6503` | difference ≈ 193 button reports | layout parsing is correct; effectively nothing dropped |
| `clamp=0` | no saturation | 1800 DPI never exceeds 12 bits — no divisor needed |
| `nerr=0` | no send failures | Apple TV link is stable |
| `itvl=24` | 30 ms | requested 15–30 ms, got the upper bound |

Write diagnostics into the app's **own container** (`Library/Caches/Diag/`).
`Documents` is refused on tvOS, `Application Support` cannot be created, and
nothing under `/var/mobile/Media/` is writable. Treat `Caches` as erasable and log
the folder-creation failure itself as an error — otherwise you cannot tell an
empty log from a missing one.

---

## 10. On-device verification order

Do these in order. Each step isolates one layer.

1. **No app code at all.** Flash the firmware, set the virtual cursor pattern to
   `circle` (console command `p`), and open any existing app that speaks the X1
   profile. If the cursor draws a circle, the whole BLE path — service UUID, report
   references, 12-bit packing, sign handling, connection parameters, tvOS
   subscription — is proven at once. Set it back to `off` afterwards.
2. **Your client, movement only.** Cursor follows the mouse; `x1 stats` shows
   `xy` rising and `merged` near zero.
3. **Buttons and wheel.** Single clicks, press-and-drag, text selection,
   one notch at a time and fast scrolling.
4. **Hotspot.** Click a small target precisely with the cursor's tip, not its
   corner.
5. **Your own modal UI.** Move, select and cancel inside an alert or settings sheet.
6. **App switching.** Leave the app, open another app that uses the bridge, confirm
   it attaches; return and confirm yours re-attaches.
7. **Power cycle.** Power the mouse off and on; it should reattach without touching
   the pairing button.
8. **Read the numbers.** `merged` in `x1 stats`, clamp count in `pointer send`.

---

## 11. Failure modes

| Symptom | Cause and fix |
|---|---|
| Bridge missing from Apple TV Bluetooth settings | Expected. The app connects directly; it never appears there. |
| Nothing moves, no errors logged | `0x2908` not read, so neither channel bound. §8.7. |
| Cursor freezes, then a burst of clicks | `CBCentralManager` on the main queue. §8.1. |
| Clicks land away from the cursor | Pending movement not flushed before the button (§8.3), or hotspot ignored (§7.4). |
| Pointer stutters under load | Check `merged`. Large ⇒ main queue is behind. |
| Cursor jumps on fast movement | Check the clamp count. Large ⇒ coordinate saturation; measured 0 on the 1679. |
| Works once, dead after a power cycle | Mouse-side IRK/RPA resolution — firmware, not app. Clear the stored mouse and re-pair. |
| Other apps can no longer find the bridge | Your app is holding the link in the background. §8.5. |
| Mouse freezes when a dialog opens | Input discarded during modal presentation instead of being routed to focus. §7.7. |
| View scrolls forever on its own | Edge auto-scroll in the mouse path. §7.6. |
| Cursor drifts with no input | Stale gamepad stick value. §7.8. |
| Mouse will not pair with the bridge | Bluetooth Classic mouse. The ESP32-C3 is LE-only. §3. |

---

## 12. Out of scope

- **System-wide mouse support.** This gives *your app* a mouse. It cannot give one
  to tvOS, the Home screen, or any other app.
- **tvOS 18+ / newer devices.** Verified on tvOS 16.6. Sideloading is the gating
  factor, not the protocol.
- **Replacing the mouse's own board** (wiring an nRF52840 directly). Evaluated and
  rejected: no gain over the bridge and battery life suffers badly.
- **A second BLE central connection.** Two CoreBluetooth slots exist and the bridge
  uses one.

---

## 13. What is in this repository

| Path | Contents |
|---|---|
| `AGENT_GUIDE.md` | This document. |
| `firmware/x1bridge/` | ESP-IDF v5.4 firmware source for the ESP32-C3 bridge. |
| `tools/bridgetool/` | Cross-platform GUI for flashing the firmware and re-pairing a mouse without a terminal. |
| `reference/client-objc/` | The verified client as shipped, with its original comments. |
| `docs/BRIDGE_SETUP.md` | End-user setup: flashing, LED codes, changing mice, troubleshooting. |

Release assets: `x1bridge-merged.bin` (flash at `0x0`),
`X1BridgeTool-mac-intel.dmg`, `X1BridgeTool-mac-apple-silicon.dmg`,
`X1BridgeTool.exe`, and this guide.
