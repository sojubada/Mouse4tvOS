// hidparse.c — HID Report Map 파서 (hidparse.h 참조)
#include "hidparse.h"

#include <string.h>

#define UP_GENERIC_DESKTOP 0x01
#define UP_BUTTON          0x09
#define UP_CONSUMER        0x0C

#define USAGE_X     0x30
#define USAGE_Y     0x31
#define USAGE_WHEEL 0x38

#define MAX_LOCAL_USAGES 16

typedef struct {
    // global items — Report ID 를 넘어가도 유지된다
    uint16_t usage_page;
    uint8_t  report_id;
    uint8_t  report_size;
    uint8_t  report_count;
    int32_t  logical_min;
    int32_t  logical_max;
    // local items — 각 main item 에서 소비되고 비워진다
    uint32_t usages[MAX_LOCAL_USAGES];
    uint8_t  usage_n;
    uint32_t usage_min;
    uint32_t usage_max;
    bool     has_range;
} parse_state_t;

static void locals_clear(parse_state_t *s)
{
    s->usage_n = 0;
    s->usage_min = 0;
    s->usage_max = 0;
    s->has_range = false;
}

static hidp_report_t *report_for(hidp_map_t *map, uint8_t id)
{
    for (uint8_t i = 0; i < map->count; i++) {
        if (map->reports[i].report_id == id) return &map->reports[i];
    }
    if (map->count >= HIDP_MAX_REPORTS) return NULL;
    hidp_report_t *r = &map->reports[map->count++];
    memset(r, 0, sizeof(*r));
    r->report_id = id;
    r->btn.off = r->x.off = r->y.off = r->wheel.off = -1;
    return r;
}

// usage 를 (page<<16|id) 로 정규화한다. 서술자가 32비트 usage 를 주면 그 자체가 정규형이다.
static uint32_t norm_usage(uint16_t page, uint32_t u)
{
    return (u > 0xFFFF) ? u : (((uint32_t)page << 16) | (u & 0xFFFF));
}

static void assign(hidp_report_t *r, uint32_t usage, int16_t off, uint8_t bits,
                   bool is_signed)
{
    hidp_field_t *dst = NULL;
    uint16_t page = (uint16_t)(usage >> 16);
    uint16_t id   = (uint16_t)(usage & 0xFFFF);

    if (page == UP_BUTTON) {
        // 버튼은 1비트씩 여러 개로 서술된다. 첫 비트의 오프셋만 잡고 폭을 늘려 간다.
        if (r->btn.off < 0) {
            r->btn.off = off;
            r->btn.bits = bits;
            r->btn.is_signed = false;
        } else if (r->btn.off + r->btn.bits == off) {
            r->btn.bits = (uint8_t)(r->btn.bits + bits);
        }
        return;
    }
    if (page == UP_GENERIC_DESKTOP) {
        if (id == USAGE_X)          dst = &r->x;
        else if (id == USAGE_Y)     dst = &r->y;
        else if (id == USAGE_WHEEL) dst = &r->wheel;
    }
    // Consumer 의 AC Pan(0x0238, 수평 휠)은 쓰지 않는다 — X1 프로파일에 수평 휠 채널이 없다.
    if (!dst || dst->off >= 0) return;
    dst->off = off;
    dst->bits = bits;
    dst->is_signed = is_signed;
}

bool hidp_parse(const uint8_t *desc, size_t len, hidp_map_t *map)
{
    if (!map) return false;
    memset(map, 0, sizeof(*map));
    if (!desc || len == 0) return false;

    parse_state_t s;
    memset(&s, 0, sizeof(s));

    // 리포트별 비트 커서. report_for 가 돌려주는 구조체의 total_bits 를 그대로 커서로 쓴다.
    size_t i = 0;
    while (i < len) {
        uint8_t prefix = desc[i++];

        if (prefix == 0xFE) {           // long item — 건너뛴다
            if (i + 2 > len) break;
            uint8_t sz = desc[i];
            i += 2 + sz;
            map->skipped_items++;
            continue;
        }

        uint8_t bsize = prefix & 0x03;
        if (bsize == 3) bsize = 4;
        uint8_t btype = (prefix >> 2) & 0x03;   // 0=main 1=global 2=local
        uint8_t btag  = (prefix >> 4) & 0x0F;

        if (i + bsize > len) break;
        uint32_t uval = 0;
        for (uint8_t b = 0; b < bsize; b++) uval |= ((uint32_t)desc[i + b]) << (8 * b);
        int32_t sval = (int32_t)uval;
        if (bsize == 1 && (uval & 0x80))        sval = (int32_t)(uval | 0xFFFFFF00u);
        else if (bsize == 2 && (uval & 0x8000)) sval = (int32_t)(uval | 0xFFFF0000u);
        i += bsize;

        if (btype == 1) {               // global
            switch (btag) {
            case 0x0: s.usage_page = (uint16_t)uval; break;   // Usage Page
            case 0x1: s.logical_min = sval; break;            // Logical Minimum
            case 0x2: s.logical_max = sval; break;            // Logical Maximum
            case 0x7: s.report_size = (uint8_t)uval; break;   // Report Size
            case 0x8: s.report_id = (uint8_t)uval;            // Report ID
                      map->uses_ids = true; break;
            case 0x9: s.report_count = (uint8_t)uval; break;  // Report Count
            default: map->skipped_items++; break;             // Unit/Exponent/Push/Pop 등
            }
            continue;
        }

        if (btype == 2) {               // local
            switch (btag) {
            case 0x0:                                          // Usage
                if (s.usage_n < MAX_LOCAL_USAGES) s.usages[s.usage_n++] = uval;
                break;
            case 0x1: s.usage_min = uval; s.has_range = true; break;
            case 0x2: s.usage_max = uval; s.has_range = true; break;
            default: map->skipped_items++; break;              // Designator/String 등
            }
            continue;
        }

        // main item
        if (btag == 0xA) {              // Collection
            locals_clear(&s);
            continue;
        }
        if (btag == 0xC) {              // End Collection
            locals_clear(&s);
            continue;
        }
        if (btag != 0x8) {              // Output(0x9)·Feature(0xB) 는 Input 커서에 영향 없음
            locals_clear(&s);
            continue;
        }

        // Input
        hidp_report_t *r = report_for(map, s.report_id);
        if (!r) { locals_clear(&s); map->skipped_items++; continue; }

        bool is_const = (uval & 0x01) != 0;        // Constant = 패딩
        bool is_signed = (s.logical_min < 0);
        uint16_t cursor = r->total_bits;

        for (uint8_t n = 0; n < s.report_count; n++) {
            if (!is_const) {
                uint32_t u = 0;
                if (n < s.usage_n)              u = s.usages[n];
                else if (s.usage_n > 0)         u = s.usages[s.usage_n - 1];
                else if (s.has_range)           u = s.usage_min + n;
                if (u != 0 || s.usage_n > 0 || s.has_range) {
                    assign(r, norm_usage(s.usage_page, u), (int16_t)cursor,
                           s.report_size, is_signed);
                }
            }
            cursor = (uint16_t)(cursor + s.report_size);
        }
        r->total_bits = cursor;
        locals_clear(&s);
    }

    map->consumed = (uint16_t)i;
    for (uint8_t k = 0; k < map->count; k++) {
        hidp_report_t *r = &map->reports[k];
        r->usable = (r->x.off >= 0 && r->y.off >= 0);
    }
    return map->count > 0;
}

const hidp_report_t *hidp_find(const hidp_map_t *map, uint8_t report_id)
{
    if (!map) return NULL;
    for (uint8_t i = 0; i < map->count; i++) {
        if (map->reports[i].report_id == report_id) return &map->reports[i];
    }
    return NULL;
}

int32_t hidp_extract(const hidp_field_t *f, const uint8_t *payload, size_t len)
{
    if (!f || f->off < 0 || f->bits == 0 || f->bits > 32 || !payload) return 0;
    if ((size_t)(f->off + f->bits + 7) / 8 > len) return 0;

    uint32_t v = 0;
    for (uint8_t b = 0; b < f->bits; b++) {
        uint16_t bit = (uint16_t)(f->off + b);
        if ((bit >> 3) >= len) break;
        if (payload[bit >> 3] & (1u << (bit & 7))) v |= (1u << b);
    }
    if (f->is_signed && f->bits < 32 && (v & (1u << (f->bits - 1)))) {
        v |= ~((1u << f->bits) - 1u);
    }
    return (int32_t)v;
}
