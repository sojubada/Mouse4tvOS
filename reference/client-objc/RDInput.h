// RDInput.h — 입력 3종의 공통 이벤트 타입
//
// 마우스·키보드·조이스틱은 어느 하나도 선택적 기능이 아니다(프로젝트 요구사항).
// 세 입력을 여기서 정의한 공통 이벤트로 정규화하고, 화면 백엔드(RDP/VNC)는
// 그 이벤트만 받는다. 백엔드가 바뀌어도 입력 코드를 다시 쓰지 않기 위해서다.
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

typedef NS_OPTIONS(NSUInteger, RDButtonMask) {
    RDButtonNone   = 0,
    RDButtonLeft   = 1 << 0,
    RDButtonRight  = 1 << 1,
    RDButtonMiddle = 1 << 2,
};

typedef NS_ENUM(NSInteger, RDInputSource) {
    RDInputSourceX1 = 0,      // ESP32-C3 중계기 (BLE)
    RDInputSourceKeyboard,    // GameController 키보드
    RDInputSourceGamepad,     // GameController 컨트롤러
};

/// 백엔드가 구현한다. 좌표는 원격 데스크톱 픽셀 기준이다(화면 픽셀이 아니다).
@protocol RDInputSink <NSObject>
- (void)inputPointerMovedTo:(CGPoint)remotePoint buttons:(RDButtonMask)buttons;
- (void)inputPointerButtons:(RDButtonMask)buttons at:(CGPoint)remotePoint;
- (void)inputWheel:(NSInteger)delta at:(CGPoint)remotePoint;
/// hidUsage 는 USB HID Keyboard/Keypad 페이지(0x07) 의 usage 값이다.
- (void)inputKeyHIDUsage:(uint16_t)hidUsage down:(BOOL)down;
@end

NS_ASSUME_NONNULL_END
