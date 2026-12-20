#include <lvgl.h>
#include "esp_bsp.h"
#include "lv_port.h"
#include "display.h"
#include <esp_log.h>
#include <esp_wifi.h>
#include <esp_event.h>
#include <nvs_flash.h>
#include <esp_netif.h>
#include <esp_http_client.h>
#include <esp_crt_bundle.h>
#include <esp_sntp.h>
#include <time.h>
#include <string.h>
#include <stdlib.h>
#include <sys/time.h>
#include <stdio.h>
#include <math.h>
#include <netdb.h>
#include <arpa/inet.h>
#include "nvs.h"
#include "../lv_font_mono28.c"
#include "learner/learner.h"

static const char* TAG = "BUS";

// ---- config ----
#include "secret_config.h"

#ifndef WIFI_SSID
#error "src/secret_config.h missing: copy secret_config.h.example and fill in your values"
#endif
#define CITY_CODE     "31020"
#define NODE_ID       "GGB206000648"
#define GBIS_STATION_ID "206000648"
#define STOP_LABEL    "STOP 07593"

// adaptive polling cadence. Budget: ~800 cycles/day per feed on weekdays
// (one cycle = one GBIS + one TAGO call) vs the 1000/day data.go.kr cap.
//  - 05:00-07:00   150s   early service, no rush
//  - 07:00-10:00    45s   weekday rush (leave-home window)
//  - 10:00-20:00   120s   regular day
//  - 20:00-23:00   180s   evening wind-down (decoration mode)
//  - 23:00-05:00     off   schedule display only, zero calls
//  - any bus <=30s  30s   close-bus burst: ARRIVING confirmed within ~30s
#define CAD_START_HOUR  5      // fallback wake if no route has schedule data
#define WAKE_MINS       30     // display + polling resume this long before first bus
#define CAD_RUSH_START  7
#define CAD_RUSH_END    10
#define CAD_EVE_START   20
#define CAD_NIGHT_END   23
#define CAD_MORN_SECS   150
#define CAD_RUSH_SECS   45
#define CAD_DAY_SECS    120
#define CAD_EVE_SECS    180
#define CAD_OFF_SECS    300   // re-check the window while not polling
#define CLOSE_WIN_SECS  30
#define CLOSE_REFRESH   30
#define CONFIRM_REFRESH 90   // while a confirm decision is in flight
#define RETRY_REFRESH   20

// optional header env line (air quality + weather). data.go.kr services
// 1062168 (한국환경공단 대기오염정보) and 1360000 (기상청 단기예보) must be
// registered on the API key; the line stays hidden until first success.
#define ENV_REFRESH_SECS  600
#define ENV_STATION       "대왕판교로(백현동)"  // nearest airkorea station
#define ENV_SIDO          "경기"               // fallback: province median
#define WX_GRID_X         58                   // Vilage forecast grid, 판교역
#define WX_GRID_Y         146

// arrival capture windows (seconds). GBIS ETAs are ~60s-quantized, so a
// 90s predicted window was skipped by most buses; 240s matches the
// confirmed window. Buses beyond LOG_REARM_SECS re-arm the predicted dedupe.
#define LOG_PREDICT_SECS  240
#define LOG_CONFIRM_SECS  240
// the roll/jump confirm paths may track buses up to this far out: feeds
// with coarse ETA updates (5-min quantization on the id-less side) never
// enter the 240s close window before a pass, so those buses were displayed
// but never confirmable. The ID roll is decisive (an ID change IS the pass)
// and the id-less jump already requires 2-poll persistence.
#define LOG_ROLL_SECS     480
#define LOG_REARM_SECS    300
// the silence-based confirm waits for THIS much continuous absence, not a
// poll count: "2 silent polls" was a time threshold in disguise, and the
// slower polling cadence (45/120/180s) silently stretched it to 4-6 min,
// starving id-less routes whose feeds only drop for a poll or two (310)
#define CONFIRM_SILENT_SECS 90

// how long "ARRIVING" stays on screen after a confirmed arrival before the
// row moves on to the next bus / schedule placeholder
#define ARRIVING_SHOW_SECS 20
// then "JUST LEFT" (dark red) for a bit before the row releases
#define JUST_LEFT_SHOW_SECS 20

// fixed display order: routes always shown, schedule from 성남 노선현황 CSV
typedef struct {
    int number;
    int hw_commute;  // 출퇴근 headway (min)
    int hw_weekday;  // 평일 headway
    int hw_weekend;  // 주말 headway
    int first_hm;    // first bus from origin as minutes (0..1439)
    int last_hm;     // last bus from origin as minutes
    int to_stop;     // estimated ride time origin -> our stop (min)
    int has_sched;
} row_cfg_t;

static const row_cfg_t ROWS[] = {
    {32,    8, 13, 15,  5*60+50, 23*60+20, 15, 1},
    {73,   11, 20, 35,  6*60+30, 20*60+ 0,  8, 1},
    {310,  15, 25, 35,  5*60+ 0, 22*60+30, 20, 1},
    {340,  17, 27, 40,  4*60+40, 22*60+ 0, 12, 1},
    {4103, 15, 40, 40,  5*60+ 0, 23*60+ 0,  8, 1},
    {9409, 25, 25, 27,  5*60+ 0, 23*60+ 0, 15, 1},
    {9507, 19, 33, 52,  4*60+40, 22*60+30,  8, 1},
};
#define N_ROWS ((int)(sizeof(ROWS) / sizeof(ROWS[0])))

// per-row live arrival state
typedef struct {
    int has_arrival;
    int arrtime;      // seconds at fetch
    int arrtime2;     // second bus, seconds at fetch (-1 unknown)
    int seats;        // remaining seats on first bus (-1 unknown)
    int veh;          // GBIS vehicle id of first bus (-1 unknown)
    int veh_logged;   // vehicle id of the last logged arrival
    int veh_confirmed; // vehicle id of the last confirmed arrival (-1 none)
    time_t veh_conf_at; // when that confirm fired (dedupe window)
    int logged;       // arrival already logged to NVS
    time_t logged_ts; // arrival moment of the last predicted log
    time_t fetched;
    int disp;         // smoothed seconds shown on screen (-1 = snap to live)
    int target;       // seconds the display should chase toward
    int anim;         // 1 = the 33ms anim timer owns this row's text
    int vel;          // current chase velocity (s/tick, signed)
    int shown;        // last disp value rendered (render-throttle)
    int zombie;       // feed quiet but bus not yet due: keep counting
    int last_eta;     // last live ETA before the row left the live state
    time_t due_at;    // when a dead-feed countdown first exhausted (release anchor)
    time_t arrived_at; // confirmed arrival moment (shows ARRIVING briefly)
    int rel_pending;  // outage arrival awaiting feed confirmation
    time_t rel_due;   // due moment of the pending outage arrival
    time_t rel_fetch; // sighting fetch moment for rel_pending dedupe
    int rel_veh;      // vehicle id of the pending outage arrival (-1 unknown)
    time_t conf_fetch; // fetch moment of the last confirmed sighting
    time_t ack_fetch;  // fetch moment already acknowledged on screen (ARRIVING/JUST LEFT)
    // confirmed-arrival tracking: a close bus is gone for good only when
    // the vanish survives (roll / 2 silent polls); state survives polls
    int confirm_pending;  // a close bus vanished and silence is being counted
    int silent_polls;     // consecutive silent polls since the vanish
    int jump_pending;     // id-less ETA jump seen once; needs one more poll
    int pend_eta;         // last ETA of the vanished bus (arrival timestamp)
    time_t pend_fetch;    // fetch time of that last sighting
    int pend_veh;         // vehicle id of that last sighting (-1 unknown)
    double drift_min;     // intra-day smoothed early/late residual (minutes)
    time_t drift_at;      // timestamp of the last confirm updating drift_min
    int drift_n;          // matched confirms in the active corridor session
} row_state_t;
static row_state_t rows[N_ROWS];

static time_t last_refresh = 0;
static int refresh_secs = 60;
static time_t last_good = 0;
static int fetch_fail = 0;
static int backlight_on = 1;   // display lit during the polling window only
static int api_calls_today = 0;
static int api_calls_day = 0;
#define DAILY_CALL_TARGET 900  // out of 1000 cap; leaves 100 headroom for 30s bursts/retries

// ---- learned schedule (rings rebuilt from the buslog) ----
// learned schedule — rings live in PSRAM (53KB would starve the internal
// heap that the TLS sessions need)
#include "esp_heap_caps.h"
#define LEARN_RAW_MAX 256   // raw confirmed events buffered per route/day before dedupe
static learner_t* learners;
static int* learn_conf;
static int* learn_confn;
static int learner_ready;
static int learner_last_day;   // YYYYMMDD of the last day learned
static int time_synced;

#define LEARNED_FILL_CONF       0.60  // min confidence to use learned fills
#define LEARNED_SUBTEXT_CONF    0.60  // min confidence for tight learned subtext
#define LEARNED_SLOT_CONF       0.60  // min quality of the CLAIMED slot itself
#define LEARNED_SUBTEXT_MAX_MIN 180   // horizon for secondary 'next +Xm/~Xm' (covers 2x evening headways)
#define LEARNED_FILL_MIN_SECS   300   // learned fills show beyond this (5 min);
                                      // inside it, live silence reads as unknown

// ---- env header state ----
typedef struct {
    int have_pm;
    int pm10;   // ug/m3, -1 unknown
    int pm25;
    int have_wx;
    int temp;   // C, -1 unknown
    int sky;    // KMA sky code 1/3/4, -1 unknown
    int pty;    // KMA precipitation type 0..4, -1 unknown
} env_t;
static env_t env;
static time_t env_next;
static time_t log_flush_next;

// ---- LVGL objects ----
#define BAR_TRACK_W 290
static lv_obj_t* hdr_label;
static lv_obj_t* cad_pill;
static lv_obj_t* cad_label;
static lv_obj_t* pm10_val_label;
static lv_obj_t* pm25_val_label;
static lv_obj_t* wx_temp_label;
static lv_obj_t* wx_cond_label;
static lv_obj_t* clock_label;
static lv_obj_t* row_cards[N_ROWS];
static lv_obj_t* route_pills[N_ROWS];
static lv_obj_t* route_labels[N_ROWS];
static lv_obj_t* seats_labels[N_ROWS];
static lv_obj_t* badge_boxes[N_ROWS];
static lv_obj_t* badge_labels[N_ROWS];
static lv_obj_t* bar_tracks[N_ROWS];
static lv_obj_t* bar_fills[N_ROWS];
static lv_obj_t* time1_labels[N_ROWS];
static lv_obj_t* time2_labels[N_ROWS];

// per-widget style caches to avoid redundant full-frame RGB565 invalidations
static uint32_t cad_bg_c, cad_fg_c;
static uint32_t card_bg_c[N_ROWS], card_bd_c[N_ROWS];
static uint32_t badge_bg_c[N_ROWS], badge_fg_c[N_ROWS];
static uint32_t t1_col_c[N_ROWS], t2_col_c[N_ROWS], seat_col_c[N_ROWS];
static uint32_t bar_col_c[N_ROWS];
static int bar_w_c[N_ROWS];
static int bar_mode_c[N_ROWS];   // 0 = hidden, 1 = live (10m), 2 = learned (30m), 3 = full

static time_t kst_now(void) { return time(NULL) + 9 * 3600; }

static nvs_handle_t log_nvs;   // forward: opened later, used by health_bump

static void health_bump(int field);   // daily boots/fetch-fail/last-ok marker

static void fmt_secs(int s, char* out, size_t n) {
    if (s <= 0) { snprintf(out, n, "ARRIVING"); return; }
    snprintf(out, n, "%02dm %02ds", s / 60, s % 60);
}

// ---- HTTP ----
static char g_body[65536];
static int g_body_len;
static int g_body_trunc;

static esp_err_t http_event_handler(esp_http_client_event_t* evt) {
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data_len > 0) {
        if (!g_body_trunc && g_body_len + evt->data_len < (int)sizeof(g_body)) {
            memcpy(g_body + g_body_len, evt->data, evt->data_len);
            g_body_len += evt->data_len;
        } else {
            g_body_trunc = 1;
        }
    }
    return ESP_OK;
}

// extract a numeric field within [start, end) — order-independent, quoted or not
static long item_num(const char* start, const char* end, const char* key) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char* p = start;
    while ((p = strstr(p, pat)) != NULL && p < end) {
        p += strlen(pat);
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        if (p < end && *p == '"') {
            p++;
            long v = 0;
            int neg = 0;
            if (p < end && *p == '-') { neg = 1; p++; }
            int has = 0;
            while (p < end && *p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); p++; has = 1; }
            if (!has) return -1;
            return neg ? -v : v;
        }
        if (p < end && *p == 'n') return -1;  // null
        return atol(p);
    }
    return -1;
}

static int item_str(const char* start, const char* end, const char* key, char* out, size_t n) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char* p = strstr(start, pat);
    if (!p || p >= end || n == 0) return 0;
    p += strlen(pat);
    size_t len = 0;
    while (p + len < end && p[len] != '"' && len + 1 < n) len++;
    memcpy(out, p, len);
    out[len] = 0;
    return 1;
}

static char* json_str(const char* json, const char* key) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char* p = strstr(json, pat);
    if (!p) return NULL;
    p += strlen(pat);
    const char* e = strchr(p, '"');
    if (!e) return NULL;
    int len = e - p;
    char* out = malloc(len + 1);
    memcpy(out, p, len);
    out[len] = 0;
    return out;
}

// pending arrivals merged from both feeds (deduped per route: keep earliest)
static int pend_no[32];
static int pend_at[32];
static int pend_at2[32];
static int pend_seats[32];
static int pend_veh[32];
static int pend_n;

// extract an exact integer route number (rejects hyphenated/suffixed names like "32-1" or "32A")
static long item_route_no(const char* start, const char* end, const char* key) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char* p = start;
    while ((p = strstr(p, pat)) != NULL && p < end) {
        p += strlen(pat);
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        int quoted = 0;
        if (p < end && *p == '"') { quoted = 1; p++; }
        long v = 0;
        int has = 0;
        while (p < end && *p >= '0' && *p <= '9') {
            v = v * 10 + (*p - '0');
            p++;
            has = 1;
        }
        if (!has || v <= 0) return -1;
        if (quoted) return (p < end && *p == '"') ? v : -1;
        return (p >= end || *p == ',' || *p == '}' || *p == ' ' ||
                *p == '\t' || *p == '\r' || *p == '\n') ? v : -1;
    }
    return -1;
}

static void pend_add(int no, int at, int at2, int seats, int veh) {
    for (int i = 0; i < pend_n; i++) {
        if (pend_no[i] == no) {
            // Two entries in the SAME poll only represent 1st + 2nd bus when
            // both carry distinct GBIS vehicle IDs (e.g. shared-number branch).
            // Never fabricate pend_at2 from GBIS vs TAGO ETA skew on one bus!
            int distinct_veh = (veh > 0 && pend_veh[i] > 0 && veh != pend_veh[i]);
            if (at < pend_at[i]) {
                if (distinct_veh &&
                    (pend_at2[i] < 0 || pend_at[i] < pend_at2[i]))
                    pend_at2[i] = pend_at[i];
                // If GBIS already reported an ID-tracked bus much farther out
                // (>=90s), an un-ID'd close TAGO value is a lagging relay ghost
                // of the bus that just passed on GBIS — keep GBIS authoritative.
                if (veh < 0 && pend_veh[i] > 0 && pend_at[i] - at >= 90)
                    return;
                if (veh > 0)
                    pend_veh[i] = veh;
                pend_at[i] = at;
            } else {
                if (distinct_veh && at >= pend_at[i] + 60 &&
                    (pend_at2[i] < 0 || at < pend_at2[i]))
                    pend_at2[i] = at;
                if (pend_veh[i] <= 0 && veh > 0 && at - pend_at[i] < 120)
                    pend_veh[i] = veh;
            }
            if (at2 >= 0 && at2 > pend_at[i] + 90 &&
                (pend_at2[i] < 0 || at2 < pend_at2[i]))
                pend_at2[i] = at2;
            if (seats > pend_seats[i]) pend_seats[i] = seats;
            return;
        }
    }
    if (pend_n < 32) {
        pend_no[pend_n] = no;
        pend_at[pend_n] = at;
        pend_at2[pend_n] = (at2 >= 0 && at2 > at + 90) ? at2 : -1;
        pend_seats[pend_n] = seats;
        pend_veh[pend_n] = veh;
        pend_n++;
    }
}

static int http_get(const char* url) {
    g_body_len = 0;
    g_body_trunc = 0;
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 10000,
        .buffer_size = 32768,
        .event_handler = http_event_handler,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return 0;
    esp_err_t perr = esp_http_client_perform(client);
    int st = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    g_body[g_body_len] = 0;
    if (g_body_trunc) {
        ESP_LOGW(TAG, "response truncated (%d bytes)", g_body_len);
    }
    if (perr != ESP_OK || st != 200 || g_body_len == 0)
        ESP_LOGW(TAG, "http fail: %s st=%d len=%d", esp_err_to_name(perr), st, g_body_len);
    return (perr == ESP_OK && st == 200 && g_body_len > 0);
}

// GBIS (경기버스정보시스템) — primary feed, covers all Gyeonggi routes incl. 32/9409
static void log_arrival(int route_idx, time_t arrival_ts, int type);
static void log_flush(void);
static int is_holiday(time_t t);

static int fetch_gbis(void) {
    char url[512];
    snprintf(url, sizeof(url),
             "https://apis.data.go.kr/6410000/busarrivalservice/v2/getBusArrivalListv2?serviceKey=%s&stationId=%s&format=json",
             API_KEY, GBIS_STATION_ID);
    if (!http_get(url)) return 0;

    // validate GBIS header so HTTP-200 data.go.kr XML gateway errors (quota/timeout)
    // do not masquerade as an empty stop and trigger false silence confirms
    const char* hdr = strstr(g_body, "\"msgHeader\"");
    if (!hdr) return 0;
    long rc = item_num(hdr, g_body + g_body_len, "resultCode");
    if (rc != 0 && rc != 4) return 0;

    const char* arr = strstr(g_body, "\"busArrivalList\"");
    if (!arr) return 1;  // valid response (resultCode 4), no list
    const char* p = strchr(arr, '{');
    while (p) {
        const char* e = strchr(p + 1, '}');
        if (!e) break;
        long no = item_route_no(p, e, "routeName");
        long at = item_num(p, e, "predictTimeSec1");
        if (no > 0 && at >= 0) {
            char flag[8] = "PASS";
            item_str(p, e, "flag", flag, sizeof(flag));
            if (strcmp(flag, "STOP") != 0 && strcmp(flag, "WAIT") != 0) {
                long veh = item_num(p, e, "vehId1");
                pend_add((int)no, (int)at,
                         (int)item_num(p, e, "predictTimeSec2"),
                         (int)item_num(p, e, "remainSeatCnt1"),
                         veh > 0 ? (int)veh : -1);
            }
        }
        p = strchr(e + 1, '{');
    }
    return 1;
}

// TAGO (국토교통부 버스도착정보) — fallback for routes GBIS reports empty
static int fetch_tago(void) {
    char url[512];
    snprintf(url, sizeof(url),
             "https://apis.data.go.kr/1613000/ArvlInfoInqireService/getSttnAcctoArvlPrearngeInfoList?serviceKey=%s&cityCode=%s&nodeId=%s&pageNo=1&numOfRows=50&_type=json",
             API_KEY, CITY_CODE, NODE_ID);
    if (!http_get(url)) return 0;

    const char* hdr = strstr(g_body, "\"header\"");
    if (!hdr || item_num(hdr, g_body + g_body_len, "resultCode") != 0)
        return 0;

    const char* items = strstr(g_body, "\"itemList\":");
    if (!items) items = strstr(g_body, "\"item\":");
    if (!items) items = strstr(g_body, "\"items\":");
    const char* p = items ? strchr(items, '[') : NULL;
    if (!p) p = items ? strchr(items, '{') : NULL;  // single-item response
    // aggregate within TAGO first so multiple TAGO items for one route only
    // populate at2 when genuinely separated (>=5 min), never cross-feed skew
    int t_no[32], t_at1[32], t_at2[32], t_n = 0;
    while (p) {
        const char* e = strchr(p + 1, '}');
        if (!e) break;
        long no = item_route_no(p, e, "routeno");
        long at = item_num(p, e, "arrtime");
        if (no > 0 && at >= 0) {
            int found = 0;
            for (int i = 0; i < t_n; i++) {
                if (t_no[i] == (int)no) {
                    found = 1;
                    if ((int)at < t_at1[i]) {
                        if (t_at1[i] - (int)at >= 300 &&
                            (t_at2[i] < 0 || t_at1[i] < t_at2[i]))
                            t_at2[i] = t_at1[i];
                        t_at1[i] = (int)at;
                    } else if ((int)at >= t_at1[i] + 300 &&
                               (t_at2[i] < 0 || (int)at < t_at2[i])) {
                        t_at2[i] = (int)at;
                    }
                    break;
                }
            }
            if (!found && t_n < 32) {
                t_no[t_n] = (int)no;
                t_at1[t_n] = (int)at;
                t_at2[t_n] = -1;
                t_n++;
            }
        }
        p = strchr(e + 1, '{');
    }
    for (int i = 0; i < t_n; i++)
        pend_add(t_no[i], t_at1[i], t_at2[i], -1, -1);
    return 1;
}

static void urlenc(const char* in, char* out, size_t n) {
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    for (const unsigned char* p = (const unsigned char*)in; *p && o + 3 < n; p++) {
        if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
            (*p >= '0' && *p <= '9') || *p == '-' || *p == '_' || *p == '.' || *p == '~')
            out[o++] = *p;
        else {
            out[o++] = '%';
            out[o++] = hex[*p >> 4];
            out[o++] = hex[*p & 15];
        }
    }
    out[o] = 0;
}

static int cmp_int(const void* a, const void* b) {
    int x = *(const int*)a, y = *(const int*)b;
    return (x > y) - (x < y);
}

// air quality + weather for the header env line. Every failure is silent:
// the line keeps its last good values and simply stops refreshing.
static void fetch_env(void) {
    char url[768];
    char enc[64];
    int pm10 = -1, pm25 = -1;

    urlenc(ENV_STATION, enc, sizeof(enc));
    snprintf(url, sizeof(url),
             "https://apis.data.go.kr/B552584/ArpltnInforInqireSvc/"
             "getMsrstnAcctoRltmMesureDnsty?serviceKey=%s&returnType=json&numOfRows=1"
             "&pageNo=1&stationName=%s&dataTerm=DAILY&ver=1.4", API_KEY, enc);
    if (http_get(url)) {
        const char* it = strstr(g_body, "\"items\"");
        if (!it) it = g_body;
        pm10 = (int)item_num(it, g_body + g_body_len, "pm10Value");
        pm25 = (int)item_num(it, g_body + g_body_len, "pm25Value");
    }
    if (pm10 < 0 && pm25 < 0) {
        // station miss: province-wide median as a fallback (80 stations ~26KB,
        // avoids truncating g_body[65536] as numOfRows=200 did at ~60KB+)
        urlenc(ENV_SIDO, enc, sizeof(enc));
        snprintf(url, sizeof(url),
                 "https://apis.data.go.kr/B552584/ArpltnInforInqireSvc/"
                 "getCtprvnRltmMesureDnsty?serviceKey=%s&returnType=json&numOfRows=80"
                 "&pageNo=1&sidoName=%s&ver=1.4", API_KEY, enc);
        if (http_get(url)) {
            int a[128], b2[128];
            int na = 0, nb = 0;
            const char* p = g_body;
            while (p && (p = strchr(p, '{')) && na < 128) {
                const char* e = strchr(p + 1, '}');
                if (!e) break;
                long v = item_num(p, e, "pm10Value");
                if (v >= 0 && na < 128) a[na++] = (int)v;
                v = item_num(p, e, "pm25Value");
                if (v >= 0 && nb < 128) b2[nb++] = (int)v;
                p = e + 1;
            }
            if (na) { qsort(a, na, sizeof(int), cmp_int); pm10 = a[na / 2]; }
            if (nb) { qsort(b2, nb, sizeof(int), cmp_int); pm25 = b2[nb / 2]; }
        }
    }
    if (pm10 >= 0 || pm25 >= 0) {
        env.pm10 = pm10;
        env.pm25 = pm25;
        env.have_pm = 1;
    }

    // weather: next forecast slot (TMP/SKY/PTY) from the latest published base
    // (runs publish ~10 min after the base hour; 40 min of slack is plenty)
    time_t bt = kst_now() - 40 * 60;
    struct tm b;
    localtime_r(&bt, &b);
    static const int base_slots[] = {2, 5, 8, 11, 14, 17, 20, 23};
    int base_h = 2;
    for (int i = 0; i < 8; i++)
        if (base_slots[i] <= b.tm_hour) base_h = base_slots[i];  // latest published run
    snprintf(url, sizeof(url),
             "https://apis.data.go.kr/1360000/VilageFcstInfoService_2.0/"
             "getVilageFcst?serviceKey=%s&numOfRows=96&pageNo=1"
             "&base_date=%04d%02d%02d&base_time=%02d00&nx=%d&ny=%d&dataType=json",
             API_KEY, b.tm_year + 1900, b.tm_mon + 1, b.tm_mday, base_h,
             WX_GRID_X, WX_GRID_Y);
    if (http_get(url)) {
        time_t now = kst_now();
        struct tm tn;
        localtime_r(&now, &tn);
        int today = (tn.tm_year + 1900) * 10000 + (tn.tm_mon + 1) * 100 + tn.tm_mday;
        int want = tn.tm_hour * 100 + tn.tm_min;
        // pick the CURRENT forecast slot (latest at or before now), not the
        // next one — showing the next slot displays a rainy future forecast
        // over a clear sky (observed). Earliest future slot is the fallback
        // before the day's first forecast.
        int cur_fd = 0, cur_ft = 0, nxt_fd = 0, nxt_ft = 0;
        const char* p = g_body;
        while (p && (p = strchr(p, '{'))) {
            const char* e = strchr(p + 1, '}');
            if (!e) break;
            long fd = item_num(p, e, "fcstDate");
            long ft = item_num(p, e, "fcstTime");
            if (fd > 0 && ft >= 0) {
                if (fd < today || (fd == today && ft <= want)) {
                    if (!cur_fd || fd > cur_fd || (fd == cur_fd && ft > cur_ft)) {
                        cur_fd = (int)fd;
                        cur_ft = (int)ft;
                    }
                } else if (!nxt_fd || fd < nxt_fd || (fd == nxt_fd && ft < nxt_ft)) {
                    nxt_fd = (int)fd;
                    nxt_ft = (int)ft;
                }
            }
            p = e + 1;
        }
        int best_fd = cur_fd ? cur_fd : nxt_fd;
        int best_ft = cur_fd ? cur_ft : nxt_ft;
        int tmp = -99, sky = -1, pty = -1;
        if (best_fd) {
            p = g_body;
            while (p && (p = strchr(p, '{'))) {
                const char* e = strchr(p + 1, '}');
                if (!e) break;
                if ((int)item_num(p, e, "fcstDate") == best_fd &&
                    (int)item_num(p, e, "fcstTime") == best_ft) {
                    char cat[8];
                    if (item_str(p, e, "category", cat, sizeof(cat))) {
                        long v = item_num(p, e, "fcstValue");
                        if (!strcmp(cat, "TMP") && v > -60) tmp = (int)v;
                        else if (!strcmp(cat, "SKY") && v >= 0) sky = (int)v;
                        else if (!strcmp(cat, "PTY") && v >= 0) pty = (int)v;
                    }
                }
                p = e + 1;
            }
        }
        // current-hour truth: the KMA nowcast (observed) beats the forecast
        // — the forecast can claim rain over a clear sky (observed PTY
        // conflict), and the observed temp is fresher than the slot's
        if (tmp > -60) {
            time_t nt = kst_now() - 40 * 60;
            struct tm nb;
            localtime_r(&nt, &nb);
            snprintf(url, sizeof(url),
                     "https://apis.data.go.kr/1360000/VilageFcstInfoService_2.0/"
                     "getUltraSrtNcst?serviceKey=%s&numOfRows=60&pageNo=1"
                     "&base_date=%04d%02d%02d&base_time=%02d00&nx=%d&ny=%d&dataType=json",
                     API_KEY, nb.tm_year + 1900, nb.tm_mon + 1, nb.tm_mday, nb.tm_hour,
                     WX_GRID_X, WX_GRID_Y);
            if (http_get(url)) {
                p = g_body;
                while (p && (p = strchr(p, '{'))) {
                    const char* e = strchr(p + 1, '}');
                    if (!e) break;
                    char cat[8];
                    if (item_str(p, e, "category", cat, sizeof(cat))) {
                        long v = item_num(p, e, "obsrValue");
                        if (!strcmp(cat, "PTY") && v >= 0) pty = (int)v;
                        else if (!strcmp(cat, "T1H") && v > -90) tmp = (int)v;
                    }
                    p = e + 1;
                }
            }
            env.temp = tmp;
            env.sky = sky;
            env.pty = pty;
            env.have_wx = 1;
        }
    }
    if (env.have_pm || env.have_wx) {
        ESP_LOGI(TAG, "env: pm10 %d pm25 %d temp %d sky %d pty %d",
                 env.pm10, env.pm25, env.temp, env.sky, env.pty);
    } else {
        ESP_LOGW(TAG, "env: fetch failed (services registered?)");
    }
}

static int learner_daytype_now(void);

// update today's intra-day corridor delay estimate when a confirmed pass lands
// near a known learned slot (+-12m match guard ignores off-schedule extras)
static void record_corridor_drift(int r, time_t arr_ts) {
    if (!learner_ready || !learners) return;
    struct tm t;
    localtime_r(&arr_ts, &t);
    int arr_min = t.tm_hour * 60 + t.tm_min;
    int dt = learner_daytype_now();
    learner_slot_t slots[LEARNER_MAX_SLOTS];
    int ns = learner_slots(&learners[r], dt, slots, LEARNER_MAX_SLOTS);
    int best_dist = 9999, best_med = -1;
    for (int s = 0; s < ns; s++) {
        if (slots[s].n < LEARNER_MIN_SLOT_N) continue;
        int d = arr_min - slots[s].med;
        if (d < 0) d = -d;
        if (d < best_dist) { best_dist = d; best_med = slots[s].med; }
    }
    if (best_med < 0 || best_dist > 12) return;
    double err = (double)(arr_min - best_med);
    if (rows[r].drift_n > 0 && arr_ts > rows[r].drift_at &&
        arr_ts - rows[r].drift_at < 7200) {
        double decay = pow(0.5, (double)(arr_ts - rows[r].drift_at) / 5400.0);
        rows[r].drift_min = rows[r].drift_min * decay * 0.5 + err * 0.5;
    } else {
        rows[r].drift_min = err;
        rows[r].drift_n = 0;
    }
    rows[r].drift_at = arr_ts;
    rows[r].drift_n++;
}

// damped (0.5x shrinkage, 90m half-life, clamped -6m..+8m) corridor offset
static int corridor_offset_secs(int r, time_t now) {
    if (rows[r].drift_n <= 0 || now < rows[r].drift_at ||
        now - rows[r].drift_at > 7200)
        return 0;
    double decay = pow(0.5, (double)(now - rows[r].drift_at) / 5400.0);
    int adj = (int)lround(0.5 * rows[r].drift_min * decay * 60.0);
    if (adj < -360) adj = -360;
    if (adj > 480) adj = 480;
    return adj;
}

static void confirm_bus(int r, time_t arr_ts, int veh, time_t sighting_fetch, time_t now) {
    if (arr_ts > now) arr_ts = now;
    int same_sighting = sighting_fetch && rows[r].conf_fetch == sighting_fetch;
    int dup_veh = veh >= 0 && veh == rows[r].veh_confirmed &&
                  now - rows[r].veh_conf_at < 600;
    if (!same_sighting && !dup_veh) {
        log_arrival(r, arr_ts, 1);
        record_corridor_drift(r, arr_ts);
        if (veh >= 0) {
            rows[r].veh_confirmed = veh;
            rows[r].veh_conf_at = now;
        }
        if (sighting_fetch)
            rows[r].conf_fetch = sighting_fetch;
    }
    int banner_secs = ARRIVING_SHOW_SECS + JUST_LEFT_SHOW_SECS;
    int already_acked = sighting_fetch && rows[r].ack_fetch == sighting_fetch;
    if (already_acked) {
        // UI already started or completed ARRIVING -> JUST LEFT for this bus:
        // keep an in-progress banner smooth, never replay a finished banner
        if (rows[r].due_at && now - rows[r].due_at < banner_secs)
            rows[r].arrived_at = rows[r].due_at;
        else if (rows[r].arrived_at && now - rows[r].arrived_at >= banner_secs)
            rows[r].arrived_at = 0;
    } else {
        rows[r].arrived_at = arr_ts;
        if (now - rows[r].arrived_at > banner_secs)
            rows[r].arrived_at = now;
        if (sighting_fetch)
            rows[r].ack_fetch = sighting_fetch;
    }
    rows[r].zombie = 0;
    rows[r].last_eta = 0;
    rows[r].due_at = 0;
    rows[r].confirm_pending = 0;
    rows[r].silent_polls = 0;
    rows[r].jump_pending = 0;
    rows[r].rel_pending = 0;   // normal confirm supersedes
    rows[r].logged = 0;        // re-arm predicted logger for the next bus
}

static void fetch_arrivals(void) {
    time_t pre_now = kst_now();
    struct tm pt;
    localtime_r(&pre_now, &pt);
    int cur_day = (pt.tm_year + 1900) * 10000 + (pt.tm_mon + 1) * 100 + pt.tm_mday;
    if (cur_day != api_calls_day) {
        api_calls_day = cur_day;
        api_calls_today = 0;
    }
    api_calls_today++;

    pend_n = 0;
    int gbis_ok = fetch_gbis();
    int ok = gbis_ok | fetch_tago();
    if (!ok) {
        fetch_fail++;
        health_bump(1);
        ESP_LOGW(TAG, "both feeds failed #%d (keeping last data)", fetch_fail);
        return;
    }
    fetch_fail = 0;
    health_bump(2);

    time_t now = kst_now();
    int applied = 0;
    bsp_display_lock(0);
    for (int r = 0; r < N_ROWS; r++) {
        int old_has = rows[r].has_arrival;
        int old_eta = rows[r].arrtime;
        time_t old_fetch = rows[r].fetched;
        int old_veh = rows[r].veh;

        rows[r].has_arrival = 0;
        for (int i = 0; i < pend_n; i++) {
            if (ROWS[r].number == pend_no[i]) {
                // suppress lagging TAGO cache ghosts (veh < 0, <=90s) briefly
                // after an ID-tracked GBIS pass was already confirmed on this route
                if (gbis_ok && pend_veh[i] < 0 && pend_at[i] <= 90 &&
                    rows[r].veh_confirmed >= 0 && now - rows[r].veh_conf_at < 75) {
                    if (pend_at2[i] >= 120) {
                        rows[r].has_arrival = 1;
                        rows[r].arrtime = pend_at2[i];
                        rows[r].arrtime2 = -1;
                        rows[r].seats = pend_seats[i];
                        rows[r].veh = -1;
                        rows[r].fetched = now;
                        applied++;
                    }
                    break;
                }
                rows[r].has_arrival = 1;
                rows[r].arrtime = pend_at[i];
                rows[r].arrtime2 = pend_at2[i];
                rows[r].seats = pend_seats[i];
                rows[r].veh = pend_veh[i];
                rows[r].fetched = now;
                applied++;
                break;
            }
        }
        if (!rows[r].has_arrival) {
            rows[r].arrtime2 = -1;
            rows[r].seats = -1;
        }

        // confirmed arrival (type 1): the close bus tracked last poll is gone.
        // Two detection paths, because neither feed alone goes silent at
        // every arrival (GBIS rolls its first-bus slot straight to the next
        // bus; TAGO drops vehicles at the stop but only covers some routes):
        //  - identity roll: the first-bus GBIS vehicle id changed — the old
        //    bus is out of the feed, so it passed (decisive, confirms at once)
        //  - feed silence: the merged feed stopped reporting the route;
        //    requires CONFIRM_SILENT_SECS of absence so a brief feed blip
        //    (bus reappears, still approaching) is not counted as an arrival
        // pending id-less jump: armed when a close bus's slot jumped far.
        // The persistence poll is far BY DEFINITION (>8 min minus poll delta),
        // so it cannot re-enter the close-window gate below — resolve it here.
        if (rows[r].jump_pending) {
            int elapsed = old_fetch ? (int)(now - old_fetch) : 0;
            if (elapsed < 0) elapsed = 0;
            if (elapsed > 180) elapsed = 180;
            if (!rows[r].has_arrival ||
                rows[r].arrtime + elapsed > rows[r].pend_eta + 480) {
                // still absent or still far one poll later: the pass is real
                confirm_bus(r, rows[r].pend_fetch + rows[r].pend_eta,
                            rows[r].pend_veh, rows[r].pend_fetch, now);
            } else {
                rows[r].jump_pending = 0;   // a close ETA returned: noise
            }
        }
        if (old_has && old_eta <= LOG_ROLL_SECS) {
            int flicker_back = rows[r].has_arrival && rows[r].veh >= 0 &&
                               rows[r].veh == rows[r].veh_confirmed &&
                               now - rows[r].veh_conf_at < 600;
            int roll = rows[r].has_arrival && old_veh >= 0 &&
                       rows[r].veh >= 0 && rows[r].veh != old_veh &&
                       !flicker_back;
            // a close bus jumped far out (>8 min) and the new vehicle id is
            // unknown: it passed unseen during a feed gap (vehicle-roll can't
            // fire without the new id)
            int jumped = rows[r].has_arrival && old_veh >= 0 &&
                         rows[r].veh < 0 &&
                         rows[r].arrtime > old_eta + 480;
            // id-less feeds (TAGO): the ETA jump IS the only roll signal —
            // a close bus whose slot jumps far out has passed. Require the
            // far state to persist one more poll so a requantized ETA (GBIS
            // jumps like 137->893) can't fake a pass.
            int jp = rows[r].has_arrival && old_veh < 0 &&
                     rows[r].arrtime > old_eta + 480;
            if (roll || jumped) {
                time_t pass_ts = old_fetch + old_eta;
                if (pass_ts > now) pass_ts = now;
                confirm_bus(r, pass_ts, old_veh, old_fetch, now);
            } else if (jp) {
                if (!rows[r].jump_pending) {
                    rows[r].jump_pending = 1;
                    rows[r].pend_eta = old_eta;
                    rows[r].pend_fetch = old_fetch;
                    rows[r].pend_veh = old_veh;
                    rows[r].confirm_pending = 0;
                    rows[r].silent_polls = 0;
                }
            } else if (!rows[r].has_arrival &&
                       (old_eta <= LOG_CONFIRM_SECS ||
                        old_eta - (int)(now - old_fetch) <= LOG_CONFIRM_SECS)) {
                int rem_vanish = old_eta - (int)(now - old_fetch);
                if (!rows[r].confirm_pending) {
                    rows[r].pend_eta = old_eta;
                    rows[r].pend_fetch = old_fetch;
                    rows[r].pend_veh = old_veh;
                    rows[r].confirm_pending = 1;
                    rows[r].silent_polls = 0;
                }
                rows[r].silent_polls++;
                // time-based silence: require CONFIRM_SILENT_SECS AND either
                // 2 silent polls or an already-due ETA (rem_vanish <= 30s) so
                // a 180s evening poll doesn't cut off a 75s zombie on 1 blip
                if (now - rows[r].pend_fetch >= CONFIRM_SILENT_SECS &&
                    (rows[r].silent_polls >= 2 || rem_vanish <= 30)) {
                    confirm_bus(r, rows[r].pend_fetch + rows[r].pend_eta,
                                rows[r].pend_veh, rows[r].pend_fetch, now);
                }
            } else {
                rows[r].confirm_pending = 0;
                rows[r].silent_polls = 0;
                rows[r].jump_pending = 0;
            }
        } else if (rows[r].confirm_pending && !rows[r].has_arrival) {
            rows[r].silent_polls++;
            if (now - rows[r].pend_fetch >= CONFIRM_SILENT_SECS) {
                confirm_bus(r, rows[r].pend_fetch + rows[r].pend_eta,
                            rows[r].pend_veh, rows[r].pend_fetch, now);
            }
        } else {
            rows[r].confirm_pending = 0;
            rows[r].silent_polls = 0;
            rows[r].jump_pending = 0;
        }

        // outage arrival pending: resolved now that the feed is back.
        // If the route is still silent the bus arrived unseen — log it at
        // the due moment (unless this sighting was already confirmed).
        // If a bus is present again, cancel (no double counting).
        if (rows[r].rel_pending) {
            if (!rows[r].has_arrival) {
                int same_sighting = rows[r].rel_fetch &&
                                    rows[r].conf_fetch == rows[r].rel_fetch;
                int dup_veh = rows[r].rel_veh >= 0 &&
                              rows[r].rel_veh == rows[r].veh_confirmed &&
                              now - rows[r].veh_conf_at < 600;
                if (!same_sighting && !dup_veh) {
                    log_arrival(r, rows[r].rel_due, 1);
                    if (rows[r].rel_veh >= 0) {
                        rows[r].veh_confirmed = rows[r].rel_veh;
                        rows[r].veh_conf_at = now;
                    }
                    if (rows[r].rel_fetch)
                        rows[r].conf_fetch = rows[r].rel_fetch;
                }
            }
            rows[r].rel_pending = 0;
        }

        // predicted arrival (type 0): first bus sighted within the capture
        // window. GBIS ETAs are ~60s-quantized (jumps like 137->14), so the
        // old 90s window was skipped by most buses; 240s matches the
        // confirmed window. Per-vehicle dedupe keeps one event per bus; the
        // 2-minute guard absorbs feed handoffs (GBIS vehicle id vs TAGO's
        // missing id) that would otherwise log the same bus twice.
        if (rows[r].has_arrival) {
            if (rows[r].arrtime <= LOG_PREDICT_SECS) {
                int dup = rows[r].logged && rows[r].veh_logged == rows[r].veh;
                int id_handoff = rows[r].logged &&
                                 (rows[r].veh_logged < 0 || rows[r].veh < 0);
                int recent_win = id_handoff ? 240 : 90;
                int recent = rows[r].logged_ts &&
                             now + rows[r].arrtime - rows[r].logged_ts < recent_win;
                if (!dup && !recent) {
                    log_arrival(r, now + rows[r].arrtime, 0);
                    rows[r].logged = 1;
                    rows[r].veh_logged = rows[r].veh;
                    rows[r].logged_ts = now + rows[r].arrtime;
                } else if (id_handoff && rows[r].veh > 0) {
                    rows[r].veh_logged = rows[r].veh;
                }
            } else if (rows[r].arrtime > LOG_REARM_SECS) {
                rows[r].logged = 0;  // re-arm for the next bus
            }
        } else {
            rows[r].logged = 0;
        }
    }
    last_good = now;
    bsp_display_unlock();
    ESP_LOGI(TAG, "live: %d routes, %d pending entries", applied, pend_n);
}

// ---- daily health marker ----
// persists per day: [boots, fetch-fails, last-ok minute]. Diagnoses silent
// days from a flash dump: boots>1 = reboot pattern, boots=1 with a late
// first event = network/power gap before the first ok, zero boots = the
// board never started. The ok-minute persists once per hour (NVS wear).
static void health_bump(int field) {   // 0 = boot, 1 = fetch fail, 2 = fetch ok
    time_t now = kst_now();
    struct tm t;
    localtime_r(&now, &t);
    if (!log_nvs) return;
    if (t.tm_year < 100) return;   // clock not SNTP-synced yet (epoch) —
                                   // the day key would be meaningless
    char key[16];
    snprintf(key, sizeof(key), "h%04d%02d%02d", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday);
    int32_t v[3] = {0, 0, -1};
    size_t len = sizeof(v);
    if (nvs_get_blob(log_nvs, key, v, &len) != ESP_OK) len = sizeof(v);
    if (field == 0) v[0]++;
    else if (field == 1) v[1]++;
    else {
        int hm = t.tm_hour * 60 + t.tm_min;
        if (hm / 60 == v[2] / 60) return;   // already persisted this hour
        v[2] = hm;
    }
    nvs_set_blob(log_nvs, key, v, sizeof(v));
    nvs_commit(log_nvs);
}

// ---- arrival logging (NVS, one blob per day) ----
// event = 2 bytes: [type(1) | route_idx(3) | minute_of_day(11)]
// type 0 = predicted arrival (sighted within 4 min), type 1 = confirmed
// (tracked close bus left the feed: vehicle-id roll or 2-poll silence)
#define LOG_DAYS_KEEP  60
#define LOG_FLUSH_SECS 60   // buffered log events flush once a minute
#define LOG_DAY_BYTES  2048

static nvs_handle_t log_nvs;
static int log_full;

static void log_prune(void);   // forward: used by log_init and the daily prune

static void log_init(void) {
    esp_err_t err = nvs_open("buslog", NVS_READWRITE, &log_nvs);
    if (err != ESP_OK) {
        log_nvs = 0;
        ESP_LOGW(TAG, "nvs open failed %s", esp_err_to_name(err));
        return;
    }
    if (kst_now() >= 1600000000)
        log_prune();
    ESP_LOGI(TAG, "arrival log ready (keeps %d days)", LOG_DAYS_KEEP);
}

// drop blobs older than LOG_DAYS_KEEP. Runs at boot AND once per day at the
// night transition: a long-running board never rebooted, so the old
// boot-only prune let 76 days accumulate, filled the NVS partition, and
// silently truncated whole days mid-morning (the growing day-blob rewrites
// ran out of contiguous space; logging stalled until GC clawed space back).
static void log_prune(void) {
    if (!log_nvs) return;
    time_t cutoff_ts = kst_now() - LOG_DAYS_KEEP * 86400;
    struct tm ct;
    localtime_r(&cutoff_ts, &ct);
    char cutoff[16];
    snprintf(cutoff, sizeof(cutoff), "d%04d%02d%02d", ct.tm_year + 1900, ct.tm_mon + 1, ct.tm_mday);
    nvs_iterator_t it = NULL;
    esp_err_t res = nvs_entry_find(NVS_DEFAULT_PART_NAME, "buslog", NVS_TYPE_BLOB, &it);
    while (res == ESP_OK && it) {
        nvs_entry_info_t info;
        nvs_entry_info(it, &info);
        if (strncmp(info.key, "d", 1) == 0 && strcmp(info.key, cutoff) < 0)
            nvs_erase_key(log_nvs, info.key);
        res = nvs_entry_next(&it);
    }
    nvs_release_iterator(it);
    nvs_commit(log_nvs);
}

// ---- arrival logging (NVS, one blob per day) ----
// events are BUFFERED in RAM and flushed as one blob rewrite per minute:
// the old per-event rewrite churned ~600 × 2 KB rewrites a day, fragmenting
// the NVS pages until the growing blob no longer fit a contiguous run —
// small writes (health markers) kept succeeding while the day blob failed,
// truncating whole days on a board that never rebooted (boots=0, fetch-ok
// all day: the partition was healthy, the allocation pattern was not).
static uint8_t log_pend[LOG_DAY_BYTES];
static size_t log_pend_len;
static int log_pend_day;   // yyyymmdd of the buffered events: a flush after
                           // midnight must write to the EVENTS' day, not now's

static void log_flush(void) {
    if (!log_nvs || log_pend_len == 0) return;
    char key[16];
    snprintf(key, sizeof(key), "d%08d", log_pend_day);
    uint8_t blob[LOG_DAY_BYTES];
    size_t len = sizeof(blob);
    if (nvs_get_blob(log_nvs, key, blob, &len) != ESP_OK) len = 0;
    if (len + log_pend_len > sizeof(blob)) {
        log_full = 1;               // day full: drop the overflow
        log_pend_len = 0;
        return;
    }
    memcpy(blob + len, log_pend, log_pend_len);
    len += log_pend_len;
    if (nvs_set_blob(log_nvs, key, blob, len) != ESP_OK) {
        log_prune();                // free old days and retry once
        if (nvs_set_blob(log_nvs, key, blob, len) != ESP_OK) {
            log_full = 1;
            return;                 // keep the buffer: retried next flush
        }
    }
    nvs_commit(log_nvs);
    log_pend_len = 0;
    log_full = 0;
}

static void log_arrival(int route_idx, time_t arrival_ts, int type) {
    if (!log_nvs) return;
    struct tm t;
    localtime_r(&arrival_ts, &t);
    int minute = t.tm_hour * 60 + t.tm_min;
    int ev_day = (t.tm_year + 1900) * 10000 + (t.tm_mon + 1) * 100 + t.tm_mday;
    // bit 15 flags a public holiday (learner/analysis bucket these days
    // separately without needing an external calendar)
    uint16_t ev = (uint16_t)((type << 14) | (route_idx << 11) | (minute & 0x7FF));
    if (is_holiday(arrival_ts)) ev |= (1 << 15);
    if (log_pend_len > 0 && log_pend_day != ev_day) log_flush();
    if (log_pend_len == 0)
        log_pend_day = ev_day;
    if (log_pend_len + 2 > sizeof(log_pend)) log_flush();
    if (log_pend_len == 0)
        log_pend_day = ev_day;
    log_pend[log_pend_len++] = ev & 0xFF;
    log_pend[log_pend_len++] = ev >> 8;
    ESP_LOGI(TAG, "logged arrival: route %d at %02d:%02d (%s)",
             ROWS[route_idx].number, minute / 60, minute % 60,
             type ? "confirmed" : "predicted");
}

// ---- wifi ----
static void wifi_init(void) {
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    wifi_config_t wc = {
        .sta = { .ssid = WIFI_SSID, .password = WIFI_PASS },
    };
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_connect();
    int tries = 0;
    while (tries++ < 60) {
        esp_netif_ip_info_t ip;
        esp_netif_get_ip_info(esp_netif_get_handle_from_ifkey("WIFI_STA_DEF"), &ip);
        if (ip.ip.addr != 0) {
            ESP_LOGI(TAG, "WiFi connected, IP: " IPSTR, IP2STR(&ip.ip));
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    ESP_LOGW(TAG, "WiFi connect timeout");
}

// ---- UI (Concept A: Gyeonggi Transit Modern) ----
static lv_obj_t* make_box(lv_obj_t* parent, int x, int y, int w, int h,
                          uint32_t bg, int border_w, uint32_t border_col, int radius) {
    lv_obj_t* o = lv_obj_create(parent);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_set_style_bg_color(o, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(o, border_w, 0);
    if (border_w > 0)
        lv_obj_set_style_border_color(o, lv_color_hex(border_col), 0);
    lv_obj_set_style_radius(o, radius, 0);
    lv_obj_set_style_shadow_width(o, 0, 0);
    lv_obj_set_style_outline_width(o, 0, 0);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    return o;
}

static void set_text_cached(lv_obj_t* lbl, const char* txt) {
    const char* cur = lv_label_get_text(lbl);
    if (!cur || strcmp(cur, txt) != 0)
        lv_label_set_text(lbl, txt);
}

static void set_fg_cached(lv_obj_t* lbl, uint32_t hex, uint32_t* cache) {
    if (*cache != hex) {
        *cache = hex;
        lv_obj_set_style_text_color(lbl, lv_color_hex(hex), 0);
    }
}

static void set_bg_cached(lv_obj_t* box, uint32_t hex, uint32_t* cache) {
    if (*cache != hex) {
        *cache = hex;
        lv_obj_set_style_bg_color(box, lv_color_hex(hex), 0);
    }
}

static void set_bd_cached(lv_obj_t* box, uint32_t hex, uint32_t* cache) {
    if (*cache != hex) {
        *cache = hex;
        lv_obj_set_style_border_color(box, lv_color_hex(hex), 0);
    }
}

static void update_approach_bar(int i, int mode, int rem_s) {
    int w = 0;
    uint32_t col = 0x182030;
    if (mode == 3) {
        w = BAR_TRACK_W;
        col = 0x22C55E;
    } else if (mode == 1) {
        int c = rem_s < 0 ? 0 : (rem_s > 600 ? 600 : rem_s);
        w = 14 + (600 - c) * (BAR_TRACK_W - 14) / 600;
        col = rem_s <= 120 ? 0x34D399 : (rem_s <= 300 ? 0xFBBF24 : 0x38BDF8);
    } else if (mode == 2) {
        int c = rem_s < 0 ? 0 : (rem_s > 1800 ? 1800 : rem_s);
        w = 12 + (1800 - c) * (BAR_TRACK_W - 12) / 1800;
        col = 0x2563EB;
    }
    bar_mode_c[i] = mode;
    if (bar_w_c[i] != w) {
        bar_w_c[i] = w;
        lv_obj_set_width(bar_fills[i], w);
    }
    if (w > 0)
        set_bg_cached(bar_fills[i], col, &bar_col_c[i]);
}

static int show_seats(int route_no);

static void ui_build(void) {
    lv_obj_t* scr = lv_scr_act();
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x090C12), 0);
    env.temp = -99;

    for (int i = 0; i < N_ROWS; i++) {
        rows[i].disp = -1;
        rows[i].anim = 0;
        rows[i].shown = -999;
        rows[i].arrtime2 = -1;
        rows[i].seats = -1;
        rows[i].veh = -1;
        rows[i].veh_logged = -1;
        rows[i].veh_confirmed = -1;
        rows[i].pend_veh = -1;
        rows[i].rel_veh = -1;
        bar_w_c[i] = -1;
    }  // snap on first live sighting

    // Always-on 2-tier header (66px): Stop + Cadence/Status pill + Clock on row 1,
    // PM10 + PM2.5 + Weather pills on row 2 (no 10s blinking rotation)
    lv_obj_t* hdr = make_box(scr, 0, 0, 320, 65, 0x101521, 0, 0, 0);
    make_box(scr, 0, 65, 320, 1, 0x1E2738, 0, 0, 0);

    hdr_label = lv_label_create(hdr);
    lv_obj_set_style_text_color(hdr_label, lv_color_hex(0xE2E8F0), 0);
    lv_obj_set_style_text_font(hdr_label, &lv_font_montserrat_16, 0);
    lv_label_set_text(hdr_label, STOP_LABEL);
    lv_obj_set_pos(hdr_label, 10, 8);

    cad_bg_c = 0x132C24;
    cad_fg_c = 0x34D399;
    cad_pill = make_box(hdr, 116, 7, 56, 20, cad_bg_c, 0, 0, 4);
    cad_label = lv_label_create(cad_pill);
    lv_obj_set_style_text_font(cad_label, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(cad_label, lv_color_hex(cad_fg_c), 0);
    lv_obj_set_width(cad_label, 56);
    lv_obj_set_style_text_align(cad_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(cad_label, 0, 3);
    lv_label_set_text(cad_label, "--");

    clock_label = lv_label_create(hdr);
    lv_obj_set_style_text_color(clock_label, lv_color_hex(0xF8FAFC), 0);
    lv_obj_set_style_text_font(clock_label, &lv_font_montserrat_22, 0);
    lv_obj_set_pos(clock_label, 214, 5);
    lv_obj_set_width(clock_label, 96);
    lv_obj_set_style_text_align(clock_label, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_text(clock_label, "");

    lv_obj_t* pm10_pill = make_box(hdr, 10, 37, 94, 21, 0x182030, 0, 0, 4);
    lv_obj_t* pm10_lbl = lv_label_create(pm10_pill);
    lv_obj_set_style_text_font(pm10_lbl, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(pm10_lbl, lv_color_hex(0x94A3B8), 0);
    lv_obj_set_pos(pm10_lbl, 6, 3);
    lv_label_set_text(pm10_lbl, "PM10");
    pm10_val_label = lv_label_create(pm10_pill);
    lv_obj_set_style_text_font(pm10_val_label, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(pm10_val_label, lv_color_hex(0x64748B), 0);
    lv_obj_set_width(pm10_val_label, 42);
    lv_obj_set_style_text_align(pm10_val_label, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_pos(pm10_val_label, 46, 3);
    lv_label_set_text(pm10_val_label, "-");

    lv_obj_t* pm25_pill = make_box(hdr, 109, 37, 100, 21, 0x182030, 0, 0, 4);
    lv_obj_t* pm25_lbl = lv_label_create(pm25_pill);
    lv_obj_set_style_text_font(pm25_lbl, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(pm25_lbl, lv_color_hex(0x94A3B8), 0);
    lv_obj_set_pos(pm25_lbl, 6, 3);
    lv_label_set_text(pm25_lbl, "PM2.5");
    pm25_val_label = lv_label_create(pm25_pill);
    lv_obj_set_style_text_font(pm25_val_label, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(pm25_val_label, lv_color_hex(0x64748B), 0);
    lv_obj_set_width(pm25_val_label, 42);
    lv_obj_set_style_text_align(pm25_val_label, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_pos(pm25_val_label, 52, 3);
    lv_label_set_text(pm25_val_label, "-");

    lv_obj_t* wx_pill = make_box(hdr, 214, 37, 96, 21, 0x182030, 0, 0, 4);
    wx_temp_label = lv_label_create(wx_pill);
    lv_obj_set_style_text_font(wx_temp_label, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(wx_temp_label, lv_color_hex(0x64748B), 0);
    lv_obj_set_pos(wx_temp_label, 6, 3);
    lv_label_set_text(wx_temp_label, "--C");
    wx_cond_label = lv_label_create(wx_pill);
    lv_obj_set_style_text_font(wx_cond_label, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(wx_cond_label, lv_color_hex(0x64748B), 0);
    lv_obj_set_width(wx_cond_label, 48);
    lv_obj_set_style_text_align(wx_cond_label, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_pos(wx_cond_label, 42, 3);
    lv_label_set_text(wx_cond_label, "--");

    for (int i = 0; i < N_ROWS; i++) {
        int y = 72 + i * 57;
        int is_exp = show_seats(ROWS[i].number);

        card_bg_c[i] = 0x111622;
        card_bd_c[i] = 0x1D2536;
        row_cards[i] = make_box(scr, 8, y, 304, 53, card_bg_c[i], 1, card_bd_c[i], 7);

        // Korean transit color pill: Red (광역/직행 Express) vs Green (시내 City)
        uint32_t pill_col = is_exp ? 0xD63336 : 0x11996E;
        route_pills[i] = make_box(row_cards[i], 6, 5, 64, 25, pill_col, 0, 0, 4);

        route_labels[i] = lv_label_create(route_pills[i]);
        lv_obj_set_style_text_color(route_labels[i], lv_color_white(), 0);
        lv_obj_set_style_text_font(route_labels[i], &lv_font_montserrat_18, 0);
        lv_obj_set_width(route_labels[i], 64);
        lv_obj_set_style_text_align(route_labels[i], LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_pos(route_labels[i], 0, 2);
        char no[8];
        snprintf(no, sizeof(no), "%d", ROWS[i].number);
        lv_label_set_text(route_labels[i], no);

        seat_col_c[i] = 0x64748B;
        seats_labels[i] = lv_label_create(row_cards[i]);
        lv_obj_set_style_text_color(seats_labels[i], lv_color_hex(seat_col_c[i]), 0);
        lv_obj_set_style_text_font(seats_labels[i], &lv_font_montserrat_10, 0);
        lv_obj_set_width(seats_labels[i], 72);
        lv_obj_set_style_text_align(seats_labels[i], LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_pos(seats_labels[i], 2, 32);
        lv_label_set_text(seats_labels[i], is_exp ? "EXPRESS" : "CITY");

        // Primary countdown (uses tabular lv_font_mono28 exclusively with its verified glyph set)
        t1_col_c[i] = 0xFFFFFF;
        time1_labels[i] = lv_label_create(row_cards[i]);
        lv_obj_set_style_text_color(time1_labels[i], lv_color_white(), 0);
        lv_obj_set_style_text_font(time1_labels[i], &lv_font_mono28, 0);
        lv_obj_set_width(time1_labels[i], 217);
        lv_obj_set_style_text_align(time1_labels[i], LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_pos(time1_labels[i], 76, 3);
        lv_label_set_text(time1_labels[i], "--");

        // Explicit source & slot-tightness badge (LIVE / LRN 88% / SCHED / SILENT)
        badge_bg_c[i] = 0x161B26;
        badge_fg_c[i] = 0x525C70;
        badge_boxes[i] = make_box(row_cards[i], 78, 29, 68, 15, badge_bg_c[i], 0, 0, 4);
        badge_labels[i] = lv_label_create(badge_boxes[i]);
        lv_obj_set_style_text_font(badge_labels[i], &lv_font_montserrat_10, 0);
        lv_obj_set_style_text_color(badge_labels[i], lv_color_hex(badge_fg_c[i]), 0);
        lv_obj_set_width(badge_labels[i], 68);
        lv_obj_set_style_text_align(badge_labels[i], LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_pos(badge_labels[i], 0, 2);
        lv_label_set_text(badge_labels[i], "SILENT");

        t2_col_c[i] = 0x8A95A8;
        time2_labels[i] = lv_label_create(row_cards[i]);
        lv_obj_set_style_text_color(time2_labels[i], lv_color_hex(t2_col_c[i]), 0);
        lv_obj_set_style_text_font(time2_labels[i], &lv_font_montserrat_12, 0);
        lv_obj_set_width(time2_labels[i], 143);
        lv_obj_set_style_text_align(time2_labels[i], LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_pos(time2_labels[i], 150, 29);
        lv_label_set_text(time2_labels[i], "");

        // 3px flat approach progress bar (inset clear of 7px corners -> zero clip-mask cost)
        bar_tracks[i] = make_box(row_cards[i], 6, 46, BAR_TRACK_W, 3, 0x182030, 0, 0, 0);
        bar_col_c[i] = 0x38BDF8;
        bar_fills[i] = make_box(bar_tracks[i], 0, 0, 0, 3, bar_col_c[i], 0, 0, 0);
    }
}

static int now_hm(void) {
    time_t now = kst_now();
    struct tm t;
    localtime_r(&now, &t);
    return t.tm_hour * 60 + t.tm_min;
}

static int weekday_p(void) {
    time_t now = kst_now();
    struct tm t;
    localtime_r(&now, &t);
    return (t.tm_wday >= 1 && t.tm_wday <= 5);
}

// ---- public holidays (한국천문연구원 특일정보, data.go.kr service B090041) ----
// Fetched via getRestDeInfo (공휴일: includes 대체공휴일 and 임시공휴일
// published late), current+next month, cached in NVS.
#define HOLIDAY_REFRESH_SECS 86400
#define HOLIDAY_NVS_NS       "holiday"
#define HOLIDAY_NVS_KEY      "days"
static int holi_days[64];
static int holi_n;
static time_t holi_next;

static void holiday_save(void) {
    nvs_handle_t h;
    if (nvs_open(HOLIDAY_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, HOLIDAY_NVS_KEY, holi_days, holi_n * sizeof(int));
        nvs_commit(h);
        nvs_close(h);
    }
}

static void holiday_load(void) {
    nvs_handle_t h;
    if (nvs_open(HOLIDAY_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(holi_days);
        if (nvs_get_blob(h, HOLIDAY_NVS_KEY, holi_days, &len) == ESP_OK)
            holi_n = len / sizeof(int);
        nvs_close(h);
    }
}

static void fetch_holidays(void) {
    int tmp_days[64];
    int tmp_n = 0;
    int ok_months = 0;
    time_t now = kst_now();
    for (int m = 0; m < 2; m++) {  // current + next month
        struct tm tm;
        localtime_r(&now, &tm);
        tm.tm_mon += m;
        tm.tm_mday = 1;
        mktime(&tm);
        char url[512];
        snprintf(url, sizeof(url),
                 "https://apis.data.go.kr/B090041/openapi/service/SpcdeInfoService/"
                 "getRestDeInfo?serviceKey=%s&solYear=%04d&solMonth=%02d"
                 "&numOfRows=50&pageNo=1&_type=json",
                 API_KEY, tm.tm_year + 1900, tm.tm_mon + 1);
        if (!http_get(url)) continue;
        const char* hdr = strstr(g_body, "\"header\"");
        if (!hdr || item_num(hdr, g_body + g_body_len, "resultCode") != 0) continue;
        ok_months++;
        const char* p = g_body;
        while (p && (p = strchr(p, '{')) && tmp_n < 64) {
            const char* e = strchr(p + 1, '}');
            if (!e) break;
            char ish[4];
            if (item_str(p, e, "isHoliday", ish, sizeof(ish)) && strcmp(ish, "Y") == 0) {
                long ld = item_num(p, e, "locdate");
                if (ld >= 20250101) {
                    int dup = 0;
                    for (int i = 0; i < tmp_n; i++)
                        if (tmp_days[i] == ld) dup = 1;
                    if (!dup) tmp_days[tmp_n++] = (int)ld;
                }
            }
            p = e + 1;
        }
    }
    if (ok_months == 2) {
        if (tmp_n > 1)
            qsort(tmp_days, tmp_n, sizeof(int), cmp_int);
        bsp_display_lock(0);
        memcpy(holi_days, tmp_days, tmp_n * sizeof(int));
        holi_n = tmp_n;
        bsp_display_unlock();
        holiday_save();
        ESP_LOGI(TAG, "holidays: %d dates loaded (this+next month)", holi_n);
    } else {
        ESP_LOGW(TAG, "holidays: fetch failed (keeping %d cached dates)", holi_n);
    }
}

static int is_holiday(time_t t) {
    struct tm tm;
    localtime_r(&t, &tm);
    int d = (tm.tm_year + 1900) * 10000 + (tm.tm_mon + 1) * 100 + tm.tm_mday;
    for (int i = 0; i < holi_n; i++)
        if (holi_days[i] == d) return 1;
    return 0;
}

// "weekend" = Saturday, Sunday, or a public holiday (incl. 대체/임시)
static int weekend_p(void) {
    time_t now = kst_now();
    struct tm t;
    localtime_r(&now, &t);
    if (t.tm_wday == 0 || t.tm_wday == 6) return 1;
    return is_holiday(now);
}

// ---- learned schedule: rebuild rings from the buslog at boot ----
static int learner_daytype_now(void) {
    return weekend_p() ? LEARNER_DT_WEEKEND : LEARNER_DT_WEEKDAY;
}

// learn the confirmed arrivals of one buslog day blob.
// Buffers are PSRAM: the boot task stack is only ~8KB and a day's arrival
// matrix (7 routes x LEARN_RAW_MAX) does not fit on it.
static void learner_absorb_day(const char* key, const uint8_t* blob, size_t len,
                               int skip_today) {
    if (!learners || !learn_conf || !learn_confn) return;
    time_t now = kst_now();
    struct tm tmt;
    localtime_r(&now, &tmt);
    char today[16];
    snprintf(today, sizeof(today), "d%04d%02d%02d",
             tmt.tm_year + 1900, tmt.tm_mon + 1, tmt.tm_mday);
    if (skip_today && strcmp(key, today) == 0) return;

    int hol = 0;
    for (int r = 0; r < N_ROWS; r++) learn_confn[r] = 0;
    for (size_t i = 0; i + 1 < len; i += 2) {
        uint16_t ev = blob[i] | (blob[i + 1] << 8);
        if (ev & 0x8000) hol = 1;
        if (ev & 0x4000) {  /* confirmed arrival */
            int r = (ev >> 11) & 0x7;
            int mm = ev & 0x7FF;
            if (r < N_ROWS && learn_confn[r] < LEARN_RAW_MAX)
                learn_conf[r * LEARN_RAW_MAX + learn_confn[r]++] = mm;
        }
    }
    int y, m, d;
    if (sscanf(key, "d%04d%02d%02d", &y, &m, &d) != 3) return;
    int dt = LEARNER_DT_WEEKEND;
    if (!hol) {
        struct tm dtm = {0};
        dtm.tm_year = y - 1900;
        dtm.tm_mon = m - 1;
        dtm.tm_mday = d;
        mktime(&dtm);
        if (dtm.tm_wday >= 1 && dtm.tm_wday <= 5) dt = LEARNER_DT_WEEKDAY;
    }
    for (int r = 0; r < N_ROWS; r++)
        if (learn_confn[r] > 0)
            learner_learn_day(&learners[r], dt, &learn_conf[r * LEARN_RAW_MAX],
                              learn_confn[r]);
}

static void learner_rebuild(void) {
    if (!learners || !learn_conf || !learn_confn || !log_nvs) return;
    bsp_display_lock(0);
    learner_ready = 0;
    for (int i = 0; i < N_ROWS; i++) learner_init(&learners[i], ROWS[i].number);
    bsp_display_unlock();

    time_t now = kst_now();
    struct tm tmt;
    localtime_r(&now, &tmt);
    int today = (tmt.tm_year + 1900) * 10000 + (tmt.tm_mon + 1) * 100 + tmt.tm_mday;

    // collect and sort day keys chronologically: NVS iteration follows flash
    // page order, which scrambles after page compaction/GC and would feed old
    // days into the 10-day FIFO ring out of order
    static int day_keys[256];
    int n_keys = 0;
    nvs_iterator_t it = NULL;
    esp_err_t res = nvs_entry_find(NVS_DEFAULT_PART_NAME, "buslog", NVS_TYPE_BLOB, &it);
    while (res == ESP_OK && it) {
        nvs_entry_info_t info;
        nvs_entry_info(it, &info);
        int ymd = 0;
        if (info.key[0] == 'd' && strlen(info.key) == 9 &&
            sscanf(info.key + 1, "%8d", &ymd) == 1 && ymd < today &&
            n_keys < 256) {
            day_keys[n_keys++] = ymd;
        }
        res = nvs_entry_next(&it);
    }
    nvs_release_iterator(it);
    if (n_keys > 1)
        qsort(day_keys, n_keys, sizeof(int), cmp_int);

    for (int i = 0; i < n_keys; i++) {
        if (i > 0 && day_keys[i] == day_keys[i - 1]) continue;
        char key[16];
        snprintf(key, sizeof(key), "d%08d", day_keys[i]);
        static uint8_t blob[LOG_DAY_BYTES];
        size_t len = sizeof(blob);
        if (nvs_get_blob(log_nvs, key, blob, &len) == ESP_OK && len >= 2)
            learner_absorb_day(key, blob, len, 0);
    }

    time_t yts = now - 86400;
    struct tm ytm;
    localtime_r(&yts, &ytm);
    int yday = (ytm.tm_year + 1900) * 10000 + (ytm.tm_mon + 1) * 100 + ytm.tm_mday;
    bsp_display_lock(0);
    learner_last_day = yday;
    learner_ready = 1;
    bsp_display_unlock();
    ESP_LOGI(TAG, "learner: rings rebuilt from %d sorted days (through %d)", n_keys, yday);
}

// at the night transition, the completed day is flushed and learned once
static void learner_learn_today(void) {
    if (!learner_ready || !log_nvs) return;
    log_flush();   // persist any buffered evening events before reading the day blob

    time_t now = kst_now();
    struct tm tmt;
    localtime_r(&now, &tmt);
    // before noon (00:00..04:50 pre-wake window), yesterday is the completed
    // day; in the evening night window (>=20:00), today just completed
    time_t target_ts = (tmt.tm_hour >= 12) ? now : (now - 86400);
    struct tm dtm;
    localtime_r(&target_ts, &dtm);
    int day = (dtm.tm_year + 1900) * 10000 + (dtm.tm_mon + 1) * 100 + dtm.tm_mday;
    if (day <= learner_last_day) return;

    char key[16];
    snprintf(key, sizeof(key), "d%08d", day);
    static uint8_t blob[LOG_DAY_BYTES];
    size_t len = sizeof(blob);
    if (nvs_get_blob(log_nvs, key, blob, &len) == ESP_OK && len >= 2) {
        bsp_display_lock(0);
        learner_absorb_day(key, blob, len, 0);
        bsp_display_unlock();
    }
    learner_last_day = day;
    ESP_LOGI(TAG, "learner: learned day %d", day);
}

// learned next arrivals after now (minutes of day). Returns 1 if available.
// q1/q2 receive each slot's own tightness quality (the display gates claims
// per slot — a loose slot withholds itself even on a tight route).
static int learner_next_now(int r, int* next1, int* next2, double* q1, double* q2) {
    if (!learner_ready) return 0;
    time_t now = kst_now();
    struct tm t;
    localtime_r(&now, &t);
    int hm = t.tm_hour * 60 + t.tm_min;
    int drift_m = corridor_offset_secs(r, now) / 60;
    int query_hm = hm - drift_m;
    if (query_hm < 0) query_hm = 0;
    if (query_hm > 1439) query_hm = 1439;
    int dt = learner_daytype_now();
    int ok = learner_next(&learners[r], dt, query_hm, next1, next2);
    if (ok) {
        *q1 = learner_slot_quality(&learners[r], dt, *next1);
        *q2 = (*next2 > 0) ? learner_slot_quality(&learners[r], dt, *next2) : 0;
    }
    return ok;
}

static double learner_conf_now(int r) {
    if (!learner_ready) return 0;
    return learner_confidence(&learners[r], learner_daytype_now());
}

// route confidence passes if EITHER the full-day route average OR the local
// +-90m window around slot_med clears threshold (so noisy evenings never block
// a tight morning commuter slot)
static int learner_route_ok(int r, int slot_med, double thresh) {
    if (!learner_ready || slot_med <= 0) return 0;
    if (learner_conf_now(r) >= thresh) return 1;
    return learner_local_confidence(&learners[r], learner_daytype_now(), slot_med) >= thresh;
}

// per-route live-silence "--" gate: routes near their origin (to_stop=8m like
// 73/4103/9507) often stay in WAIT until ~3-4m out, while 15-20m corridor
// routes are visible earlier. Scales 20s per ride-minute, clamped to 3m..5m.
static int silence_gate_secs(int i) {
    if (!ROWS[i].has_sched) return LEARNED_FILL_MIN_SECS;
    int s = ROWS[i].to_stop * 20;
    if (s < 180) s = 180;
    if (s > LEARNED_FILL_MIN_SECS) s = LEARNED_FILL_MIN_SECS;
    return s;
}

// seats only make sense on the express routes (직행좌석/광역)
static int show_seats(int route_no) {
    return route_no == 4103 || route_no == 9409 || route_no == 9507;
}

// any bus within CLOSE_WIN_SECS of the stop → burst-cadence so the
// ARRIVING state is confirmed (or corrected) within ~30s
static int any_close_bus(void) {
    time_t now = kst_now();
    for (int i = 0; i < N_ROWS; i++) {
        if (rows[i].has_arrival &&
            rows[i].arrtime - (int)(now - rows[i].fetched) <= CLOSE_WIN_SECS)
            return 1;
    }
    return 0;
}

// a confirm decision is in flight (a vanished close bus awaiting the
// silence timer or the jump persistence poll): poll faster so the decision
// lands promptly. Bounded: the states resolve in 1-2 polls, so this adds
// roughly one poll per pass (~+40 calls/day) — inside the quota budget.
static int confirm_in_flight(void) {
    for (int i = 0; i < N_ROWS; i++)
        if (rows[i].confirm_pending || rows[i].jump_pending) return 1;
    return 0;
}

// weekday rush window (also drives the commute-headway selection)
static int is_peak_now(void) {
    time_t now = kst_now();
    struct tm t;
    localtime_r(&now, &t);
    if (weekend_p()) return 0;
    return (t.tm_hour >= CAD_RUSH_START && t.tm_hour < CAD_RUSH_END);
}

// every configured route past its last bus → nothing left to query
// until tomorrow morning (event-based night mode; saves quota on late
// evenings beyond the time-based window)
static int all_done_now(void) {
    int hm = now_hm();
    for (int i = 0; i < N_ROWS; i++) {
        if (!ROWS[i].has_sched) return 0;  // can't know → keep polling
        if (hm <= ROWS[i].last_hm + ROWS[i].to_stop) return 0;
    }
    return 1;
}

// earliest first-bus arrival at the stop (minutes since midnight), -1 unknown
static int first_arrival_min(void) {
    int best = -1;
    for (int i = 0; i < N_ROWS; i++) {
        if (!ROWS[i].has_sched) continue;
        int at = ROWS[i].first_hm + ROWS[i].to_stop;
        if (best < 0 || at < best) best = at;
    }
    return best;
}

// current polling cadence in seconds, or -1 outside the polling window
// (night: schedule-only display, no API calls, lights out). Wakes ~30 min
// before the earliest first bus and dynamically paces off-rush polling against
// DAILY_CALL_TARGET (900/1000) so surplus evening budget polls faster without
// ever hitting data.go.kr's 1000-call daily wall.
static int cadence_now(void) {
    time_t now = kst_now();
    struct tm t;
    localtime_r(&now, &t);
    int h = t.tm_hour;
    int hm = h * 60 + t.tm_min;
    int first = first_arrival_min();
    int wake_min = (first >= 0) ? first - WAKE_MINS : CAD_START_HOUR * 60;
    if (hm < wake_min || h >= CAD_NIGHT_END)
        return -1;
    if (all_done_now())
        return -1;
    if (any_close_bus() && api_calls_today < 960)
        return CLOSE_REFRESH;
    if (confirm_in_flight() && api_calls_today < 950)
        return CONFIRM_REFRESH;
    if (!weekend_p() && h >= CAD_RUSH_START && h < CAD_RUSH_END && api_calls_today < 920)
        return CAD_RUSH_SECS;

    int base = (h >= CAD_EVE_START) ? CAD_EVE_SECS
             : (h < CAD_RUSH_START ? CAD_MORN_SECS : CAD_DAY_SECS);
    int end_min = CAD_NIGHT_END * 60;
    int rem_secs = end_min * 60 - (hm * 60 + t.tm_sec);
    int rem_calls = DAILY_CALL_TARGET - api_calls_today;
    if (rem_calls <= 25)
        return 240;   // preserve emergency reserve through service end
    if (rem_secs > 0) {
        int paced = rem_secs / rem_calls;
        if (paced < 60) paced = 60;
        if (paced > 240) paced = 240;
        // blend smoothly toward the quota-optimal glidepath
        base = (base + paced) / 2;
    }
    return base;
}

// air quality grade colors (Korea standard): 좋음 blue, 보통 green,
// 나쁨 orange, 매우나쁨 red
static uint32_t pm10_hex(int v) {
    if (v <= 0) return 0x64748B;
    if (v <= 30) return 0x38BDF8;
    if (v <= 80) return 0x34D399;
    if (v <= 150) return 0xFF7A00;
    return 0xFF5252;
}

static uint32_t pm25_hex(int v) {
    if (v <= 0) return 0x64748B;
    if (v <= 15) return 0x38BDF8;
    if (v <= 35) return 0x34D399;
    if (v <= 75) return 0xFF7A00;
    return 0xFF5252;
}

static uint32_t wx_hex(int cond) {
    if (cond == 0) return 0xFFD400;      // SUN
    if (cond == 1) return 0xC0C4CC;      // CLD
    if (cond == 2) return 0xC0C4CC;      // OVC
    if (cond == 3) return 0x66B2FF;      // RAIN
    if (cond == 4) return 0xE6E9EF;      // SNOW
    return 0x94A3B8;                     // SHWR / unknown
}

static void set_row_style(int i, uint32_t card_bg, uint32_t card_bd,
                          const char* badge_txt, uint32_t badge_bg, uint32_t badge_fg) {
    set_bg_cached(row_cards[i], card_bg, &card_bg_c[i]);
    set_bd_cached(row_cards[i], card_bd, &card_bd_c[i]);
    set_bg_cached(badge_boxes[i], badge_bg, &badge_bg_c[i]);
    set_fg_cached(badge_labels[i], badge_fg, &badge_fg_c[i]);
    set_text_cached(badge_labels[i], badge_txt);
}

// subtext line: seats caption under pill + second-bus "next +Xm" — also shown
// during ARRIVING/JUST LEFT so the next bus stays visible while the row
// acknowledges the one that just left.
// The feed's second-bus slot occasionally holds a distant bus after losing
// track of intermediate vehicles (observed 267m on a 16m-headway route).
// A second bus beyond ~3x the current headway, or past the service end,
// is not plausible — treat it as "feed has no second bus" and fall back
// to the learned estimate.
static int second_plausible(int i, int rem_s) {
    const row_cfg_t* rc = &ROWS[i];
    if (!rc->has_sched) return rem_s <= 90 * 60;
    int we = weekend_p();
    int hw = we ? rc->hw_weekend : (is_peak_now() ? rc->hw_commute : rc->hw_weekday);
    int last_at_stop = rc->last_hm + rc->to_stop;
    if (now_hm() + (rem_s + 59) / 60 > last_at_stop + 15) return 0;
    return rem_s <= 3 * hw * 60;
}

static void set_subtext(int i, time_t now) {
    char seat_txt[20];
    uint32_t seat_hex = 0x64748B;
    if (show_seats(ROWS[i].number)) {
        if (rows[i].seats >= 0 && now - rows[i].fetched < 240) {
            snprintf(seat_txt, sizeof(seat_txt),
                     rows[i].seats == 1 ? "1 SEAT" : "%d SEATS", rows[i].seats);
            seat_hex = (rows[i].seats <= 6) ? 0xFF9E66 : 0x94A3B8;
        } else {
            strcpy(seat_txt, "EXPRESS");
        }
    } else {
        strcpy(seat_txt, "CITY");
    }
    set_fg_cached(seats_labels[i], seat_hex, &seat_col_c[i]);
    set_text_cached(seats_labels[i], seat_txt);

    // next-bus estimate: a live plausible second bus wins (slate); otherwise
    // fall through to the learned next2 (even if arrtime2 persisted from a
    // recently-dropped live poll or failed second_plausible)
    char sub[32] = "";
    int l1 = -1, l2 = -1;
    double q1 = 0, q2 = 0;
    int hm = now_hm();
    uint32_t sub_hex = 0x8A95A8;
    if (rows[i].has_arrival && now - rows[i].fetched < 240) {
        int rem1 = rows[i].arrtime - (int)(now - rows[i].fetched);
        if (rem1 < 0) rem1 = 0;
        if (rows[i].arrived_at &&
            now < rows[i].arrived_at + ARRIVING_SHOW_SECS + JUST_LEFT_SHOW_SECS &&
            rem1 >= 120 && second_plausible(i, rem1)) {
            // while ARRIVING/JUST LEFT acknowledges the departed bus, a newly
            // rolled live bus is the upcoming bus to show in subtext
            snprintf(sub, sizeof(sub), "next +%dm", (rem1 + 59) / 60);
        } else if (rows[i].arrtime2 >= 0) {
            int rem2 = rows[i].arrtime2 - (int)(now - rows[i].fetched);
            if (rem2 >= rem1 + 90 && second_plausible(i, rem2))
                snprintf(sub, sizeof(sub), "next +%dm", (rem2 + 59) / 60);
        }
    }
    if (sub[0] == 0 && learner_next_now(i, &l1, &l2, &q1, &q2)) {
        int drift_m = corridor_offset_secs(i, now) / 60;
        int cand = l2;
        double qcand = q2;
        int min_hm = hm + 1;
        if ((rows[i].has_arrival || rows[i].zombie) && !rows[i].arrived_at) {
            int rem1 = (rows[i].has_arrival ? rows[i].arrtime : rows[i].last_eta)
                       - (int)(now - rows[i].fetched);
            if (rem1 < 0) rem1 = 0;
            int live_hm = hm + (rem1 + 30) / 60;
            if (l1 > 0 && l1 + drift_m >= live_hm + 6) {
                cand = l1;
                qcand = q1;
            }
            if (live_hm + 4 > min_hm) min_hm = live_hm + 4;
        }
        int cand_adj = (cand > 0) ? (cand + drift_m) : -1;
        int dt = learner_daytype_now();
        if (cand > 0 && cand_adj >= min_hm && cand_adj - hm <= LEARNED_SUBTEXT_MAX_MIN) {
            if (learner_route_ok(i, cand, LEARNED_SUBTEXT_CONF) &&
                qcand >= LEARNED_SLOT_CONF) {
                snprintf(sub, sizeof(sub), "next +%dm", cand_adj - hm);
                sub_hex = 0x60A5FA;
            } else if (learner_ready &&
                       (qcand >= 0.33 || learner_slot_support(&learners[i], dt, cand))) {
                // established recurring slot whose evening variance exceeds +-3m:
                // show with '~' approximate prefix rather than hiding as 'next --'
                snprintf(sub, sizeof(sub), "next ~%dm", cand_adj - hm);
                sub_hex = 0x5B8BD0;
            }
        } else if (cand <= 0 && l1 > 0 && !(rows[i].has_arrival || rows[i].zombie) &&
                   ROWS[i].has_sched &&
                   l1 >= ROWS[i].last_hm + ROWS[i].to_stop - 90) {
            // l1 is the final learned departure of the night: say so explicitly
            strcpy(sub, "last bus");
            sub_hex = 0x64748B;
        }
    }
    // "next --" only when the main is NOT live (same has_arrival/zombie
    // condition that renders the live main number): an empty second-bus slot
    // next to a live arrival is just "the feed reported one bus".
    if (sub[0] == 0 && !(rows[i].has_arrival || rows[i].zombie)) {
        strcpy(sub, "next --");
        sub_hex = 0x4B5466;
    }
    set_fg_cached(time2_labels[i], sub_hex, &t2_col_c[i]);
    set_text_cached(time2_labels[i], sub);
}

// rough sunrise/sunset (KST, lat ~37.5N) — accurate to ~±15 min, plenty for
// labeling SUN vs CLEAR on a clear day; no API or config needed
#define SOLAR_NOON_MIN (12 * 60 + 20)
static void solar_times(int doy, int* rise_min, int* set_min) {
    double decl = 23.45 * sin(2.0 * 3.141592653589793 * (284 + doy) / 365.0);
    double lat = 37.4 * 3.141592653589793 / 180.0;
    double cosha = -tan(lat) * tan(decl * 3.141592653589793 / 180.0);
    if (cosha < -1.0) cosha = -1.0;
    if (cosha > 1.0) cosha = 1.0;
    int half = (int)(acos(cosha) * 180.0 / 3.141592653589793 * 4.0);
    *rise_min = SOLAR_NOON_MIN - half;
    *set_min = SOLAR_NOON_MIN + half;
}

static int is_daytime(void) {
    time_t now = kst_now();
    struct tm t;
    localtime_r(&now, &t);
    int rise, set;
    solar_times(t.tm_yday + 1, &rise, &set);
    int hm = t.tm_hour * 60 + t.tm_min;
    return hm > rise && hm < set;
}

static void ui_update(void) {
    char buf[32];
    time_t now = kst_now();
    struct tm t;
    localtime_r(&now, &t);

    // Header row 1: Stop title + Cadence/Diagnostic pill + Clock
    uint32_t cbg = 0x132C24, cfg = 0x34D399;
    if (!log_nvs) {
        strcpy(buf, "NOLOG"); cbg = 0x332910; cfg = 0xFFD400;
    } else if (log_full) {
        strcpy(buf, "LOG!"); cbg = 0x332910; cfg = 0xFFD400;
    } else if (fetch_fail) {
        strcpy(buf, "RETRY"); cbg = 0x361C12; cfg = 0xFF7A00;
    } else if (!backlight_on) {
        strcpy(buf, "NIGHT"); cbg = 0x192131; cfg = 0x94A3B8;
    } else {
        snprintf(buf, sizeof(buf), "%ds", refresh_secs);
    }
    set_bg_cached(cad_pill, cbg, &cad_bg_c);
    set_fg_cached(cad_label, cfg, &cad_fg_c);
    set_text_cached(cad_label, buf);

    snprintf(buf, sizeof(buf), "%02d:%02d", t.tm_hour, t.tm_min);
    set_text_cached(clock_label, buf);

    // Header row 2: Always-on PM10, PM2.5, and Weather pills
    static uint32_t pm10_c = 0, pm25_c = 0, wxt_c = 0, wxc_c = 0;
    if (env.have_pm && env.pm10 > 0) {
        snprintf(buf, sizeof(buf), "%d", env.pm10);
        set_fg_cached(pm10_val_label, pm10_hex(env.pm10), &pm10_c);
    } else {
        strcpy(buf, "-");
        set_fg_cached(pm10_val_label, 0x64748B, &pm10_c);
    }
    set_text_cached(pm10_val_label, buf);

    if (env.have_pm && env.pm25 > 0) {
        snprintf(buf, sizeof(buf), "%d", env.pm25);
        set_fg_cached(pm25_val_label, pm25_hex(env.pm25), &pm25_c);
    } else {
        strcpy(buf, "-");
        set_fg_cached(pm25_val_label, 0x64748B, &pm25_c);
    }
    set_text_cached(pm25_val_label, buf);

    if (env.have_wx && env.temp > -60) {
        int wcond = 0;
        if (env.pty >= 1 && env.pty <= 3) wcond = env.pty == 3 ? 4 : 3;
        else if (env.pty == 4) wcond = 5;
        else if (env.sky == 1) wcond = 0;
        else if (env.sky == 3) wcond = 1;
        else if (env.sky == 4) wcond = 2;

        snprintf(buf, sizeof(buf), "%dC", env.temp);
        set_fg_cached(wx_temp_label, 0x9BD8FF, &wxt_c);
        set_text_cached(wx_temp_label, buf);

        const char* wname = "SKY";
        uint32_t whex = wx_hex(wcond);
        if (wcond == 0 && !is_daytime()) {
            wname = "CLR";
            whex = 0x7A9BB8;   // dim night blue, not sunny yellow
        } else if (wcond == 0) wname = "SUN";
        else if (wcond == 1) wname = "CLD";
        else if (wcond == 2) wname = "OVC";
        else if (wcond == 3) wname = "RAIN";
        else if (wcond == 4) wname = "SNOW";
        else if (wcond == 5) wname = "SHWR";
        set_fg_cached(wx_cond_label, whex, &wxc_c);
        set_text_cached(wx_cond_label, wname);
    } else {
        set_fg_cached(wx_temp_label, 0x64748B, &wxt_c);
        set_text_cached(wx_temp_label, "--C");
        set_fg_cached(wx_cond_label, 0x64748B, &wxc_c);
        set_text_cached(wx_cond_label, "--");
    }

    int hm = now_hm();
    int we = weekend_p();
    int secs_now = hm * 60 + t.tm_sec;
    for (int i = 0; i < N_ROWS; i++) {
        const row_cfg_t* rc = &ROWS[i];
        row_state_t* rs = &rows[i];
        char b[32];
        char btxt[20];

        int gate_secs = silence_gate_secs(i);
        int drift_s = corridor_offset_secs(i, now);
        int l1 = -1, l2 = -1;
        double q1 = 0, q2 = 0;
        int has_nxt = learner_next_now(i, &l1, &l2, &q1, &q2);
        int rem_l1 = has_nxt ? (l1 * 60 - secs_now + drift_s) : 0;
        int learned_fill = has_nxt && learner_route_ok(i, l1, LEARNED_FILL_CONF) &&
            q1 >= LEARNED_SLOT_CONF &&
            rem_l1 > gate_secs && rem_l1 < 90 * 60;
        int l2_adj = (has_nxt && l2 > 0) ? (l2 + drift_s / 60) : -1;
        int dt_now = learner_daytype_now();
        int l2_tight = has_nxt && l2 > 0 &&
            learner_route_ok(i, l2, LEARNED_SUBTEXT_CONF) &&
            q2 >= LEARNED_SLOT_CONF;
        int l2_approx = has_nxt && l2 > 0 && !l2_tight && learner_ready &&
            (q2 >= 0.33 || learner_slot_support(&learners[i], dt_now, l2));
        int learned_sub = (l2_tight || l2_approx) &&
            l2_adj > hm && l2_adj - hm <= LEARNED_SUBTEXT_MAX_MIN;

        // zombie countdown: the feed went quiet on a close bus (<=4 min left)
        // that hasn't reached its expected arrival moment yet — keep counting
        // the last known ETA instead of dropping to "--" or jumping to LRN
        int rem_z = (int)(rs->fetched + rs->last_eta - now);
        if (!rs->has_arrival && !rs->zombie && !rs->arrived_at &&
            rs->ack_fetch != rs->fetched && rs->last_eta > 0 &&
            rem_z > 0 && rem_z <= LOG_CONFIRM_SECS)
            rs->zombie = 1;
        if (rs->has_arrival) rs->zombie = 0;

        if (rs->has_arrival || rs->zombie) {
            // the bus we were watching just arrived; the next bus is live,
            // but still show ARRIVING/JUST LEFT briefly before switching
            if (rs->has_arrival && rs->arrived_at &&
                now < rs->arrived_at + ARRIVING_SHOW_SECS) {
                set_text_cached(time1_labels[i], "ARRIVING");
                set_fg_cached(time1_labels[i], 0x4ADE80, &t1_col_c[i]);
                set_row_style(i, 0x0F1F18, 0x226B44, "AT STOP", 0x133323, 0x4ADE80);
                update_approach_bar(i, 3, 0);
                set_subtext(i, now);
                rs->anim = 0;
                rs->shown = -999;
                continue;
            }
            if (rs->has_arrival && rs->arrived_at &&
                now < rs->arrived_at + ARRIVING_SHOW_SECS + JUST_LEFT_SHOW_SECS) {
                set_text_cached(time1_labels[i], "JUST LEFT");
                set_fg_cached(time1_labels[i], 0xF87171, &t1_col_c[i]);
                set_row_style(i, 0x1A1115, 0x4D2028, "PASSED", 0x31171B, 0xF87171);
                update_approach_bar(i, 0, 0);
                set_subtext(i, now);
                rs->anim = 0;
                rs->shown = -999;
                continue;
            }
            if (rs->has_arrival && rs->arrived_at) {
                // acknowledgment window over: the next bus is a discrete
                // event — snap to it rather than racing up
                rs->arrived_at = 0;
                rs->disp = -1;
                rs->vel = 0;
            }
            int rem;
            int zombie_released = 0;
            if (rs->has_arrival) {
                rem = rs->arrtime - (int)(now - rs->fetched);
                if (rem < 0) rem = 0;
                rs->last_eta = rs->arrtime;   // ETA anchored to rs->fetched
                if (rem > 0) rs->due_at = 0;
                else if (!rs->due_at) rs->due_at = now;
            } else {
                rem = rs->last_eta - (int)(now - rs->fetched);
                if (rem < 0) rem = 0;
                if (rem == 0) {
                    rs->ack_fetch = rs->fetched;
                    if (!rs->due_at) rs->due_at = rs->fetched + rs->last_eta;
                }
                // countdown exhausted: ARRIVING briefly, then hand off straight
                // to JUST LEFT below without an extra ARRIVING flash
                if (rem == 0 &&
                    now >= rs->fetched + rs->last_eta + ARRIVING_SHOW_SECS) {
                    rs->arrived_at = rs->fetched + rs->last_eta;
                    rs->ack_fetch = rs->fetched;
                    if (rs->conf_fetch != rs->fetched) {
                        rs->rel_pending = 1;   // log once the feed returns
                        rs->rel_due = rs->arrived_at;
                        rs->rel_fetch = rs->fetched;
                        rs->rel_veh = rs->veh;
                    }
                    rs->zombie = 0;
                    rs->due_at = 0;
                    rs->jump_pending = 0;
                    rs->last_eta = 0;
                    zombie_released = 1;
                }
            }
            if (!zombie_released) {
                uint32_t row_age = (uint32_t)(now - rs->fetched);
                // exhausted countdown with a quiet/slow feed: acknowledge from
                // the moment rem first hit 0 (due_at), then release cleanly to
                // LRN/schedule with disp=-1 (never racing upwards from 00m 00s)
                int live_released = 0;
                if (rem == 0 && row_age > 75 && !rs->zombie) {
                    time_t anchor = rs->arrived_at ? rs->arrived_at :
                                    (rs->due_at ? rs->due_at : now);
                    rs->due_at = anchor;
                    rs->ack_fetch = rs->fetched;
                    int since = (int)(now - anchor);
                    if (since < ARRIVING_SHOW_SECS) {
                        set_text_cached(time1_labels[i], "ARRIVING");
                        set_fg_cached(time1_labels[i], 0x4ADE80, &t1_col_c[i]);
                        set_row_style(i, 0x0F1F18, 0x226B44, "AT STOP", 0x133323, 0x4ADE80);
                        update_approach_bar(i, 3, 0);
                        rs->anim = 0;
                        rs->shown = -999;
                    } else if (since < ARRIVING_SHOW_SECS + JUST_LEFT_SHOW_SECS) {
                        set_text_cached(time1_labels[i], "JUST LEFT");
                        set_fg_cached(time1_labels[i], 0xF87171, &t1_col_c[i]);
                        set_row_style(i, 0x1A1115, 0x4D2028, "PASSED", 0x31171B, 0xF87171);
                        update_approach_bar(i, 0, 0);
                        rs->anim = 0;
                        rs->shown = -999;
                    } else {
                        if (rs->arrtime <= LOG_ROLL_SECS && rs->conf_fetch != rs->fetched) {
                            rs->rel_pending = 1;   // log once the feed returns
                            rs->rel_due = rs->fetched + rs->arrtime;
                            rs->rel_fetch = rs->fetched;
                            rs->rel_veh = rs->veh;
                        }
                        rs->has_arrival = 0;
                        rs->arrtime2 = -1;
                        rs->seats = -1;
                        rs->last_eta = 0;
                        rs->due_at = 0;
                        rs->arrived_at = 0;
                        rs->jump_pending = 0;
                        rs->disp = -1;
                        rs->vel = 0;
                        live_released = 1;
                    }
                } else {
                    // snap across discrete next-bus rollovers (>4m upward jump),
                    // while smoothly animating countdowns and same-bus adjustments
                    if (rs->disp < 0 || rem - rs->disp > 240) {
                        rs->disp = rem;
                        rs->vel = 0;
                    }
                    rs->target = rem;
                    rs->anim = 1;
                    if (rs->disp == rem) {
                        fmt_secs(rem, b, sizeof(b));
                        set_text_cached(time1_labels[i], b);
                        rs->shown = rem;
                    }
                    if (rem == 0) {
                        set_fg_cached(time1_labels[i], 0x4ADE80, &t1_col_c[i]);
                        set_row_style(i, 0x0F1F18, 0x226B44, "AT STOP", 0x133323, 0x4ADE80);
                        update_approach_bar(i, 3, 0);
                    } else if (row_age < 60) {
                        set_fg_cached(time1_labels[i], 0xFFFFFF, &t1_col_c[i]);
                        set_row_style(i, 0x111622, 0x1D2536, "LIVE", 0x122B22, 0x34D399);
                        update_approach_bar(i, 1, rs->disp);
                    } else if (row_age < 180) {
                        snprintf(btxt, sizeof(btxt), "LIVE %um", (unsigned)(row_age / 60));
                        set_fg_cached(time1_labels[i], 0xFFD400, &t1_col_c[i]);
                        set_row_style(i, 0x111622, 0x1D2536, btxt, 0x2E2412, 0xFFD400);
                        update_approach_bar(i, 1, rs->disp);
                    } else {
                        snprintf(btxt, sizeof(btxt), "LIVE %um", (unsigned)(row_age / 60));
                        set_fg_cached(time1_labels[i], 0xFF7A00, &t1_col_c[i]);
                        set_row_style(i, 0x111622, 0x1D2536, btxt, 0x361C12, 0xFF7A00);
                        update_approach_bar(i, 1, rs->disp);
                    }
                }

                if (!live_released) {
                    set_subtext(i, now);
                    continue;
                }
            }
        }

        // no live arrival: schedule placeholder. A just-confirmed arrival
        // (the watched bus left the feed) keeps ARRIVING on screen briefly
        // instead of jumping straight to the next-bus estimate, then
        // JUST LEFT (dark red) before the row releases
        if (rs->arrived_at && now < rs->arrived_at + ARRIVING_SHOW_SECS) {
            set_text_cached(time1_labels[i], "ARRIVING");
            set_fg_cached(time1_labels[i], 0x4ADE80, &t1_col_c[i]);
            set_row_style(i, 0x0F1F18, 0x226B44, "AT STOP", 0x133323, 0x4ADE80);
            update_approach_bar(i, 3, 0);
            set_subtext(i, now);
            rs->anim = 0;
            rs->shown = -999;
            continue;
        }
        if (rs->arrived_at &&
            now < rs->arrived_at + ARRIVING_SHOW_SECS + JUST_LEFT_SHOW_SECS) {
            set_text_cached(time1_labels[i], "JUST LEFT");
            set_fg_cached(time1_labels[i], 0xF87171, &t1_col_c[i]);
            set_row_style(i, 0x1A1115, 0x4D2028, "PASSED", 0x31171B, 0xF87171);
            update_approach_bar(i, 0, 0);
            set_subtext(i, now);
            rs->anim = 0;
            rs->shown = -999;
            continue;
        }
        if (rs->arrived_at) {
            rs->arrived_at = 0;   // window over: next live sighting snaps
            rs->disp = -1;
            rs->vel = 0;
        }
        // learned fill: a trustworthy learned next arrival replaces the
        // static estimate / "--" with a blue countdown (live still trumps).
        // Both the route confidence AND this slot's own quality must clear
        // the gate — a loose slot withholds itself on a tight route.
        if (learned_fill) {
            if (rs->disp < 0 || rem_l1 - rs->disp > 240) {
                rs->disp = rem_l1;
                rs->vel = 0;
            }
            rs->target = rem_l1;
            rs->anim = 1;
            if (rs->disp == rem_l1) {
                fmt_secs(rem_l1, b, sizeof(b));
                set_text_cached(time1_labels[i], b);
                rs->shown = rem_l1;
            }
            set_fg_cached(time1_labels[i], 0x60A5FA, &t1_col_c[i]);
            int drift_m = drift_s / 60;
            if (drift_m != 0) {
                snprintf(btxt, sizeof(btxt), "LRN%+dm", drift_m);
            } else {
                int pct = (int)(q1 * 100.0 + 0.5);
                snprintf(btxt, sizeof(btxt), "LRN %d%%", pct);
            }
            uint32_t bbg = q1 >= 0.80 ? 0x122B24 : (q1 >= 0.70 ? 0x13233A : 0x2B2313);
            uint32_t bfg = q1 >= 0.80 ? 0x34D399 : (q1 >= 0.70 ? 0x60A5FA : 0xFBBF24);
            set_row_style(i, 0x111622, 0x1D2536, btxt, bbg, bfg);
            update_approach_bar(i, 2, rs->disp);
            set_subtext(i, now);
            continue;
        }
        rs->anim = 0;
        rs->shown = -999;
        update_approach_bar(i, 0, 0);
        if (rc->has_sched) {
            int hw = we ? rc->hw_weekend : (is_peak_now() ? rc->hw_commute : rc->hw_weekday);
            int first_at_stop = rc->first_hm + rc->to_stop;
            int last_at_stop = rc->last_hm + rc->to_stop;
            if (hm < first_at_stop) {
                snprintf(b, sizeof(b), "(%02d:%02d)", first_at_stop / 60, first_at_stop % 60);
                set_fg_cached(time1_labels[i], 0x60A5FA, &t1_col_c[i]);
                set_row_style(i, 0x111622, 0x1D2536, "SCHED", 0x1A2130, 0x8996AD);
            } else if (hm > last_at_stop) {
                // last bus has passed our stop: no more arrivals today
                strcpy(b, "DONE");
                set_fg_cached(time1_labels[i], 0x4D5668, &t1_col_c[i]);
                set_row_style(i, 0x111622, 0x1D2536, "ENDED", 0x161B26, 0x525C70);
            } else {
                // count down to the next headway-based departure
                int cycle = hw * 60;
                int since_first = secs_now - first_at_stop * 60;
                int rem = (cycle - (since_first % cycle)) % cycle;
                if (rem < gate_secs) {
                    // inside the live-reporting window: if a bus were really
                    // this close, live data would confirm it — so stay silent
                    strcpy(b, "--");
                    set_fg_cached(time1_labels[i], 0x4D5668, &t1_col_c[i]);
                    if (learned_sub) {
                        if (l2_tight) {
                            int pct2 = (int)(q2 * 100.0 + 0.5);
                            snprintf(btxt, sizeof(btxt), "NXT %d%%", pct2);
                        } else {
                            strcpy(btxt, "NXT ~");
                        }
                        set_row_style(i, 0x111622, 0x1D2536, btxt, 0x13233A, 0x60A5FA);
                    } else {
                        set_row_style(i, 0x111622, 0x1D2536, "SILENT", 0x161B26, 0x525C70);
                    }
                } else {
                    snprintf(b, sizeof(b), "~%dm", (rem + 59) / 60);
                    set_fg_cached(time1_labels[i], 0x7DA2D4, &t1_col_c[i]);
                    set_row_style(i, 0x111622, 0x1D2536, "SCHED", 0x1A2130, 0x8996AD);
                }
            }
            set_text_cached(time1_labels[i], b);
            set_subtext(i, now);
            // short schedule blips keep disp so the live handoff animates;
            // long gaps (>5 min, e.g. overnight) snap to avoid a stale chase
            if (now - rs->fetched > 300) rs->disp = -1;
        } else {
            set_text_cached(time1_labels[i], "--");
            set_fg_cached(time1_labels[i], 0x4D5668, &t1_col_c[i]);
            set_row_style(i, 0x111622, 0x1D2536, "SILENT", 0x161B26, 0x525C70);
            set_subtext(i, now);
            if (now - rs->fetched > 300) rs->disp = -1;
        }
    }
}

static void ui_tick_cb(lv_timer_t* t) { (void)t; ui_update(); }

// 33ms chase timer (~30fps): when a row's target changes (feed update, next
// bus, regression), race the displayed seconds toward it with a dual-regime
// S-curve: gentle seconds glide inside <=60s, fast proportional minute+second
// cascade above >60s (coprime +13s offset keeps both columns rolling smoothly
// so even a 60+ minute jump settles in <0.8s instead of spinning for seconds).
static void ui_anim_cb(lv_timer_t* t) {
    (void)t;
    for (int i = 0; i < N_ROWS; i++) {
        row_state_t* rs = &rows[i];
        if (!rs->anim || rs->disp == rs->target)
            continue;
        int gap = rs->target - rs->disp;
        int ag = abs(gap);
        if (ag <= 2) {
            // tiny gap (steady countdown drift, small corrections): settle
            rs->disp = rs->target;
            rs->vel = 0;
        } else {
            int sign = gap > 0 ? 1 : -1;
            int mag = (ag > 60) ? (ag / 4 + 13) : (ag / 5 + 2);
            int desired = mag * sign;
            int braking = (sign > 0 && desired < rs->vel) ||
                          (sign < 0 && desired > rs->vel);
            if (braking) {
                rs->vel = desired;
            } else {
                int dv = (desired - rs->vel) / 2;
                if (dv == 0 && desired != rs->vel)
                    dv = (desired > rs->vel) ? 1 : -1;
                rs->vel += dv;
            }
            rs->disp += rs->vel;
            if ((gap > 0 && rs->disp > rs->target) || (gap < 0 && rs->disp < rs->target)) {
                rs->disp = rs->target;
                rs->vel = 0;
            }
        }
        if (rs->disp != rs->shown) {
            rs->shown = rs->disp;
            char b[32];
            if (rs->disp == rs->target) {
                fmt_secs(rs->target, b, sizeof(b));
                if (rs->target == 0) {
                    set_fg_cached(time1_labels[i], 0x4ADE80, &t1_col_c[i]);
                    update_approach_bar(i, 3, 0);
                }
            } else {
                snprintf(b, sizeof(b), "%02dm %02ds", rs->disp / 60, rs->disp % 60);
            }
            set_text_cached(time1_labels[i], b);
            if (bar_mode_c[i] == 1 || bar_mode_c[i] == 2)
                update_approach_bar(i, bar_mode_c[i], rs->disp);
        }
    }
}

static void wifi_ensure(void) {
    esp_netif_t* nif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip;
    if (esp_netif_get_ip_info(nif, &ip) == ESP_OK && ip.ip.addr != 0)
        return;  // connected
    ESP_LOGW(TAG, "wifi down, reconnecting");
    esp_wifi_start();
    esp_wifi_connect();
    for (int i = 0; i < 30; i++) {
        vTaskDelay(pdMS_TO_TICKS(500));
        if (esp_netif_get_ip_info(nif, &ip) == ESP_OK && ip.ip.addr != 0) {
            ESP_LOGI(TAG, "wifi reconnected");
            esp_sntp_stop();
            esp_sntp_init();
            return;
        }
    }
    ESP_LOGW(TAG, "wifi reconnect timeout");
}

// run once as soon as SNTP provides a valid clock (at boot or after a slow
// post-power-outage router boot) so pruning, boot markers, and ring rebuild
// always know the real date
static void on_time_synced(void) {
    if (time_synced) return;
    time_t now = kst_now();
    if (now < 1600000000) return;
    time_synced = 1;
    // seed daily call counter conservatively on mid-day reboots so quota
    // pacing never overshoots data.go.kr's 1000-call daily cap
    struct tm st;
    localtime_r(&now, &st);
    api_calls_day = (st.tm_year + 1900) * 10000 + (st.tm_mon + 1) * 100 + st.tm_mday;
    int first = first_arrival_min();
    int wake_min = (first >= 0) ? first - WAKE_MINS : CAD_START_HOUR * 60;
    int cur_min = st.tm_hour * 60 + st.tm_min;
    int span_min = CAD_NIGHT_END * 60 - wake_min;
    if (cur_min > wake_min && span_min > 0) {
        int elapsed = cur_min - wake_min;
        if (elapsed > span_min) elapsed = span_min;
        api_calls_today = elapsed * 820 / span_min;
    } else {
        api_calls_today = 0;
    }
    log_prune();
    health_bump(0);   // boot marker: recorded under the synced date
    learner_rebuild();
    env_next = now - ENV_REFRESH_SECS;
    holi_next = now - HOLIDAY_REFRESH_SECS;
    log_flush_next = now + LOG_FLUSH_SECS;
    last_refresh = now - refresh_secs;
}

// ---- refresh task ----
static void refresh_task(void* arg) {
    (void)arg;
    int wifi_tick = 0;
    for (;;) {
        time_t now = kst_now();
        if (now < 1600000000) {
            if (++wifi_tick % 3 == 0)
                wifi_ensure();
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        if (!time_synced) {
            on_time_synced();
            now = kst_now();
        }
        if (++wifi_tick % 30 == 0)
            wifi_ensure();
        if (now - last_refresh >= refresh_secs) {
            int cad = cadence_now();
            if (cad < 0) {
                // night: schedule-only display, no API calls, lights out
                bsp_display_lock(0);
                for (int i = 0; i < N_ROWS; i++) {
                    rows[i].has_arrival = 0;
                    rows[i].zombie = 0;
                    rows[i].last_eta = 0;
                    rows[i].due_at = 0;
                    rows[i].confirm_pending = 0;
                    rows[i].silent_polls = 0;
                    rows[i].jump_pending = 0;
                    rows[i].rel_pending = 0;
                    rows[i].drift_min = 0;
                    rows[i].drift_n = 0;
                }
                bsp_display_unlock();
                learner_learn_today();   // the day is complete: learn it
                // once per day: enforce the retention (a never-rebooted
                // board otherwise fills NVS and truncates days)
                static int pruned_day = 0;
                struct tm pt;
                time_t nowt = kst_now();
                localtime_r(&nowt, &pt);
                int pday = (pt.tm_year + 1900) * 10000 + (pt.tm_mon + 1) * 100 + pt.tm_mday;
                if (pday != pruned_day) {
                    log_prune();
                    pruned_day = pday;
                }
                if (backlight_on) {
                    bsp_display_brightness_set(0);
                    backlight_on = 0;
                }
                refresh_secs = CAD_OFF_SECS;
            } else {
                if (!backlight_on) {
                    bsp_display_brightness_set(100);
                    backlight_on = 1;
                }
                fetch_arrivals();
                if (fetch_fail) {
                    refresh_secs = RETRY_REFRESH;
                } else {
                    refresh_secs = cadence_now();
                }
            }
            last_refresh = now;
        } else if (now - env_next >= ENV_REFRESH_SECS) {
            fetch_env();
            env_next = now;
        } else if (now - holi_next >= HOLIDAY_REFRESH_SECS) {
            fetch_holidays();
            holi_next = now;
        }
        if (now - log_flush_next >= LOG_FLUSH_SECS) {
            log_flush();
            log_flush_next = now;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void app_main(void) {
    ESP_LOGI(TAG, "bus board starting");

    bsp_display_cfg_t cfg = {
        .lvgl_port_cfg = ESP_LVGL_PORT_INIT_CONFIG(),
        .buffer_size = EXAMPLE_LCD_QSPI_H_RES * EXAMPLE_LCD_QSPI_V_RES,
        .rotate = LV_DISP_ROT_NONE,
    };
    bsp_display_start_with_config(&cfg);
    bsp_display_brightness_set(100);

    wifi_init();
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_setservername(1, "time.nist.gov");
    esp_sntp_init();
    int ntp_tries = 0;
    while (kst_now() < 1600000000 && ntp_tries++ < 30) vTaskDelay(pdMS_TO_TICKS(500));

    log_init();
    learners = heap_caps_malloc(N_ROWS * sizeof(learner_t), MALLOC_CAP_SPIRAM);
    learn_conf = heap_caps_malloc(N_ROWS * LEARN_RAW_MAX * sizeof(int), MALLOC_CAP_SPIRAM);
    learn_confn = heap_caps_malloc(N_ROWS * sizeof(int), MALLOC_CAP_SPIRAM);
    if (!learners || !learn_conf || !learn_confn) {
        ESP_LOGE(TAG, "learner: PSRAM alloc failed");
    }
    holiday_load();                            // cached holidays from NVS
    on_time_synced();                          // prune, boot marker, rebuild rings if SNTP ready

    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_INET;
    if (getaddrinfo("apis.data.go.kr", NULL, &hints, &res) == 0 && res) {
        ESP_LOGI(TAG, "dns ok: apis.data.go.kr -> %s",
                 inet_ntoa(((struct sockaddr_in*)res->ai_addr)->sin_addr));
        freeaddrinfo(res);
    } else {
        ESP_LOGW(TAG, "dns FAILED for apis.data.go.kr");
    }
    ESP_LOGI(TAG, "heap free: internal %d, psram %d",
             heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    bsp_display_lock(0);
    ui_build();
    ui_update();
    lv_timer_create(ui_tick_cb, 1000, NULL);
    lv_timer_create(ui_anim_cb, 33, NULL);
    bsp_display_unlock();

    xTaskCreatePinnedToCore(refresh_task, "refresh", 8192, NULL, 5, NULL, 1);

    ESP_LOGI(TAG, "bus board running");
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
}
