#import "RDX1Mouse.h"
#import "RDInputRouter.h"
#import "RDSettings.h"
#import "DiagLog.h"

#import <CoreBluetooth/CoreBluetooth.h>
#import <UIKit/UIKit.h>
#import <os/lock.h>

// X1 서비스. 중계기 펌웨어(firmware/x1bridge/main/x1_profile.c)와 같은 값이어야 한다.
static NSString *const kX1Service     = @"2B080000-BDB5-F6EB-24AE-9D6AB282AB63";
static NSString *const kCharProto     = @"2A4E";
static NSString *const kCharReport    = @"2A4D";
static NSString *const kDescReportRef = @"2908";

static int16_t sx12(uint16_t v) {
    v &= 0x0FFF;
    return (int16_t)((v & 0x0800) ? (int16_t)(v | 0xF000) : (int16_t)v);
}

@interface RDX1Mouse () <CBCentralManagerDelegate, CBPeripheralDelegate>
@end

@implementation RDX1Mouse {
    // CoreBluetooth 는 전용 직렬 큐에서 돈다. 메인 큐에 붙이면 메인이 바쁠 때
    // 리포트가 수백 개 쌓였다가 한꺼번에 처리된다(브라우저 1.4.1 실측: 14초·34초
    // 멈춤 뒤 클릭 몰림). 메인은 합산된 결과만 받는다.
    dispatch_queue_t  _btq;
    CBCentralManager *_central;
    CBPeripheral     *_peer;
    __weak RDInputRouter *_router;

    CBCharacteristic *_xyChar;
    CBCharacteristic *_btnChar;
    CBCharacteristic *_protoChar;

    // 합산기. 블루투스 큐가 더하고 메인 큐가 꺼내 간다.
    // os_unfair_lock 을 쓴다 — dispatch_sync 를 쓰면 두 큐가 서로를 기다릴 수 있다.
    os_unfair_lock    _accLock;
    CGFloat           _accDX, _accDY;
    BOOL              _deliveryPending;

    RDButtonMask      _lastButtons;
    BOOL              _wantScan;
    BOOL              _loggedFirstReport;
    id                _bgObs, _fgObs;

    // 통계. merged 가 0 이면 메인이 여유 있다는 뜻이고, 크면 메인이 밀리고 있다는 뜻이다.
    uint64_t _xyN, _btnN, _clickN, _unknownN, _deliveries, _merged;
    double   _distance;
    NSTimeInterval _lastStatsAt;
}

- (instancetype)initWithRouter:(RDInputRouter *)router {
    if ((self = [super init])) {
        _router = router;
        _accLock = OS_UNFAIR_LOCK_INIT;
        _btq = dispatch_queue_create("rd4tvos.x1", DISPATCH_QUEUE_SERIAL);
        // 백그라운드 복원은 tvOS 에서 지원되지 않는다. 옵션을 주지 않는다.
        _central = [[CBCentralManager alloc] initWithDelegate:self queue:_btq];
    }
    return self;
}

- (void)dealloc {
    if (_bgObs) [NSNotificationCenter.defaultCenter removeObserver:_bgObs];
    if (_fgObs) [NSNotificationCenter.defaultCenter removeObserver:_fgObs];
}

// ---------------------------------------------------------------- 수명주기

- (void)start {
    if (!RDSettings.shared.mouseEnabled) {
        DLogI(DLCatInput, @"x1 설정에서 꺼져 있음 — 스캔하지 않는다");
        return;
    }
    _wantScan = YES;
    _lastStatsAt = CFAbsoluteTimeGetCurrent();

    // 앱이 백그라운드로 가면 연결을 놓는다. 안 그러면 Moonlight·브라우저가
    // 중계기를 못 찾는다(중계기는 애플TV 연결을 하나만 받는다).
    // willResignActive 로는 놓지 않는다 — 시스템 오버레이에도 뜨기 때문이다.
    __weak typeof(self) ws = self;
    _bgObs = [NSNotificationCenter.defaultCenter
        addObserverForName:UIApplicationDidEnterBackgroundNotification object:nil
                     queue:NSOperationQueue.mainQueue
                usingBlock:^(NSNotification *n) { [ws _releaseForBackground]; }];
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
        [self _logStatsForced:YES];
    });
}

- (void)_releaseForBackground {
    DLogI(DLCatInput, @"x1 백그라운드 — 중계기 연결을 놓는다");
    dispatch_async(_btq, ^{
        if (self->_central.isScanning) [self->_central stopScan];
        if (self->_peer) [self->_central cancelPeripheralConnection:self->_peer];
    });
}

- (void)_reacquire {
    if (!_wantScan) return;
    DLogI(DLCatInput, @"x1 활성 복귀 — 다시 잡는다");
    dispatch_async(_btq, ^{ [self _scanIfPossible]; });
}

- (BOOL)scanning { return _central.isScanning; }
- (BOOL)connected { return _peer.state == CBPeripheralStateConnected && _xyChar != nil; }
- (NSString *)deviceName { return _peer.name; }
- (NSUInteger)xyReports { return (NSUInteger)_xyN; }
- (NSUInteger)btnReports { return (NSUInteger)_btnN; }

- (NSString *)statusLine {
    if (!RDSettings.shared.mouseEnabled) return @"꺼짐 (설정에서 켤 수 있습니다)";
    if (self.connected) {
        return [NSString stringWithFormat:@"연결됨 (%@)  좌표 %llu  버튼 %llu  속도 %.1f",
                _peer.name ?: @"X1", _xyN, _btnN, RDSettings.shared.mouseSpeed];
    }
    if (_central.state != CBManagerStatePoweredOn) return @"블루투스가 꺼져 있습니다";
    if (_peer) return @"연결 중…";
    return _central.isScanning ? @"중계기를 찾는 중…" : @"대기";
}

// ---------------------------------------------------------------- 스캔·연결

- (void)_scanIfPossible {
    if (!_wantScan || _central.state != CBManagerStatePoweredOn || _peer) return;
    CBUUID *svc = [CBUUID UUIDWithString:kX1Service];
    NSArray<CBPeripheral *> *known =
        [_central retrieveConnectedPeripheralsWithServices:@[svc]];
    if (known.count > 0) {
        DLogI(DLCatInput, @"x1 이미 연결된 기기를 찾음 n=%lu", (unsigned long)known.count);
        [self _connect:known.firstObject];
        return;
    }
    [_central scanForPeripheralsWithServices:@[svc]
                                     options:@{CBCentralManagerScanOptionAllowDuplicatesKey: @NO}];
    DLogI(DLCatInput, @"x1 scan 시작");
}

- (void)_connect:(CBPeripheral *)p {
    if (_central.isScanning) [_central stopScan];
    _peer = p;
    p.delegate = self;
    // 타임아웃 없이 걸어 둔다(X1Kit 방식). 중계기가 켜지면 바로 붙는다.
    [_central connectPeripheral:p options:nil];
    DLogI(DLCatInput, @"x1 connect 대기 등록 name=%@ id=%@",
          p.name ?: @"-", p.identifier.UUIDString);
}

// ---------------------------------------------------------------- 합산·전달

/// 블루투스 큐에서 부른다. 이동을 합산만 하고, 메인에는 대기 중인 전달이 없을 때만 넘긴다.
- (void)_accumulateDX:(CGFloat)dx dy:(CGFloat)dy {
    BOOL schedule = NO;
    os_unfair_lock_lock(&_accLock);
    _accDX += dx;
    _accDY += dy;
    if (!_deliveryPending) {
        _deliveryPending = YES;
        schedule = YES;
    } else {
        _merged++;
    }
    os_unfair_lock_unlock(&_accLock);

    if (!schedule) return;
    __weak typeof(self) ws = self;
    dispatch_async(dispatch_get_main_queue(), ^{ [ws _drainOnMain]; });
}

/// 메인 큐에서만 부른다.
- (CGPoint)_takeAccumulated {
    os_unfair_lock_lock(&_accLock);
    CGPoint d = CGPointMake(_accDX, _accDY);
    _accDX = _accDY = 0;
    _deliveryPending = NO;
    os_unfair_lock_unlock(&_accLock);
    return d;
}

- (void)_drainOnMain {
    CGPoint d = [self _takeAccumulated];
    if (d.x == 0 && d.y == 0) return;
    _deliveries++;
    _distance += hypot(d.x, d.y);
    [_router applyDelta:d from:RDInputSourceX1];
}

// ---------------------------------------------------------------- central

- (void)centralManagerDidUpdateState:(CBCentralManager *)central {
    DLogI(DLCatInput, @"x1 bluetooth state=%ld", (long)central.state);
    if (central.state == CBManagerStatePoweredOn) {
        [self _scanIfPossible];
    } else {
        RDInputRouter *r = _router;
        dispatch_async(dispatch_get_main_queue(), ^{
            [r noteSource:RDInputSourceX1 available:NO name:nil];
        });
    }
}

- (void)centralManager:(CBCentralManager *)central
 didDiscoverPeripheral:(CBPeripheral *)peripheral
     advertisementData:(NSDictionary<NSString *,id> *)adv
                  RSSI:(NSNumber *)rssi {
    DLogI(DLCatInput, @"x1 found name=%@ rssi=%@", peripheral.name ?: @"-", rssi);
    [self _connect:peripheral];
}

- (void)centralManager:(CBCentralManager *)central
  didConnectPeripheral:(CBPeripheral *)peripheral {
    DLogI(DLCatInput, @"x1 connected — 서비스 탐색");
    _loggedFirstReport = NO;
    [peripheral discoverServices:@[[CBUUID UUIDWithString:kX1Service]]];
}

- (void)centralManager:(CBCentralManager *)central
didFailToConnectPeripheral:(CBPeripheral *)peripheral error:(NSError *)error {
    DLogE(DLCatInput, error.domain ?: @"cb", error.code, @"x1 connect 실패");
    _peer = nil;
    // 연결 실패일 때만 잠시 쉬었다 다시 스캔한다.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2 * NSEC_PER_SEC)), _btq, ^{
        [self _scanIfPossible];
    });
}

- (void)centralManager:(CBCentralManager *)central
didDisconnectPeripheral:(CBPeripheral *)peripheral error:(NSError *)error {
    DLogW(DLCatInput, @"x1 끊김 err=%@ xy=%llu btn=%llu",
          error.localizedDescription ?: @"-", _xyN, _btnN);
    _xyChar = _btnChar = _protoChar = nil;
    RDInputRouter *r = _router;
    dispatch_async(dispatch_get_main_queue(), ^{
        [r noteSource:RDInputSourceX1 available:NO name:nil];
    });
    // 재스캔하지 않고 같은 장치에 연결을 걸어 둔다. 재스캔보다 빨리 붙는다.
    if (_wantScan && peripheral) {
        _peer = peripheral;
        peripheral.delegate = self;
        [_central connectPeripheral:peripheral options:nil];
        DLogI(DLCatInput, @"x1 reconnect 대기 등록");
    } else {
        _peer = nil;
    }
}

// ---------------------------------------------------------------- peripheral

- (void)peripheral:(CBPeripheral *)peripheral didDiscoverServices:(NSError *)error {
    if (error) { DLogE(DLCatInput, error.domain, error.code, @"x1 서비스 탐색 실패"); return; }
    for (CBService *s in peripheral.services) {
        [peripheral discoverCharacteristics:nil forService:s];
    }
}

- (void)peripheral:(CBPeripheral *)peripheral
didDiscoverCharacteristicsForService:(CBService *)service
             error:(NSError *)error {
    if (error) { DLogE(DLCatInput, error.domain, error.code, @"x1 특성 탐색 실패"); return; }
    for (CBCharacteristic *c in service.characteristics) {
        NSString *u = c.UUID.UUIDString.uppercaseString;
        if ([u hasPrefix:kCharProto]) {
            _protoChar = c;
            uint8_t v = 0x00;   // Boot Protocol — X1 직결 모드
            [peripheral writeValue:[NSData dataWithBytes:&v length:1]
                 forCharacteristic:c type:CBCharacteristicWriteWithResponse];
            DLogI(DLCatInput, @"x1 protocol-mode write 0x00");
        } else if ([u hasPrefix:kCharReport]) {
            // 0x2908 을 읽어야 XY 인지 버튼인지 갈린다. 고정 순서를 가정하지 않는다.
            [peripheral discoverDescriptorsForCharacteristic:c];
        }
    }
}

- (void)peripheral:(CBPeripheral *)peripheral
didDiscoverDescriptorsForCharacteristic:(CBCharacteristic *)characteristic
             error:(NSError *)error {
    if (error) { DLogE(DLCatInput, error.domain, error.code, @"x1 디스크립터 탐색 실패"); return; }
    for (CBDescriptor *d in characteristic.descriptors) {
        if ([d.UUID.UUIDString.uppercaseString hasPrefix:kDescReportRef]) {
            [peripheral readValueForDescriptor:d];
        }
    }
}

- (void)peripheral:(CBPeripheral *)peripheral
didUpdateValueForDescriptor:(CBDescriptor *)descriptor error:(NSError *)error {
    if (error) { DLogE(DLCatInput, error.domain, error.code, @"x1 report-ref 읽기 실패"); return; }
    NSData *d = nil;
    if ([descriptor.value isKindOfClass:NSData.class]) d = descriptor.value;
    else if ([descriptor.value isKindOfClass:NSNumber.class]) {
        uint16_t v = (uint16_t)[(NSNumber *)descriptor.value unsignedShortValue];
        d = [NSData dataWithBytes:&v length:2];
    }
    if (d.length < 2) return;
    const uint8_t *b = d.bytes;
    CBCharacteristic *c = descriptor.characteristic;
    DLogI(DLCatInput, @"x1 report ref %02x%02x", b[0], b[1]);
    if (b[0] == 0x02) {
        _xyChar = c;
        [peripheral setNotifyValue:YES forCharacteristic:c];
    } else if (b[0] == 0x01) {
        _btnChar = c;
        [peripheral setNotifyValue:YES forCharacteristic:c];
    } else {
        DLogW(DLCatInput, @"x1 모르는 report-ref %02x%02x — 무시", b[0], b[1]);
        return;
    }
    if (_xyChar) {
        NSString *nm = peripheral.name ?: @"X1 Mouse";
        RDInputRouter *r = _router;
        dispatch_async(dispatch_get_main_queue(), ^{
            [r noteSource:RDInputSourceX1 available:YES name:nm];
        });
    }
}

- (void)peripheral:(CBPeripheral *)peripheral
didUpdateValueForCharacteristic:(CBCharacteristic *)characteristic error:(NSError *)error {
    if (error) { DLogE(DLCatInput, error.domain, error.code, @"x1 notify 오류"); return; }
    NSData *d = characteristic.value;
    const uint8_t *b = d.bytes;

    if (!_loggedFirstReport && d.length) {
        _loggedFirstReport = YES;
        DLogI(DLCatInput, @"x1 first report len=%lu bytes=%@",
              (unsigned long)d.length, [d subdataWithRange:NSMakeRange(0, MIN(d.length, 8u))]);
    }

    if (characteristic == _xyChar) {
        if (d.length < 3) { _unknownN++; return; }
        int16_t rx = sx12((uint16_t)(b[0] | ((b[1] & 0x0F) << 8)));
        int16_t ry = sx12((uint16_t)((b[2] << 4) | (b[1] >> 4)));
        _xyN++;
        [self _applyRawDX:rx dy:ry];
        [self _logStatsForced:NO];
        return;
    }

    if (characteristic == _btnChar) {
        if (d.length < 1) { _unknownN++; return; }
        _btnN++;
        RDButtonMask m = RDButtonNone;
        if (b[0] & 0x01) m |= RDButtonLeft;
        if (b[0] & 0x02) m |= RDButtonRight;
        if (b[0] & 0x04) m |= RDButtonMiddle;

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
        if (changed) {
            if (m & ~_lastButtons) _clickN++;
            _lastButtons = m;
        }
        if (!changed && wheel == 0) return;

        // 버튼·휠보다 대기 중인 이동을 먼저 비운다. 그래야 클릭이 커서가 보이는
        // 자리에서 일어난다. 같은 블록 안에서 순서대로 처리해 역전을 막는다.
        __weak typeof(self) ws = self;
        dispatch_async(dispatch_get_main_queue(), ^{
            __strong typeof(ws) s = ws;
            if (!s) return;
            [s _drainOnMain];
            if (changed) [s->_router applyButtons:m from:RDInputSourceX1];
            if (wheel)   [s->_router applyWheel:wheel from:RDInputSourceX1];
        });
        return;
    }
    _unknownN++;
}

/// 리포트 하나 단위로 가속을 적용한 뒤 합산한다. 합산 뒤에 적용하면
/// 빠른 움직임과 느린 움직임이 섞여 배율이 뭉개진다.
- (void)_applyRawDX:(int16_t)rx dy:(int16_t)ry {
    CGFloat mag = hypot((CGFloat)rx, (CGFloat)ry);
    CGFloat gain = [RDSettings.shared gainForMagnitude:mag];
    [self _accumulateDX:rx * gain dy:ry * gain];
}

- (void)_logStatsForced:(BOOL)force {
    NSTimeInterval now = CFAbsoluteTimeGetCurrent();
    if (!force && now - _lastStatsAt < 30.0) return;
    _lastStatsAt = now;
    DLogI(DLCatInput,
          @"x1 stats xy=%llu merged=%llu deliveries=%llu btn=%llu click=%llu "
          @"dist=%.0f speed=%.1f unknown=%llu conn=%d",
          _xyN, _merged, _deliveries, _btnN, _clickN, _distance,
          RDSettings.shared.mouseSpeed, _unknownN, (int)self.connected);
}

@end
