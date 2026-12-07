// hidparse.h — HID Report Map(0x2A4B) 파서
//
// 왜 필요한가:
//   마우스의 리포트 레이아웃은 제품마다 다르다. 1679는 최대 1800 DPI이므로 델타가 8비트가
//   아니라 12·16비트일 수 있고, 리포트 ID를 쓸 수도 안 쓸 수도 있으며, 버튼 수와 패딩 위치도
//   다르다. "앞 1바이트 버튼 + int8 X + int8 Y" 같은 고정 가정은 조용히 틀린 좌표를 만든다
//   (커서가 엉뚱하게 튀거나 아예 안 움직인다). 그래서 기기가 알려주는 서술자를 읽는다.
//
// 범위:
//   마우스 중계에 필요한 네 필드(버튼 / X / Y / 휠)의 비트 오프셋과 비트 폭만 찾는다.
//   HID 서술자 전체를 일반화하지 않는다 — 긴 아이템(0xFE)과 Output·Feature는 건너뛴다.
//
// 좌표계 주의: HID의 Y는 아래가 양수다. X1 프로파일도 같으므로 뒤집지 않는다.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HIDP_MAX_REPORTS 4

typedef struct {
    int16_t off;    // 리포트 ID 바이트를 제외한 payload 기준 비트 오프셋. 없으면 -1
    uint8_t bits;   // 비트 폭
    bool    is_signed;
} hidp_field_t;

typedef struct {
    uint8_t      report_id;    // 0 = 리포트 ID를 쓰지 않는 서술자
    uint16_t     total_bits;   // 이 리포트의 Input 비트 합계
    hidp_field_t btn;
    hidp_field_t x;
    hidp_field_t y;
    hidp_field_t wheel;
    bool         usable;       // x·y가 둘 다 있으면 참
} hidp_report_t;

typedef struct {
    hidp_report_t reports[HIDP_MAX_REPORTS];
    uint8_t       count;         // 채워진 reports 개수
    bool          uses_ids;      // 서술자에 Report ID 아이템이 있었나
    uint16_t      consumed;      // 파싱한 바이트 수
    uint16_t      skipped_items; // 이해하지 못해 건너뛴 아이템 수 (0이 아니면 로그로 본다)
} hidp_map_t;

// 성공 true. map은 항상 초기화된다.
bool hidp_parse(const uint8_t *desc, size_t len, hidp_map_t *map);

// report_id에 해당하는 리포트를 찾는다. 없으면 NULL.
const hidp_report_t *hidp_find(const hidp_map_t *map, uint8_t report_id);

// payload에서 필드를 꺼낸다. 필드가 없으면 0. LSB-first, 필요하면 부호확장.
int32_t hidp_extract(const hidp_field_t *f, const uint8_t *payload, size_t len);

#ifdef __cplusplus
}
#endif
