// RDX1Mouse.h — ESP32-C3 중계기에 붙는 CoreBluetooth 센트럴
//
// tvOS 에는 시스템 포인터가 없고 CoreBluetooth 는 central 역할만 제공한다.
// 그래서 중계기가 Citrix X1 호환 peripheral 이 되고, 앱이 여기에 직접 붙어
// 좌표를 읽는다. 시스템 블루투스 설정에서 페어링하지 않는다 — 특성이 평문이다.
//
// 프로토콜(X1Kit 에서 확보, 2026-11-30 실기기 확인):
//   Service  2B080000-BDB5-F6EB-24AE-9D6AB282AB63
//    ├ 0x2A4E Protocol Mode    0x00 을 1바이트 write → 직결 모드
//    └ 0x2A4D Report (notify)  0x2908 디스크립터로 채널을 가른다
//                              {0x02,0x01} = XY, {0x01,0x01} = 버튼·휠
//
// XY 는 3바이트 12비트 패킹이다:
//   dx = b0 | ((b1 & 0x0F) << 8)      (12비트 부호확장)
//   dy = (b2 << 4) | (b1 >> 4)        (12비트 부호확장)
#import <Foundation/Foundation.h>

@class RDInputRouter;

NS_ASSUME_NONNULL_BEGIN

@interface RDX1Mouse : NSObject

- (instancetype)initWithRouter:(RDInputRouter *)router;

@property (nonatomic, readonly) BOOL scanning;
@property (nonatomic, readonly) BOOL connected;
@property (nonatomic, readonly, nullable) NSString *deviceName;
@property (nonatomic, readonly) NSUInteger xyReports;
@property (nonatomic, readonly) NSUInteger btnReports;

- (void)start;
- (void)stop;
- (NSString *)statusLine;

@end

NS_ASSUME_NONNULL_END
