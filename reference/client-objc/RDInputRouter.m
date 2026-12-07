#import "RDInputRouter.h"
#import "RDSettings.h"
#import "DiagLog.h"

#import <QuartzCore/QuartzCore.h>

// 조이스틱은 기울기를 속도로 바꾸므로 프레임마다 돌아야 한다.
static const CGFloat kStickMaxPxPerSec = 1400.0;
static const CGFloat kStickDeadzone    = 0.15;
// 스틱이 이 시간 동안 새 값을 주지 않으면 손을 뗀 것으로 본다.
// 시리 리모컨의 dpad 는 상대 모드에서 손을 떼도 (0,0) 을 돌려주지 않는다.
// 그래서 마지막 값이 그대로 남아 커서가 한 방향으로 계속 흐른다.
static const CFTimeInterval kStickIdleTimeout = 0.12;

@implementation RDInputRouter {
    CGPoint      _cursor;          // 원격 픽셀 단위, 실수형으로 들고 있는다
    RDButtonMask _buttons;
    CADisplayLink *_link;
    CGFloat      _stickX, _stickY;
    CFTimeInterval _lastTick;
    CFTimeInterval _stickAt;
    uint64_t       _stickIdleDrops;
    BOOL         _moveDirty;

    uint64_t _nMoveSent, _nButtonDown, _nButtonUp, _nWheel, _nKey;
    uint64_t _nClampX, _nClampY;
    NSTimeInterval _lastStatsAt;
}

- (instancetype)init {
    if ((self = [super init])) {
        _remoteSize = CGSizeMake(1920, 1080);
        _cursor = CGPointMake(960, 540);
        // 가속·속도는 리포트 단위로 RDX1Mouse 가 이미 적용한다. 여기서 또 곱하지 않는다.
        _sensitivity = 1.0;
        _acceleration = NO;
    }
    return self;
}

- (CGPoint)cursor { return _cursor; }
- (RDButtonMask)buttons { return _buttons; }

- (void)start {
    if (_link) return;
    _link = [CADisplayLink displayLinkWithTarget:self selector:@selector(_tick:)];
    _link.preferredFramesPerSecond = 60;
    [_link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    _lastTick = CACurrentMediaTime();
    _lastStatsAt = CFAbsoluteTimeGetCurrent();
    DLogI(DLCatInput, @"router start remote=%.0fx%.0f speed=%.1f",
          _remoteSize.width, _remoteSize.height, RDSettings.shared.mouseSpeed);
}

- (void)stop {
    [_link invalidate];
    _link = nil;
    [self _logStats:YES];
}

- (void)centerCursor {
    _cursor = CGPointMake(_remoteSize.width / 2, _remoteSize.height / 2);
    _moveDirty = YES;
    [self _flushMove];
}

- (void)setRemoteSize:(CGSize)remoteSize {
    if (remoteSize.width < 1 || remoteSize.height < 1) return;
    _remoteSize = remoteSize;
    _cursor.x = MIN(MAX(_cursor.x, 0), remoteSize.width - 1);
    _cursor.y = MIN(MAX(_cursor.y, 0), remoteSize.height - 1);
    DLogI(DLCatInput, @"remote size -> %.0fx%.0f", remoteSize.width, remoteSize.height);
}

// ---------------------------------------------------------------- 이동

- (void)applyDelta:(CGPoint)delta from:(RDInputSource)source {
    if (delta.x == 0 && delta.y == 0) return;
    [self _moveBy:delta.x * _sensitivity dy:delta.y * _sensitivity];
}

- (void)applyStickX:(CGFloat)x y:(CGFloat)y {
    _stickX = (fabs(x) < kStickDeadzone) ? 0 : x;
    _stickY = (fabs(y) < kStickDeadzone) ? 0 : y;
    _stickAt = CACurrentMediaTime();
}

/// 스틱 입력원을 끌 때·장치가 빠질 때 반드시 부른다.
/// 값을 남겨 두면 입력이 끊긴 뒤에도 틱이 그 속도로 커서를 계속 밀어 낸다.
- (void)clearStick {
    if (_stickX == 0 && _stickY == 0) return;
    DLogI(DLCatInput, @"stick 해제 — 남은 값 x=%.2f y=%.2f 버림", _stickX, _stickY);
    _stickX = _stickY = 0;
}

- (void)_tick:(CADisplayLink *)link {
    CFTimeInterval now = link.timestamp;
    CFTimeInterval dt = now - _lastTick;
    _lastTick = now;

    // 손을 뗀 뒤 남은 값으로 커서가 흐르는 것을 막는다.
    if ((_stickX != 0 || _stickY != 0) &&
        (now - _stickAt) > kStickIdleTimeout) {
        _stickIdleDrops++;
        [self clearStick];
    }

    if ((_stickX != 0 || _stickY != 0) && dt > 0 && dt < 0.25) {
        // 스틱은 기울기의 제곱으로 속도를 준다 — 미세 조작과 빠른 이동을 겸한다.
        CGFloat vx = _stickX * fabs(_stickX) * kStickMaxPxPerSec;
        CGFloat vy = _stickY * fabs(_stickY) * kStickMaxPxPerSec;
        [self _moveBy:vx * dt dy:vy * dt];
    }

    // 이동 이벤트는 화면 갱신 주기마다 한 번만 보낸다. 리포트마다 보내면
    // 원격으로 가는 패킷이 쓸데없이 늘고, 커서는 어차피 60Hz 로만 보인다.
    [self _flushMove];
    [self _logStats:NO];
}

- (void)_moveBy:(CGFloat)dx dy:(CGFloat)dy {
    CGFloat nx = _cursor.x + dx;
    CGFloat ny = _cursor.y + dy;
    if (nx < 0) { nx = 0; _nClampX++; }
    if (ny < 0) { ny = 0; _nClampY++; }
    if (nx > _remoteSize.width - 1)  { nx = _remoteSize.width - 1;  _nClampX++; }
    if (ny > _remoteSize.height - 1) { ny = _remoteSize.height - 1; _nClampY++; }
    if (nx == _cursor.x && ny == _cursor.y) return;
    _cursor.x = nx;
    _cursor.y = ny;
    _moveDirty = YES;
}

/// 대기 중인 이동을 즉시 내보낸다. 버튼·휠 직전에도 부른다 —
/// 그래야 클릭이 커서가 보이는 자리에서 일어난다.
- (void)_flushMove {
    if (!_moveDirty) return;
    _moveDirty = NO;
    _nMoveSent++;
    [self.sink inputPointerMovedTo:_cursor buttons:_buttons];
    [self.delegate inputRouterCursorDidMove:_cursor];
}

// ---------------------------------------------------------------- 버튼·휠·키

- (void)applyButtons:(RDButtonMask)buttons from:(RDInputSource)source {
    if (buttons == _buttons) return;
    [self _flushMove];
    RDButtonMask down = buttons & ~_buttons;
    RDButtonMask up = _buttons & ~buttons;
    if (down) _nButtonDown++;
    if (up) _nButtonUp++;
    DLogD(DLCatInput, @"buttons 0x%02lx -> 0x%02lx at=%.0f,%.0f",
          (unsigned long)_buttons, (unsigned long)buttons, _cursor.x, _cursor.y);
    _buttons = buttons;
    // 누름과 뗌을 해석하지 않고 그대로 넘긴다. 원격의 끌기·길게 누르기가 되어야 한다.
    [self.sink inputPointerButtons:buttons at:_cursor];
}

- (void)applyWheel:(NSInteger)delta from:(RDInputSource)source {
    if (delta == 0) return;
    [self _flushMove];
    _nWheel += (uint64_t)labs((long)delta);
    // 노치를 그대로 넘긴다. 부드럽게 굴리는 것은 원격 OS 가 한다.
    [self.sink inputWheel:delta at:_cursor];
}

- (void)applyKeyHIDUsage:(uint16_t)usage down:(BOOL)down {
    _nKey++;
    [self.sink inputKeyHIDUsage:usage down:down];
}

- (void)noteSource:(RDInputSource)source available:(BOOL)available
              name:(NSString *)name {
    DLogI(DLCatInput, @"source %ld %@ name=%@", (long)source,
          available ? @"available" : @"gone", name ?: @"-");
    [self.delegate inputRouterSource:source available:available name:name];
}

- (void)_logStats:(BOOL)force {
    NSTimeInterval now = CFAbsoluteTimeGetCurrent();
    if (!force && now - _lastStatsAt < 30.0) return;
    _lastStatsAt = now;
    DLogI(DLCatInput,
          @"pointer send move=%llu down=%llu up=%llu wheel=%llu key=%llu "
           "clamp=%llu/%llu stick=%.2f,%.2f idledrop=%llu",
          _nMoveSent, _nButtonDown, _nButtonUp, _nWheel, _nKey, _nClampX, _nClampY,
          _stickX, _stickY, _stickIdleDrops);
}

@end
