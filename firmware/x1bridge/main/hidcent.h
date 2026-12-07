// hidcent.h — BLE central: 실제 마우스(HOGP)를 물어 X1 경로로 중계한다 (2단계)
//
// 대상: Microsoft Surface Mobile / Modern Mobile Mouse (1679 / 1679C), BLE 4.2 HOGP.
// 다른 BLE 마우스도 같은 경로로 붙는다 — 레이아웃은 Report Map 을 읽어서 알아낸다.
//
// 네 가지 요구사항 (claude/rd4tvos-strategy.md §8.2):
//   1. 본딩 필수. HOGP 는 암호화 없이 리포트 알림을 주지 않는다. LE SC(Just Works)로
//      본딩하고 LTK·IRK 를 NVS 에 남긴다.
//   2. IRK 로 RPA 를 해석한다. 없으면 "처음엔 되는데 전원 끄면 다시 안 붙는" 증상이 난다.
//   3. Report Map(0x2A4B) 을 파싱한다. 고정 레이아웃을 가정하지 않는다 (hidparse.c).
//   4. 스캔·광고 상태기계. 스캔은 마우스가 안 붙어 있을 때만 돌린다.
//
// 라디오 공유: C3 는 2.4GHz 안테나가 하나다. 애플TV 쪽 광고는 항상 켜 두고, 스캔은
// 마우스 미연결 구간에만 돈다. 연결되면 스캔을 멈춘다 — 동시 점유 구간을 짧게 둔다.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// 이름으로 더 거르고 싶을 때 쓴다. 빈 문자열이면 이름을 보지 않는다.
// (1679 의 광고 이름은 기기마다 다를 수 있어 기본은 서비스 UUID 0x1812 로만 고른다.)
#define HC_NAME_FILTER ""

typedef enum {
    HC_IDLE = 0,
    HC_SCAN,
    HC_CONNECTING,
    HC_ENCRYPTING,
    HC_DISC_SVC,
    HC_DISC_CHR,
    HC_DISC_DSC,
    HC_READ_REF,
    HC_READ_MAP,
    HC_SET_PROTO,
    HC_SUBSCRIBE,
    HC_RUNNING,
    HC_STATE_COUNT
} hc_state_t;

typedef struct {
    hc_state_t state;
    bool     scanning;
    bool     pair_window;      // 미본딩 기기를 받아들이는 중인가
    bool     bonded;           // NVS 에 본딩 기록이 있는가
    uint8_t  peer_addr[6];     // 붙어 있는(또는 마지막) 마우스 주소
    uint8_t  peer_addr_type;
    bool     encrypted;
    uint8_t  report_chrs;      // 발견한 0x2A4D 개수
    uint8_t  subscribed;        // CCCD 를 켠 개수
    uint8_t  map_reports;      // 파싱된 리포트 개수
    uint16_t map_len;          // 읽은 Report Map 바이트 수
    uint16_t map_skipped;      // 파서가 건너뛴 아이템 수
    uint16_t mtu;
    uint16_t conn_itvl_125us;
    uint32_t conn_count;
    uint32_t disc_seen;        // 스캔에서 본 광고 수
    uint32_t rx_reports;       // 받은 리포트 알림 수
    uint32_t rx_unmapped;      // 레이아웃을 몰라 버린 리포트 수
    uint32_t fwd_xy;           // X1 으로 보낸 XY 수
    uint32_t fwd_btn;          // X1 으로 보낸 버튼·휠 수
    uint32_t clamped;          // 12비트 범위를 넘겨 잘린 축의 수
    uint32_t enc_fail;
    uint32_t last_rx_ms_ago;
} hc_status_t;

// x1_init() 다음에 부른다. 호스트 동기 시점에 스캔이 시작된다.
void hidcent_init(void);

void        hidcent_get_status(hc_status_t *out);
const char *hidcent_state_name(hc_state_t s);

// 미본딩 마우스를 받아들이는 창을 연다(ms). 마우스 바닥 버튼을 5초 길게 눌러
// 페어링 모드로 넣은 직후에 부른다. 0 이면 닫는다.
void hidcent_open_pair_window(uint32_t ms);

// 저장된 본딩을 모두 지운다. 마우스를 바꿀 때 쓴다.
void hidcent_forget_bonds(void);

// 버튼·휠 중계 스위치. 기본 켜짐. 원격 세션에서 오클릭이 걱정되면 끈다.
void hidcent_set_buttons(bool on);
bool hidcent_buttons(void);

// 주기적으로 부른다(메인 루프). 페어링 창 만료와 스캔 재개를 처리한다.
void hidcent_tick(void);

#ifdef __cplusplus
}
#endif
