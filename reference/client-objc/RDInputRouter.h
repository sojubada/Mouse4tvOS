// RDInputRouter.h — 세 입력을 모아 커서 하나로 만든다
//
// 커서는 앱이 직접 그린다. tvOS 에는 시스템 포인터가 없다.
// 여기서 가속·경계·감도를 처리하고, 백엔드에는 원격 좌표만 넘긴다.
#import <Foundation/Foundation.h>
#import "RDInput.h"

NS_ASSUME_NONNULL_BEGIN

@protocol RDInputRouterDelegate <NSObject>
/// 커서를 다시 그려야 할 때. remotePoint 는 원격 데스크톱 픽셀 좌표.
- (void)inputRouterCursorDidMove:(CGPoint)remotePoint;
/// 입력원이 붙거나 떨어졌을 때 — 화면에 표시한다.
- (void)inputRouterSource:(RDInputSource)source available:(BOOL)available
                     name:(nullable NSString *)name;
@end

@interface RDInputRouter : NSObject

@property (nonatomic, weak, nullable) id<RDInputSink> sink;
@property (nonatomic, weak, nullable) id<RDInputRouterDelegate> delegate;

/// 원격 화면 크기. 커서가 이 범위를 벗어나지 않는다.
@property (nonatomic) CGSize remoteSize;
@property (nonatomic, readonly) CGPoint cursor;
@property (nonatomic, readonly) RDButtonMask buttons;

/// 1.0 이 기본. 높이면 같은 손 움직임에 커서가 더 간다.
@property (nonatomic) CGFloat sensitivity;
/// 켜면 빠르게 움직일 때 더 멀리 간다(원격 데스크톱에서 화면을 가로지르기 쉽다).
@property (nonatomic) BOOL acceleration;

- (void)start;
- (void)stop;

/// 입력원이 호출한다.
- (void)applyDelta:(CGPoint)delta from:(RDInputSource)source;
- (void)applyButtons:(RDButtonMask)buttons from:(RDInputSource)source;
- (void)applyWheel:(NSInteger)delta from:(RDInputSource)source;
- (void)applyKeyHIDUsage:(uint16_t)usage down:(BOOL)down;

/// 조이스틱 축 값(-1..1). 매 프레임 호출된다. 0 이면 멈춘다.
- (void)applyStickX:(CGFloat)x y:(CGFloat)y;
/// 스틱/터치면 입력을 끊을 때 남은 값을 버린다. 안 버리면 커서가 계속 흐른다.
- (void)clearStick;

- (void)centerCursor;
- (void)noteSource:(RDInputSource)source available:(BOOL)available
              name:(nullable NSString *)name;

@end

NS_ASSUME_NONNULL_END
