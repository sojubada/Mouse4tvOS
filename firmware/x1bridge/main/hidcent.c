// hidcent.c — BLE central: 실제 마우스를 물어 X1 경로로 중계 (hidcent.h 참조)
#include "hidcent.h"

#include <inttypes.h>
#include <stdint.h>
#include <string.h>

#include "diaglog.h"
#include "esp_timer.h"
#include "hidparse.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/ble_hs.h"
#include "host/ble_hs_adv.h"
#include "host/ble_store.h"
#include "os/os_mbuf.h"
#include "host/ble_uuid.h"
#include "host/util/util.h"
#include "vsrc.h"
#include "x1_profile.h"

#define UUID16_HID       0x1812
#define UUID16_REPORT    0x2A4D
#define UUID16_REPMAP    0x2A4B
#define UUID16_PROTOMODE 0x2A4E
#define UUID16_REPREF    0x2908
#define UUID16_CCCD      0x2902

#define HID_REPORT_TYPE_INPUT 1
#define HID_PROTO_REPORT      0x01

// 1679 는 리포트 특성이 9개였다(다기능 장치). 상한 10 에 걸려 그 뒤의 0x2A4B 가
// 조용히 버려졌다 — 넘치면 반드시 로그를 남긴다.
#define HC_MAX_CHRS 24
#define HC_MAP_MAX  512
#define PAIR_WINDOW_DEFAULT_MS 120000

// 본딩 저장소는 애플TV 쪽 연결과 공용이다. "본딩이 있으면 그게 마우스"라고 볼 수 없다
// (0.3.0 실기기에서 bonds=1 이 애플TV 것이어서 페어링 창이 닫혀 마우스가 못 붙었다).
// 그래서 "우리가 central 로 붙어 RUNNING 까지 간 기기"의 identity 주소를 따로 적어 둔다.
#define NVS_NS       "x1bridge"
#define NVS_KEY_PEER "mousepeer"

typedef struct {
    uint16_t def_handle;
    uint16_t val_handle;
    uint16_t uuid16;
    uint16_t cccd_handle;
    uint16_t ref_handle;
    uint8_t  rep_id;
    uint8_t  rep_type;
    bool     has_ref;
} hc_chr_t;

static hc_state_t s_state;
static uint16_t   s_conn = BLE_HS_CONN_HANDLE_NONE;
static uint8_t    s_own_addr_type;
static bool       s_scanning;
static bool       s_synced;
static bool       s_buttons_on = true;

static ble_addr_t s_peer;
static uint16_t   s_svc_start, s_svc_end;
static hc_chr_t   s_chrs[HC_MAX_CHRS];
static uint8_t    s_chr_n;
static uint8_t    s_idx;              // 현재 순차 단계의 인덱스
static uint16_t   s_dsc_end;          // 현재 디스크립터 탐색의 진짜 끝 핸들

static uint8_t    s_map[HC_MAP_MAX];
static uint16_t   s_map_len;
static hidp_map_t s_parsed;

static uint8_t    s_last_btn;
static uint64_t   s_pair_until_us;
static uint64_t   s_last_rx_us;
static bool       s_vsrc_stopped;

// 암호화에 실패하는 기기에 쉬지 않고 재시도하면 8초에 80번이 된다(0.5.0 실기기).
// 같은 주소가 연달아 실패하면 물러서는 간격을 2배씩 늘린다.
#define BACKOFF_MIN_MS 2000
#define BACKOFF_MAX_MS 60000
static uint8_t   s_bad_addr[6];
static uint32_t  s_bad_ms;
static uint64_t  s_bad_until_us;

static hc_status_t s_st;
static ble_addr_t  s_mouse_peer;      // NVS 에 적힌 마우스 identity 주소
static bool        s_have_mouse_peer;

static int  gap_event(struct ble_gap_event *ev, void *arg);
static void scan_start(void);
static void step_dsc(void);
static void step_ref(void);
static void step_proto(void);
static void step_subscribe(void);
static void read_map(void);
static void dump_chrs(void);
static int  cb_disc_chr(uint16_t conn, const struct ble_gatt_error *err,
                        const struct ble_gatt_chr *chr, void *arg);

// NimBLE 의 NVS 본딩 저장소. ESP-IDF 예제와 같은 방식으로 외부 선언한다.
void ble_store_config_init(void);

static bool mouse_peer_load(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
    uint8_t buf[7];
    size_t len = sizeof(buf);
    esp_err_t e = nvs_get_blob(h, NVS_KEY_PEER, buf, &len);
    nvs_close(h);
    if (e != ESP_OK || len != sizeof(buf)) return false;
    s_mouse_peer.type = buf[0];
    memcpy(s_mouse_peer.val, buf + 1, 6);
    s_have_mouse_peer = true;
    return true;
}

static void mouse_peer_save(const ble_addr_t *a)
{
    if (s_have_mouse_peer && memcmp(s_mouse_peer.val, a->val, 6) == 0) return;
    uint8_t buf[7];
    buf[0] = a->type;
    memcpy(buf + 1, a->val, 6);
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        DL_E(DL_CAT_INPUT, "nvs", -1, "mouse peer 저장 실패 (open)");
        return;
    }
    esp_err_t e = nvs_set_blob(h, NVS_KEY_PEER, buf, sizeof(buf));
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    if (e != ESP_OK) {
        DL_E(DL_CAT_INPUT, "nvs", (int)e, "mouse peer 저장 실패 (write)");
        return;
    }
    s_mouse_peer = *a;
    s_have_mouse_peer = true;
    DL_I(DL_CAT_INPUT, "mouse peer 기록 %02x:%02x:%02x:%02x:%02x:%02x type=%u",
         a->val[5], a->val[4], a->val[3], a->val[2], a->val[1], a->val[0], a->type);
}

static void mouse_peer_clear(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_key(h, NVS_KEY_PEER);
        nvs_commit(h);
        nvs_close(h);
    }
    s_have_mouse_peer = false;
    memset(&s_mouse_peer, 0, sizeof(s_mouse_peer));
}

static const char *k_state_names[HC_STATE_COUNT] = {
    "idle", "scan", "connecting", "encrypting", "disc.svc", "disc.chr",
    "disc.dsc", "read.ref", "read.map", "set.proto", "subscribe", "running"
};

const char *hidcent_state_name(hc_state_t s)
{
    return (s < HC_STATE_COUNT) ? k_state_names[s] : "?";
}

static void set_state(hc_state_t s)
{
    if (s_state == s) return;
    DL_I(DL_CAT_INPUT, "state %s -> %s", hidcent_state_name(s_state),
         hidcent_state_name(s));
    s_state = s;
    s_st.state = s;
}

static uint8_t bond_count(void)
{
    ble_addr_t peers[8];
    int n = 0;
    if (ble_store_util_bonded_peers(peers, &n, 8) != 0) return 0;
    return (uint8_t)n;
}

// ---------------------------------------------------------------- 스캔

static bool addr_blocked(const uint8_t *val)
{
    if (!s_bad_until_us) return false;
    if ((uint64_t)esp_timer_get_time() > s_bad_until_us) {
        s_bad_until_us = 0;
        return false;
    }
    return memcmp(s_bad_addr, val, 6) == 0;
}

static void addr_fail(const uint8_t *val)
{
    if (memcmp(s_bad_addr, val, 6) == 0 && s_bad_ms) {
        s_bad_ms = (s_bad_ms * 2 > BACKOFF_MAX_MS) ? BACKOFF_MAX_MS : s_bad_ms * 2;
    } else {
        memcpy(s_bad_addr, val, 6);
        s_bad_ms = BACKOFF_MIN_MS;
    }
    s_bad_until_us = (uint64_t)esp_timer_get_time() + (uint64_t)s_bad_ms * 1000;
    DL_W(DL_CAT_INPUT, "backoff %02x:%02x:%02x:%02x:%02x:%02x %" PRIu32 "ms",
         val[5], val[4], val[3], val[2], val[1], val[0], s_bad_ms);
}

static void addr_ok(const uint8_t *val)
{
    if (memcmp(s_bad_addr, val, 6) == 0) {
        s_bad_until_us = 0;
        s_bad_ms = 0;
    }
}

static void reset_session(void)
{
    s_conn = BLE_HS_CONN_HANDLE_NONE;
    s_chr_n = 0;
    s_idx = 0;
    s_map_len = 0;
    s_last_btn = 0;
    memset(s_chrs, 0, sizeof(s_chrs));
    memset(&s_parsed, 0, sizeof(s_parsed));
    s_svc_start = s_svc_end = 0;
    s_st.encrypted = false;
    s_st.report_chrs = 0;
    s_st.subscribed = 0;
    s_st.map_reports = 0;
    s_st.map_len = 0;
    s_st.mtu = 0;
    s_st.conn_itvl_125us = 0;
}

static void scan_start(void)
{
    if (s_scanning) return;
    struct ble_gap_disc_params p = { 0 };
    p.itvl = 96;           // 60ms — 적당히 촘촘하게, 광고와 시분할할 여지를 남긴다
    p.window = 48;         // 30ms
    p.filter_duplicates = 1;
    p.passive = 0;         // 이름을 보려면 scan response 가 필요하다

    int rc = ble_gap_disc(s_own_addr_type, BLE_HS_FOREVER, &p, gap_event, NULL);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        DL_E(DL_CAT_INPUT, "nimble", rc, "gap_disc failed");
        return;
    }
    s_scanning = true;
    s_st.scanning = true;
    set_state(HC_SCAN);
    DL_I(DL_CAT_INPUT, "scan start bonds=%u pair_window=%d", bond_count(),
         (int)s_st.pair_window);
}

static void scan_stop(void)
{
    if (!s_scanning) return;
    ble_gap_disc_cancel();
    s_scanning = false;
    s_st.scanning = false;
}

static bool adv_is_candidate(const struct ble_gap_disc_desc *d, bool *bonded_out)
{
    struct ble_hs_adv_fields f;
    if (ble_hs_adv_parse_fields(&f, d->data, d->length_data) != 0) return false;

    bool has_hid = false;
    for (int i = 0; i < f.num_uuids16; i++) {
        if (ble_uuid_u16(&f.uuids16[i].u) == UUID16_HID) { has_hid = true; break; }
    }
    // 기록된 마우스는 UUID 가 광고에 없어도 받아들인다(재광고 때 축약하는 기기가 있다).
    bool known = s_have_mouse_peer &&
                 memcmp(s_mouse_peer.val, d->addr.val, 6) == 0;
    *bonded_out = known;
    if (!has_hid && !known) return false;

    if (HC_NAME_FILTER[0] != '\0' && f.name_len > 0) {
        char nm[32] = { 0 };
        size_t n = f.name_len < sizeof(nm) - 1 ? f.name_len : sizeof(nm) - 1;
        memcpy(nm, f.name, n);
        if (!strstr(nm, HC_NAME_FILTER)) return false;
    }
    return known || s_st.pair_window;
}

static void try_connect(const ble_addr_t *addr)
{
    scan_stop();
    s_peer = *addr;
    memcpy(s_st.peer_addr, addr->val, 6);
    s_st.peer_addr_type = addr->type;

    struct ble_gap_conn_params cp = { 0 };
    cp.scan_itvl = 96;
    cp.scan_window = 48;
    cp.itvl_min = 8;        // 10ms — 마우스 쪽은 가능한 촘촘하게
    cp.itvl_max = 16;       // 20ms
    cp.latency = 0;
    cp.supervision_timeout = 200;   // 2s
    cp.min_ce_len = 0;
    cp.max_ce_len = 0;

    set_state(HC_CONNECTING);
    int rc = ble_gap_connect(s_own_addr_type, &s_peer, 10000, &cp, gap_event, NULL);
    if (rc != 0) {
        DL_E(DL_CAT_INPUT, "nimble", rc, "gap_connect failed addr=%02x:%02x:%02x",
             addr->val[5], addr->val[4], addr->val[3]);
        scan_start();
    }
}

// ---------------------------------------------------------------- 리포트 수신

static int clamp12(int v, uint32_t *clamped)
{
    if (v > X1_DELTA_MAX) { (*clamped)++; return X1_DELTA_MAX; }
    if (v < X1_DELTA_MIN) { (*clamped)++; return X1_DELTA_MIN; }
    return v;
}

static void on_report(const hc_chr_t *c, const uint8_t *buf, uint16_t len)
{
    s_st.rx_reports++;
    s_last_rx_us = (uint64_t)esp_timer_get_time();

    uint8_t id = s_parsed.uses_ids ? c->rep_id : 0;
    const hidp_report_t *r = hidp_find(&s_parsed, id);
    if (!r || !r->usable) {
        s_st.rx_unmapped++;
        DL_T(DL_CAT_INPUT, "rx unmapped id=%u len=%u", id, len);
        return;
    }

    int dx = (int)hidp_extract(&r->x, buf, len);
    int dy = (int)hidp_extract(&r->y, buf, len);
    int wh = (r->wheel.off >= 0) ? (int)hidp_extract(&r->wheel, buf, len) : 0;
    uint8_t btn = (r->btn.off >= 0)
                      ? (uint8_t)(hidp_extract(&r->btn, buf, len) & 0x07)
                      : 0;

    // 첫 실제 입력이 들어오면 가상 패턴을 끈다. 둘이 겹쳐 커서가 떠는 것을 막는다.
    if (!s_vsrc_stopped && (dx || dy || btn)) {
        s_vsrc_stopped = true;
        if (vsrc_get_mode() != VSRC_OFF) {
            vsrc_set_mode(VSRC_OFF);
            DL_I(DL_CAT_INPUT, "real mouse active -> vsrc off");
        }
    }

    if (dx || dy) {
        dx = clamp12(dx, &s_st.clamped);
        dy = clamp12(dy, &s_st.clamped);
        if (x1_send_xy(dx, dy) == 0) s_st.fwd_xy++;
        DL_T(DL_CAT_INPUT, "xy dx=%d dy=%d", dx, dy);
    }
    if (s_buttons_on && (btn != s_last_btn || wh != 0)) {
        if (x1_send_btn_wheel(btn, wh) == 0) s_st.fwd_btn++;
        DL_T(DL_CAT_INPUT, "btn=0x%02x wheel=%d", btn, wh);
        s_last_btn = btn;
    }
}

// ---------------------------------------------------------------- GATT 단계

static hc_chr_t *chr_by_val(uint16_t val_handle)
{
    for (uint8_t i = 0; i < s_chr_n; i++) {
        if (s_chrs[i].val_handle == val_handle) return &s_chrs[i];
    }
    return NULL;
}

static int cb_disc_svc(uint16_t conn, const struct ble_gatt_error *err,
                       const struct ble_gatt_svc *svc, void *arg)
{
    (void)conn; (void)arg;
    if (err->status == 0 && svc) {
        if (s_svc_start == 0) {
            s_svc_start = svc->start_handle;
            s_svc_end   = svc->end_handle;
        } else {
            DL_W(DL_CAT_INPUT, "0x1812 서비스가 둘 이상 — 첫 번째(%u..%u)를 쓴다",
                 s_svc_start, s_svc_end);
        }
        return 0;
    }
    if (err->status != BLE_HS_EDONE) {
        DL_E(DL_CAT_INPUT, "gatt", err->status, "disc hid svc failed");
        ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
        return 0;
    }
    if (s_svc_start == 0) {
        DL_E(DL_CAT_INPUT, "hid", -1, "no 0x1812 service on peer");
        ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
        return 0;
    }
    DL_I(DL_CAT_INPUT, "hid svc handles=%u..%u", s_svc_start, s_svc_end);
    set_state(HC_DISC_CHR);
    int rc = ble_gattc_disc_all_chrs(s_conn, s_svc_start, s_svc_end,
                                     cb_disc_chr, NULL);
    if (rc != 0) {
        DL_E(DL_CAT_INPUT, "gatt", rc, "disc_all_chrs dispatch failed");
        ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
    }
    return 0;
}

static int cb_disc_chr(uint16_t conn, const struct ble_gatt_error *err,
                       const struct ble_gatt_chr *chr, void *arg)
{
    (void)conn; (void)arg;
    if (err->status == 0 && chr) {
        if (chr->uuid.u.type == BLE_UUID_TYPE_16) {
            uint16_t u = ble_uuid_u16(&chr->uuid.u);
            if (u == UUID16_REPORT || u == UUID16_REPMAP || u == UUID16_PROTOMODE) {
                if (s_chr_n >= HC_MAX_CHRS) {
                    DL_E(DL_CAT_INPUT, "hid", -4,
                         "특성 상한 %u 초과 — uuid=0x%04X 를 버렸다 (상한을 올려야 한다)",
                         (unsigned)HC_MAX_CHRS, u);
                    return 0;
                }
                hc_chr_t *c = &s_chrs[s_chr_n++];
                memset(c, 0, sizeof(*c));
                c->def_handle = chr->def_handle;
                c->val_handle = chr->val_handle;
                c->uuid16 = u;
                if (u == UUID16_REPORT) s_st.report_chrs++;
            }
        }
        return 0;
    }
    if (err->status != BLE_HS_EDONE) {
        DL_E(DL_CAT_INPUT, "gatt", err->status, "disc chrs failed");
        ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
        return 0;
    }
    bool has_map = false, has_proto = false;
    for (uint8_t i = 0; i < s_chr_n; i++) {
        if (s_chrs[i].uuid16 == UUID16_REPMAP) has_map = true;
        if (s_chrs[i].uuid16 == UUID16_PROTOMODE) has_proto = true;
    }
    DL_I(DL_CAT_INPUT, "chrs found=%u report=%u map=%d proto=%d (cap=%u)",
         s_chr_n, s_st.report_chrs, (int)has_map, (int)has_proto,
         (unsigned)HC_MAX_CHRS);
    s_idx = 0;
    set_state(HC_DISC_DSC);
    step_dsc();
    return 0;
}

static int cb_disc_dsc(uint16_t conn, const struct ble_gatt_error *err,
                       uint16_t chr_val_handle,
                       const struct ble_gatt_dsc *dsc, void *arg)
{
    (void)conn; (void)chr_val_handle;
    unsigned ix = (unsigned)(uintptr_t)arg;
    hc_chr_t *c = (ix < s_chr_n) ? &s_chrs[ix] : NULL;
    if (err->status == 0 && dsc && c) {
        uint16_t u = (dsc->uuid.u.type == BLE_UUID_TYPE_16)
                         ? ble_uuid_u16(&dsc->uuid.u)
                         : 0;
        DL_T(DL_CAT_INPUT, "dsc idx=%u handle=%u uuid=0x%04X", ix, dsc->handle,
             u);
        if (dsc->handle > s_dsc_end) return 0;   // 넓혀 부른 한 칸은 버린다
        if (u == UUID16_REPREF) { c->ref_handle = dsc->handle; c->has_ref = true; }
        else if (u == UUID16_CCCD) { c->cccd_handle = dsc->handle; }
        return 0;
    }
    if (err->status != BLE_HS_EDONE) {
        DL_W(DL_CAT_INPUT, "disc dsc rc=%d idx=%u (계속)", err->status, ix);
    }
    s_idx++;
    step_dsc();
    return 0;
}

// 0x2A4D 특성마다 디스크립터 범위를 계산해 순차로 훑는다.
static void step_dsc(void)
{
    while (s_idx < s_chr_n && s_chrs[s_idx].uuid16 != UUID16_REPORT) s_idx++;
    if (s_idx >= s_chr_n) {
        s_idx = 0;
        set_state(HC_READ_REF);
        step_ref();
        return;
    }
    // NimBLE 의 disc_all_dscs 는 start_handle 을 '특성 값 핸들' 로 받아 그 다음부터
    // 훑는다. val+1 을 넘기면 첫 디스크립터를 통째로 건너뛴다 — 0.5.0 실기기에서
    // CCCD(val+1)가 매번 누락되고 Report Reference(val+2)만 잡혔다.
    uint16_t start = s_chrs[s_idx].val_handle;
    uint16_t end = s_svc_end;
    for (uint8_t j = 0; j < s_chr_n; j++) {
        if (s_chrs[j].def_handle > s_chrs[s_idx].val_handle &&
            s_chrs[j].def_handle - 1 < end) {
            end = (uint16_t)(s_chrs[j].def_handle - 1);
        }
    }
    // start == end 는 디스크립터가 하나도 없다는 뜻이다(값 핸들 바로 뒤가 다음 특성).
    if (end <= start) {
        DL_T(DL_CAT_INPUT, "dsc 없음 idx=%u val=%u", s_idx, start);
        s_idx++;
        step_dsc();
        return;
    }

    s_dsc_end = end;
    int rc = ble_gattc_disc_all_dscs(s_conn, start, end, cb_disc_dsc,
                                     (void *)(uintptr_t)s_idx);
    if (rc != 0) {
        DL_E(DL_CAT_INPUT, "gatt", rc,
             "disc_all_dscs failed idx=%u val=%u range=%u..%u", s_idx,
             s_chrs[s_idx].val_handle, start, end);
        s_idx++;
        step_dsc();
    }
}

static int cb_read_ref(uint16_t conn, const struct ble_gatt_error *err,
                       struct ble_gatt_attr *attr, void *arg)
{
    (void)conn; (void)arg;
    if (err->status == 0 && attr && attr->om && OS_MBUF_PKTLEN(attr->om) >= 2) {
        uint8_t v[2] = { 0 };
        os_mbuf_copydata(attr->om, 0, 2, v);
        for (uint8_t i = 0; i < s_chr_n; i++) {
            if (s_chrs[i].ref_handle == attr->handle) {
                s_chrs[i].rep_id = v[0];
                s_chrs[i].rep_type = v[1];
                DL_I(DL_CAT_INPUT, "report-ref handle=%u id=%u type=%u",
                     attr->handle, v[0], v[1]);
                break;
            }
        }
    } else if (err->status != 0) {
        DL_W(DL_CAT_INPUT, "read report-ref rc=%d (계속)", err->status);
    }
    s_idx++;
    step_ref();
    return 0;
}

static void step_ref(void)
{
    while (s_idx < s_chr_n &&
           !(s_chrs[s_idx].uuid16 == UUID16_REPORT && s_chrs[s_idx].has_ref)) {
        s_idx++;
    }
    if (s_idx >= s_chr_n) {
        set_state(HC_READ_MAP);
        read_map();
        return;
    }
    int rc = ble_gattc_read(s_conn, s_chrs[s_idx].ref_handle, cb_read_ref, NULL);
    if (rc != 0) {
        DL_E(DL_CAT_INPUT, "gatt", rc, "read report-ref failed");
        s_idx++;
        step_ref();
    }
}

static int cb_read_map(uint16_t conn, const struct ble_gatt_error *err,
                       struct ble_gatt_attr *attr, void *arg)
{
    (void)conn; (void)arg;
    if (err->status == 0 && attr && attr->om) {
        uint16_t n = OS_MBUF_PKTLEN(attr->om);
        uint16_t off = attr->offset;
        if (off + n <= HC_MAP_MAX) {
            os_mbuf_copydata(attr->om, 0, n, s_map + off);
            if (off + n > s_map_len) s_map_len = (uint16_t)(off + n);
        } else {
            DL_W(DL_CAT_INPUT, "report map 잘림 off=%u n=%u cap=%u", off, n,
                 (unsigned)HC_MAP_MAX);
        }
        return 0;
    }
    if (err->status != BLE_HS_EDONE && err->status != 0) {
        DL_E(DL_CAT_INPUT, "gatt", err->status, "read report map failed len=%u",
             s_map_len);
        if (s_map_len == 0) {
            ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
            return 0;
        }
    }

    bool ok = hidp_parse(s_map, s_map_len, &s_parsed);
    s_st.map_len = s_map_len;
    s_st.map_reports = s_parsed.count;
    s_st.map_skipped = s_parsed.skipped_items;
    DL_I(DL_CAT_INPUT,
         "report map len=%u parsed=%d reports=%u ids=%d skipped=%u",
         s_map_len, (int)ok, s_parsed.count, (int)s_parsed.uses_ids,
         s_parsed.skipped_items);
    for (uint8_t i = 0; i < s_parsed.count; i++) {
        const hidp_report_t *r = &s_parsed.reports[i];
        DL_I(DL_CAT_INPUT,
             "map id=%u bits=%u usable=%d btn=%d/%u x=%d/%u y=%d/%u wh=%d/%u",
             r->report_id, r->total_bits, (int)r->usable, r->btn.off, r->btn.bits,
             r->x.off, r->x.bits, r->y.off, r->y.bits, r->wheel.off,
             r->wheel.bits);
    }
    if (!ok) {
        DL_E(DL_CAT_INPUT, "hid", -2, "report map 파싱 실패 — 중계 불가");
    }

    set_state(HC_SET_PROTO);
    step_proto();
    return 0;
}

static void read_map(void)
{
    for (uint8_t i = 0; i < s_chr_n; i++) {
        if (s_chrs[i].uuid16 == UUID16_REPMAP) {
            // MTU 23 에서도 서술자 전체를 받아야 하므로 long read 를 쓴다.
            int rc = ble_gattc_read_long(s_conn, s_chrs[i].val_handle, 0,
                                         cb_read_map, NULL);
            if (rc == 0) return;
            DL_E(DL_CAT_INPUT, "gatt", rc, "read_long report map failed");
            break;
        }
    }
    DL_E(DL_CAT_INPUT, "hid", -3, "0x2A4B 특성이 없다");
    ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
}

static int cb_write_proto(uint16_t conn, const struct ble_gatt_error *err,
                          struct ble_gatt_attr *attr, void *arg)
{
    (void)conn; (void)attr; (void)arg;
    if (err->status != 0) {
        DL_W(DL_CAT_INPUT, "protocol mode write rc=%d (무시하고 계속)",
             err->status);
    } else {
        DL_I(DL_CAT_INPUT, "protocol mode = report(0x01)");
    }
    s_idx = 0;
    set_state(HC_SUBSCRIBE);
    dump_chrs();
    step_subscribe();
    return 0;
}

static void step_proto(void)
{
    for (uint8_t i = 0; i < s_chr_n; i++) {
        if (s_chrs[i].uuid16 == UUID16_PROTOMODE) {
            uint8_t v = HID_PROTO_REPORT;
            int rc = ble_gattc_write_flat(s_conn, s_chrs[i].val_handle, &v, 1,
                                          cb_write_proto, NULL);
            if (rc == 0) return;
            DL_W(DL_CAT_INPUT, "protocol mode write 실패 rc=%d", rc);
            break;
        }
    }
    // 0x2A4E 가 없는 기기도 있다. Report Protocol 이 기본값이라 그대로 진행한다.
    s_idx = 0;
    set_state(HC_SUBSCRIBE);
    dump_chrs();
    step_subscribe();
}

static int cb_write_cccd(uint16_t conn, const struct ble_gatt_error *err,
                         struct ble_gatt_attr *attr, void *arg)
{
    (void)conn; (void)attr; (void)arg;
    if (err->status == 0) {
        s_st.subscribed++;
    } else {
        DL_E(DL_CAT_INPUT, "gatt", err->status, "cccd write failed idx=%u",
             s_idx);
    }
    s_idx++;
    step_subscribe();
    return 0;
}

static void dump_chrs(void)
{
    for (uint8_t i = 0; i < s_chr_n; i++) {
        const hc_chr_t *c = &s_chrs[i];
        DL_I(DL_CAT_INPUT,
             "chr[%u] uuid=0x%04X def=%u val=%u ref=%u cccd=%u id=%u type=%u",
             i, c->uuid16, c->def_handle, c->val_handle, c->ref_handle,
             c->cccd_handle, c->rep_id, c->rep_type);
        if (c->uuid16 == UUID16_REPORT && c->has_ref &&
            c->rep_type == HID_REPORT_TYPE_INPUT && c->cccd_handle == 0) {
            DL_E(DL_CAT_INPUT, "hid", -5,
                 "입력 리포트 id=%u 에 CCCD 가 없다 — 구독 불가 (val=%u)",
                 c->rep_id, c->val_handle);
        }
    }
}

static void step_subscribe(void)
{
    while (s_idx < s_chr_n) {
        hc_chr_t *c = &s_chrs[s_idx];
        bool want = c->uuid16 == UUID16_REPORT && c->cccd_handle != 0 &&
                    (!c->has_ref || c->rep_type == HID_REPORT_TYPE_INPUT);
        if (want) break;
        s_idx++;
    }
    if (s_idx >= s_chr_n) {
        set_state(HC_RUNNING);
        DL_I(DL_CAT_INPUT, "running subscribed=%u/%u map_reports=%u",
             s_st.subscribed, s_st.report_chrs, s_st.map_reports);
        if (s_st.subscribed == 0) {
            DL_E(DL_CAT_INPUT, "hid", -6,
                 "구독 0건 — 리포트가 오지 않는다. 위 chr[] 덤프에서 cccd=0 을 보라");
        }
        // 여기까지 왔으면 이 기기는 확실히 HOGP 마우스다. 그때만 기록한다.
        {
            struct ble_gap_conn_desc d;
            if (ble_gap_conn_find(s_conn, &d) == 0) {
                mouse_peer_save(&d.peer_id_addr);
                s_st.bonded = true;
            }
        }
        return;
    }
    uint8_t v[2] = { 0x01, 0x00 };
    int rc = ble_gattc_write_flat(s_conn, s_chrs[s_idx].cccd_handle, v, 2,
                                  cb_write_cccd, NULL);
    if (rc != 0) {
        DL_E(DL_CAT_INPUT, "gatt", rc, "cccd write dispatch failed");
        s_idx++;
        step_subscribe();
    }
}

// ---------------------------------------------------------------- GAP 이벤트

static int gap_event(struct ble_gap_event *ev, void *arg)
{
    (void)arg;
    switch (ev->type) {

    case BLE_GAP_EVENT_DISC: {
        s_st.disc_seen++;
        bool bonded = false;
        if (addr_blocked(ev->disc.addr.val)) return 0;
        if (!adv_is_candidate(&ev->disc, &bonded)) return 0;
        DL_I(DL_CAT_INPUT,
             "candidate addr=%02x:%02x:%02x:%02x:%02x:%02x type=%u rssi=%d bonded=%d",
             ev->disc.addr.val[5], ev->disc.addr.val[4], ev->disc.addr.val[3],
             ev->disc.addr.val[2], ev->disc.addr.val[1], ev->disc.addr.val[0],
             ev->disc.addr.type, ev->disc.rssi, (int)bonded);
        try_connect(&ev->disc.addr);
        return 0;
    }

    case BLE_GAP_EVENT_CONNECT:
        if (ev->connect.status != 0) {
            DL_E(DL_CAT_INPUT, "nimble", ev->connect.status, "mouse connect failed");
            addr_fail(s_peer.val);
            reset_session();
            scan_start();
            return 0;
        }
        s_conn = ev->connect.conn_handle;
        s_st.conn_count++;
        dl_new_trace_id();
        DL_I(DL_CAT_INPUT, "mouse connected handle=%u", s_conn);
        ble_gattc_exchange_mtu(s_conn, NULL, NULL);
        set_state(HC_ENCRYPTING);
        {
            // HOGP 는 암호화 없이 리포트 알림을 주지 않는다. 본딩 기록이 있으면
            // 재암호화(LTK 재사용), 없으면 LE SC Just Works 로 새 본딩이 된다.
            int rc = ble_gap_security_initiate(s_conn);
            if (rc != 0 && rc != BLE_HS_EALREADY) {
                DL_E(DL_CAT_INPUT, "nimble", rc, "security_initiate failed");
                ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
            }
        }
        return 0;

    case BLE_GAP_EVENT_ENC_CHANGE:
        if (ev->enc_change.status != 0) {
            s_st.enc_fail++;
            DL_E(DL_CAT_INPUT, "nimble", ev->enc_change.status,
                 "encryption failed — 본딩 기록이 낡았을 수 있다");
            addr_fail(s_peer.val);
            // 낡은 LTK 로는 영원히 실패한다. 그 피어의 본딩만 지우고 다시 받는다.
            // RPA 가 아니라 identity 주소로 지워야 한다.
            {
                struct ble_gap_conn_desc d;
                if (ble_gap_conn_find(ev->enc_change.conn_handle, &d) == 0) {
                    ble_store_util_delete_peer(&d.peer_id_addr);
                } else {
                    ble_store_util_delete_peer(&s_peer);
                }
            }
            ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
            return 0;
        }
        s_st.encrypted = true;
        addr_ok(s_peer.val);
        DL_I(DL_CAT_INPUT, "encrypted bonds=%u", bond_count());
        // 여기서 창을 닫지 않는다. 암호화만으로는 이 기기가 마우스인지 알 수 없다.
        // RUNNING(0x1812 + 리포트 구독)까지 가야 마우스로 확정하고 그때 기록한다.
        set_state(HC_DISC_SVC);
        {
            ble_uuid16_t hid = BLE_UUID16_INIT(UUID16_HID);
            int rc = ble_gattc_disc_svc_by_uuid(s_conn, &hid.u, cb_disc_svc, NULL);
            if (rc != 0) {
                DL_E(DL_CAT_INPUT, "gatt", rc, "disc_svc_by_uuid dispatch failed");
                ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
            }
        }
        return 0;

    case BLE_GAP_EVENT_CONN_UPDATE:
    case BLE_GAP_EVENT_CONN_UPDATE_REQ: {
        struct ble_gap_conn_desc d;
        if (ble_gap_conn_find(s_conn, &d) == 0) {
            s_st.conn_itvl_125us = d.conn_itvl;
            DL_I(DL_CAT_INPUT, "conn params itvl=%u latency=%u timeout=%u",
                 d.conn_itvl, d.conn_latency, d.supervision_timeout);
        }
        return 0;
    }

    case BLE_GAP_EVENT_MTU:
        s_st.mtu = ev->mtu.value;
        DL_I(DL_CAT_INPUT, "mtu=%u", ev->mtu.value);
        return 0;

    case BLE_GAP_EVENT_NOTIFY_RX: {
        hc_chr_t *c = chr_by_val(ev->notify_rx.attr_handle);
        if (!c || !ev->notify_rx.om) return 0;
        uint8_t buf[32];
        uint16_t n = OS_MBUF_PKTLEN(ev->notify_rx.om);
        if (n > sizeof(buf)) n = sizeof(buf);
        os_mbuf_copydata(ev->notify_rx.om, 0, n, buf);
        on_report(c, buf, n);
        return 0;
    }

    case BLE_GAP_EVENT_DISCONNECT:
        DL_W(DL_CAT_INPUT, "mouse disconnected reason=%d rx=%" PRIu32
             " fwd_xy=%" PRIu32, ev->disconnect.reason, s_st.rx_reports,
             s_st.fwd_xy);
        reset_session();
        scan_start();
        return 0;

    case BLE_GAP_EVENT_REPEAT_PAIRING:
        // 같은 기기가 새 키로 다시 페어링을 요구한다. 낡은 본딩을 지우고 받아 준다.
        DL_W(DL_CAT_INPUT, "repeat pairing — 낡은 본딩 삭제");
        {
            struct ble_gap_conn_desc d;
            if (ble_gap_conn_find(ev->repeat_pairing.conn_handle, &d) == 0) {
                ble_store_util_delete_peer(&d.peer_id_addr);
            }
        }
        return BLE_GAP_REPEAT_PAIRING_RETRY;

    default:
        return 0;
    }
}

// ---------------------------------------------------------------- 공개 API

static void on_host_sync(uint8_t own_addr_type)
{
    s_own_addr_type = own_addr_type;
    s_synced = true;
    mouse_peer_load();

    // 저장된 본딩을 전부 찍는다. 어느 것이 애플TV 고 어느 것이 마우스인지 눈으로 가른다.
    {
        ble_addr_t peers[8];
        int n = 0;
        if (ble_store_util_bonded_peers(peers, &n, 8) == 0) {
            DL_I(DL_CAT_INPUT, "bonded peers=%d", n);
            for (int i = 0; i < n; i++) {
                bool mine = s_have_mouse_peer &&
                            memcmp(s_mouse_peer.val, peers[i].val, 6) == 0;
                DL_I(DL_CAT_INPUT,
                     "  bond[%d] %02x:%02x:%02x:%02x:%02x:%02x type=%u mouse=%d",
                     i, peers[i].val[5], peers[i].val[4], peers[i].val[3],
                     peers[i].val[2], peers[i].val[1], peers[i].val[0],
                     peers[i].type, (int)mine);
            }
        }
    }

    s_st.bonded = s_have_mouse_peer;
    if (!s_have_mouse_peer) {
        // 마우스 기록이 없으면 창을 계속 열어 둔다. 본딩 저장소에 애플TV 항목이 있어도
        // 상관하지 않는다 — 그것 때문에 창을 닫으면 마우스가 영영 못 붙는다.
        s_st.pair_window = true;
        s_pair_until_us = 0;
        DL_W(DL_CAT_INPUT,
             "마우스 기록 없음 — 페어링 창을 계속 열어 둔다. 바닥 버튼 5초 길게 누름");
    } else {
        s_st.pair_window = false;
        DL_I(DL_CAT_INPUT,
             "마우스 기록 있음 %02x:%02x:%02x:%02x:%02x:%02x — 그 기기만 받는다",
             s_mouse_peer.val[5], s_mouse_peer.val[4], s_mouse_peer.val[3],
             s_mouse_peer.val[2], s_mouse_peer.val[1], s_mouse_peer.val[0]);
    }
    scan_start();
}

void hidcent_init(void)
{
    memset(&s_st, 0, sizeof(s_st));
    s_state = HC_IDLE;
    s_st.state = HC_IDLE;
    reset_session();
    ble_store_config_init();
    x1_set_sync_hook(on_host_sync);
    DL_I(DL_CAT_INPUT, "hid central ready (buttons=%d)", (int)s_buttons_on);
}

void hidcent_get_status(hc_status_t *out)
{
    if (!out) return;
    *out = s_st;
    out->state = s_state;
    out->scanning = s_scanning;
    out->last_rx_ms_ago =
        s_last_rx_us ? (uint32_t)(((uint64_t)esp_timer_get_time() - s_last_rx_us) / 1000)
                     : 0;
}

void hidcent_open_pair_window(uint32_t ms)
{
    if (ms == 0) {
        s_st.pair_window = false;
        s_pair_until_us = 0;
        DL_I(DL_CAT_CFG, "pair window closed");
        return;
    }
    s_st.pair_window = true;
    s_pair_until_us = (uint64_t)esp_timer_get_time() + (uint64_t)ms * 1000;
    DL_I(DL_CAT_CFG, "pair window open %" PRIu32 " ms", ms);
    if (s_state <= HC_SCAN) scan_start();
}

void hidcent_forget_bonds(void)
{
    int rc = ble_store_clear();
    mouse_peer_clear();
    DL_W(DL_CAT_CFG, "bonds + mouse peer cleared rc=%d", rc);
    s_st.bonded = false;
    hidcent_open_pair_window(PAIR_WINDOW_DEFAULT_MS);
    if (s_conn != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
    }
}

void hidcent_set_buttons(bool on)
{
    s_buttons_on = on;
    DL_I(DL_CAT_CFG, "button/wheel forwarding -> %d", (int)on);
}

bool hidcent_buttons(void) { return s_buttons_on; }

void hidcent_tick(void)
{
    if (s_pair_until_us && (uint64_t)esp_timer_get_time() > s_pair_until_us) {
        s_pair_until_us = 0;
        s_st.pair_window = false;
        DL_I(DL_CAT_CFG, "pair window expired");
    }
    // 어떤 이유로든 스캔이 멈춘 채 미연결 상태면 되살린다.
    if (s_synced && s_conn == BLE_HS_CONN_HANDLE_NONE && !s_scanning &&
        s_state != HC_CONNECTING) {
        scan_start();
    }
}
