// app_main.c — RD4tvOS X1 Bridge (ESP32-C3)
//
// 1단계 목표: 애플TV 앱 코드 없이 "ESP32 → 애플TV" 경로를 검증한다.
//   보드를 꽂고 기존 Moonlight TV에서 X1 마우스를 켜면 커서가 원을 그려야 한다.
//   그러면 BLE 광고·연결·GATT·0x2908 디스크립터·12비트 좌표 패킹·tvOS 수신이 전부 통과다.
//   움직이지 않으면 어디서 막혔는지 DiagLog가 지목한다.
//
// 1단계는 2026-11-30 실기기에서 통과했다 (Moonlight TV에서 커서가 원을 그렸다).
//
// 2단계: 실제 Microsoft Surface/Modern Mobile Mouse(1679/1679C)를 central로 붙여
//   HOGP 리포트를 받아 이 경로로 중계한다 (hidcent.c + hidparse.c).
//   레이아웃은 Report Map을 읽어서 알아낸다 — 고정 가정을 하지 않는다.
//
// 상태 LED (보드 내장, GPIO8 / active-low). 중계기는 TV 뒤나 공유기 옆에 상시 꽂혀
// 있으므로 기본은 '조용한' 모드다 — 짧게 번쩍이고 오래 쉰다. 계속 깜빡이면 눈에 거슬린다.
//
//   quiet (기본)  평소 꺼져 있고, 상태는 번쩍임 횟수로 읽는다
//       10초마다 1번  = 양쪽 연결, 중계 중 (살아 있음 표시)
//        3초마다 1번  = 애플TV를 기다리는 중
//        3초마다 2번  = 애플TV는 붙었고 마우스를 기다리는 중
//        1초마다 길게 = 애플TV는 붙었는데 구독이 안 됐다 (이상 상태)
//   off           완전 소등
//   verbose       예전 방식(연속 점멸). 설치 중 가까이서 볼 때만 쓴다
//
// 모드는 콘솔 'l' 로 바꾸고 NVS에 남는다 — 재부팅해도 유지된다.
//
// USB 시리얼 단일문자 명령 (재빌드 없이 조절 — 릴리즈 최소화):
//   h 도움말   s 상태·통계   d 로그 덤프   c 로그 비우기
//   p 패턴 전환(off/circle/hsweep/step)
//   m 마우스 페어링 창 열기 (120초)   u 본딩 전체 삭제
//   b 버튼·휠 중계 토글   l LED 모드 전환(quiet/off/verbose)
//   + / -  전체 로그 레벨 올리기 / 내리기
//   g 'ble.gatt'만 TRACE 토글   i 'input'만 TRACE 토글 (리포트 한 줄씩)
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <unistd.h>

#include "diaglog.h"
#include "driver/gpio.h"
#include "hidcent.h"
#include "esp_log.h"
#include "nvs.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "vsrc.h"
#include "x1_profile.h"

#define FW_VERSION  "x1bridge 0.7.0"
#define LED_GPIO    8        // ESP32-C3 SuperMini 내장 LED. 보드가 다르면 여기만 바꾼다.
#define LED_ACTIVE_LOW 1

static void led_set(bool on)
{
#if LED_ACTIVE_LOW
    gpio_set_level(LED_GPIO, on ? 0 : 1);
#else
    gpio_set_level(LED_GPIO, on ? 1 : 0);
#endif
}

static void led_init(void)
{
    gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << LED_GPIO,
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&cfg);
    led_set(false);
}

typedef enum { LED_QUIET = 0, LED_OFF, LED_VERBOSE, LED_MODE_COUNT } led_mode_t;
static led_mode_t s_led_mode = LED_QUIET;

static const char *led_mode_name(led_mode_t m)
{
    switch (m) {
    case LED_QUIET:   return "quiet";
    case LED_OFF:     return "off";
    case LED_VERBOSE: return "verbose";
    default:          return "?";
    }
}

static void led_mode_load(void)
{
    nvs_handle_t h;
    if (nvs_open("x1bridge", NVS_READONLY, &h) != ESP_OK) return;
    uint8_t v = 0;
    if (nvs_get_u8(h, "ledmode", &v) == ESP_OK && v < LED_MODE_COUNT) {
        s_led_mode = (led_mode_t)v;
    }
    nvs_close(h);
}

static void led_mode_save(void)
{
    nvs_handle_t h;
    if (nvs_open("x1bridge", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "ledmode", (uint8_t)s_led_mode);
    nvs_commit(h);
    nvs_close(h);
}

// 50ms 틱 기준. 짧게 켜고 길게 쉬는 패턴을 만든다.
// slot: 주기(틱), flashes: 주기 안에서 번쩍일 횟수. 번쩍임은 1틱(50ms)씩, 4틱 간격.
static bool pulse(uint32_t phase, uint32_t slot, uint32_t flashes)
{
    uint32_t t = phase % slot;
    for (uint32_t i = 0; i < flashes; i++) {
        if (t == i * 4) return true;
    }
    return false;
}

static void led_update(void)
{
    static uint32_t phase;
    x1_status_t st;
    x1_get_status(&st);
    phase++;

    if (s_led_mode == LED_OFF) { led_set(false); return; }

    hc_status_t hc;
    hidcent_get_status(&hc);
    bool tv_ready = st.connected && st.xy_subscribed;
    bool mouse_ready = (hc.state == HC_RUNNING);

    if (s_led_mode == LED_VERBOSE) {
        if (tv_ready && mouse_ready)      led_set(true);
        else if (tv_ready)                led_set((phase / 2) % 2 == 0);
        else if (st.connected)            led_set((phase / 5) % 2 == 0);
        else                              led_set((phase / 10) % 2 == 0);
        return;
    }

    // quiet: 평소 꺼져 있다
    if (tv_ready && mouse_ready) {
        led_set(pulse(phase, 200, 1));          // 10초마다 한 번, 50ms
    } else if (tv_ready) {
        led_set(pulse(phase, 60, 2));           // 3초마다 두 번 — 마우스 대기
    } else if (st.connected) {
        led_set((phase / 10) % 2 == 0);         // 구독 안 됨은 이상 상태라 계속 알린다
    } else {
        led_set(pulse(phase, 60, 1));           // 3초마다 한 번 — 애플TV 대기
    }
}

static void print_help(void)
{
    printf("\n--- " FW_VERSION " ---\n"
           "h  이 도움말\n"
           "s  상태와 통계\n"
           "d  DiagLog 링버퍼 덤프\n"
           "c  링버퍼 비우기\n"
           "p  가상 패턴 전환 (off/circle/hsweep/step)\n"
           "m  마우스 페어링 창 열기 (120초)\n"
           "u  저장된 본딩 전체 삭제\n"
           "b  버튼·휠 중계 토글\n"
           "l  LED 모드 전환 (quiet / off / verbose)\n"
           "+  로그 레벨 올리기   -  내리기\n"
           "g  ble.gatt 만 TRACE 토글\n"
           "i  input 만 TRACE 토글 (리포트 한 줄씩)\n"
           "R  재부팅\n\n");
}

static void print_status(void)
{
    x1_status_t st;
    x1_get_status(&st);
    uint32_t ticks, sent, skipped;
    vsrc_get_counts(&ticks, &sent, &skipped);

    printf("\n--- status ---\n");
    printf("fw            : %s\n", FW_VERSION);
    printf("uptime        : %" PRIu32 " s\n",
           (uint32_t)(esp_timer_get_time() / 1000000));
    printf("free heap     : %" PRIu32 " B\n", (uint32_t)esp_get_free_heap_size());
    printf("trace id      : %s\n", dl_trace_id());
    printf("connected     : %d (conn_count=%" PRIu32 ")\n", (int)st.connected,
           st.conn_count);
    printf("xy subscribed : %d\n", (int)st.xy_subscribed);
    printf("btn subscribed: %d\n", (int)st.btn_subscribed);
    printf("boot mode     : %d  (central이 0x2A4E에 0x00을 썼는가)\n",
           (int)st.boot_mode);
    printf("conn interval : %u (= %u.%02u ms)\n", st.conn_itvl_125us,
           st.conn_itvl_125us * 125 / 100, (st.conn_itvl_125us * 125) % 100);
    printf("mtu           : %u\n", st.mtu);
    printf("notify xy/btn : %" PRIu32 " / %" PRIu32 "\n", st.notify_xy,
           st.notify_btn);
    printf("notify err    : %" PRIu32 "\n", st.notify_err);
    printf("clamped       : %" PRIu32 "\n", st.clamped);
    printf("vsrc          : mode=%s tick=%" PRIu32 " sent=%" PRIu32
           " skipped=%" PRIu32 "\n",
           vsrc_mode_name(vsrc_get_mode()), ticks, sent, skipped);
    hc_status_t hc;
    hidcent_get_status(&hc);
    printf("-- mouse (central) --\n");
    printf("state         : %s  scanning=%d pair_window=%d bonded=%d\n",
           hidcent_state_name(hc.state), (int)hc.scanning, (int)hc.pair_window,
           (int)hc.bonded);
    printf("peer          : %02x:%02x:%02x:%02x:%02x:%02x type=%u enc=%d\n",
           hc.peer_addr[5], hc.peer_addr[4], hc.peer_addr[3], hc.peer_addr[2],
           hc.peer_addr[1], hc.peer_addr[0], hc.peer_addr_type,
           (int)hc.encrypted);
    printf("conn          : count=%" PRIu32 " itvl=%u mtu=%u adv_seen=%" PRIu32
           " enc_fail=%" PRIu32 "\n",
           hc.conn_count, hc.conn_itvl_125us, hc.mtu, hc.disc_seen, hc.enc_fail);
    printf("report map    : len=%u reports=%u skipped=%u  chrs=%u sub=%u\n",
           hc.map_len, hc.map_reports, hc.map_skipped, hc.report_chrs,
           hc.subscribed);
    printf("relay         : rx=%" PRIu32 " unmapped=%" PRIu32 " fwd_xy=%" PRIu32
           " fwd_btn=%" PRIu32 " clamp=%" PRIu32 "\n",
           hc.rx_reports, hc.rx_unmapped, hc.fwd_xy, hc.fwd_btn, hc.clamped);
    printf("last rx       : %" PRIu32 " ms ago   buttons=%d  led=%s\n",
           hc.last_rx_ms_ago, (int)hidcent_buttons(), led_mode_name(s_led_mode));
    printf("log written   : %" PRIu32 " (dropped=%" PRIu32 ")\n", dl_written(),
           dl_dropped());
    printf("log levels    : ");
    for (int i = 0; i < DL_CAT_COUNT; i++) {
        printf("%s=%s ", dl_cat_name((dl_cat_t)i),
               dl_level_name(dl_get_level((dl_cat_t)i)));
    }
    printf("\n--------------\n\n");
}

static void handle_cmd(int ch)
{
    static dl_level_t all_level = DL_LVL_INFO;
    static bool gatt_trace = false;
    static bool input_trace = false;

    switch (ch) {
    case 'h': case '?':
        print_help();
        break;
    case 's':
        print_status();
        break;
    case 'd':
        dl_dump();
        break;
    case 'c':
        dl_ring_clear();
        printf("ring cleared\n");
        break;
    case 'p':
        vsrc_cycle_mode();
        printf("vsrc mode = %s\n", vsrc_mode_name(vsrc_get_mode()));
        break;
    case '+':
        if (all_level < DL_LVL_TRACE) all_level++;
        dl_set_level_all(all_level);
        gatt_trace = (all_level == DL_LVL_TRACE);
        input_trace = gatt_trace;
        DL_I(DL_CAT_CFG, "log.level all -> %s", dl_level_name(all_level));
        break;
    case '-':
        if (all_level > DL_LVL_ERROR) all_level--;
        dl_set_level_all(all_level);
        gatt_trace = false;
        input_trace = false;
        DL_I(DL_CAT_CFG, "log.level all -> %s", dl_level_name(all_level));
        break;
    case 'g':
        gatt_trace = !gatt_trace;
        dl_set_level(DL_CAT_BLE_GATT, gatt_trace ? DL_LVL_TRACE : all_level);
        DL_I(DL_CAT_CFG, "log.level ble.gatt -> %s",
             dl_level_name(dl_get_level(DL_CAT_BLE_GATT)));
        break;
    case 'm':
        hidcent_open_pair_window(120000);
        printf("pair window open 120s — 마우스 바닥 버튼을 5초 길게 누르십시오\n");
        break;
    case 'u':
        hidcent_forget_bonds();
        printf("본딩 삭제. 페어링 창을 열었습니다\n");
        break;
    case 'l':
        s_led_mode = (led_mode_t)((s_led_mode + 1) % LED_MODE_COUNT);
        led_mode_save();
        printf("LED mode = %s\n", led_mode_name(s_led_mode));
        DL_I(DL_CAT_CFG, "led.mode -> %s", led_mode_name(s_led_mode));
        break;
    case 'b':
        hidcent_set_buttons(!hidcent_buttons());
        printf("button/wheel relay = %d\n", (int)hidcent_buttons());
        break;
    case 'i':
        input_trace = !input_trace;
        dl_set_level(DL_CAT_INPUT, input_trace ? DL_LVL_TRACE : all_level);
        DL_I(DL_CAT_CFG, "log.level input -> %s",
             dl_level_name(dl_get_level(DL_CAT_INPUT)));
        break;
    case 'R':
        DL_W(DL_CAT_SYS, "reboot requested from console");
        fflush(stdout);
        vTaskDelay(pdMS_TO_TICKS(100));
        esp_restart();
        break;
    default:
        break;
    }
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }

    // NimBLE 호스트는 notify 한 건마다 INFO 두 줄을 찍는다. 100Hz 리포트에서는 초당
    // 200줄이 되어 우리 진단 로그가 전부 묻힌다. 경고 이상만 남긴다.
    // (릴리즈 최소화 원칙: 로그를 "더 보려고"가 아니라 "볼 수 있게" 하는 수정이다.)
    esp_log_level_set("NimBLE", ESP_LOG_WARN);

    dl_init();
    DL_I(DL_CAT_SYS, "boot %s heap=%" PRIu32 " nvs=%d", FW_VERSION,
         (uint32_t)esp_get_free_heap_size(), (int)err);
    if (err != ESP_OK) {
        DL_E(DL_CAT_SYS, "esp", (int)err, "nvs_flash_init failed");
    }

    led_init();
    led_mode_load();
    DL_I(DL_CAT_CFG, "led.mode = %s", led_mode_name(s_led_mode));
    x1_init();        // 호스트 설정 + GATT 등록 (태스크는 아직 안 뜬다)
    hidcent_init();   // 본딩 저장소 + 동기 훅 — 호스트가 뜨기 전에 꽂는다
    x1_start();       // 여기서 호스트 태스크가 뜬다
    // 가상 패턴은 꺼진 채로 띄운다. 1단계에서 경로가 증명됐으므로 이제는 실제 마우스
    // 리포트와 겹쳐 커서를 떨게 만들 뿐이다. 다시 보려면 콘솔 'p'.
    vsrc_set_mode(VSRC_OFF);
    vsrc_start();
    print_help();

    // 콘솔 입력을 비차단으로 읽는다. USB가 전원 전용 포트에 꽂혀 있어도 그냥 통과한다.
    int flags = fcntl(STDIN_FILENO, F_GETFL, 0);
    fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);
    setvbuf(stdin, NULL, _IONBF, 0);

    uint32_t beat = 0;
    for (;;) {
        int ch = fgetc(stdin);
        while (ch != EOF) {
            handle_cmd(ch);
            ch = fgetc(stdin);
        }

        led_update();
        hidcent_tick();

        // 15초 하트비트. 출력 전용 콘솔(esptool-js)에서도 진행이 보이게 한다.
        if (++beat % 300 == 0) {
            x1_status_t st;
            x1_get_status(&st);
            hc_status_t hc;
            hidcent_get_status(&hc);
            DL_I(DL_CAT_SYS,
                 "heartbeat up=%" PRIu32 "s heap=%" PRIu32
                 " tv=%d/%d mouse=%s rx=%" PRIu32 " fwd=%" PRIu32,
                 (uint32_t)(esp_timer_get_time() / 1000000),
                 (uint32_t)esp_get_free_heap_size(), (int)st.connected,
                 (int)st.xy_subscribed, hidcent_state_name(hc.state),
                 hc.rx_reports, hc.fwd_xy);
        }

        vTaskDelay(pdMS_TO_TICKS(50));
    }
}
