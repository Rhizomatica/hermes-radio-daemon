/* beacon_tx: where a beacon's position comes from, the frame it builds, the
 * intervals, the table of stations heard (order, older reports, a full
 * table, save and load), and a received beacon landing in the
 * digital-message log.  gps_latest, cfg_set and the link are stubs here.
 */
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>

#include "unity.h"
#include "test_util.h"
#include "modem/beacon_tx.h"
#include "dsp/digi_log.h"

/* ── stubs ── */
static radiod_api_gps g_gps;
void gps_latest(radiod_api_gps *out) { *out = g_gps; }
int cfg_set(radio *r, dictionary *ini, const char *entry, const char *val)
{
    (void) r; (void) ini; (void) entry; (void) val;
    return 0;
}

static char g_dir[256];

void setUp(void) { beacon_stations_reset(); beacon_gateways_reset(); }
void tearDown(void) {}

static beacon_config cfg(void)
{
    beacon_config c = {0};
    strcpy(c.callsign, "N0CALL-7");
    c.emergency_interval_s = 120;
    return c;
}

static void test_position_sources(void)
{
    beacon_config c = cfg();
    radiod_api_gps_fix fix = { .fix = 3, .has_position = true, .latitude = -23.5, .longitude = -46.6,
                               .has_altitude = true, .altitude_m = 760, .has_time = true, .time = 1793923200 };
    beacon_position p = beacon_pick_position(&fix, &c);
    TEST_ASSERT_TRUE(p.has_position);
    TEST_ASSERT_EQUAL_INT(BEACON_FIX_3D, p.fix);
    TEST_ASSERT_TRUE(p.has_altitude);

    fix.fix = 2;
    TEST_ASSERT_EQUAL_INT(BEACON_FIX_2D, beacon_pick_position(&fix, &c).fix);

    radiod_api_gps_fix none = {0};
    TEST_ASSERT_FALSE(beacon_pick_position(&none, &c).has_position);   /* no GPS, no fixed position */

    c.has_fixed = true;
    c.fixed_lat = 4.5;
    c.fixed_lon = -75.7;
    p = beacon_pick_position(&none, &c);
    TEST_ASSERT_TRUE(p.has_position);
    TEST_ASSERT_EQUAL_INT(BEACON_FIX_MANUAL, p.fix);
    TEST_ASSERT_EQUAL_DOUBLE(4.5, p.lat);

    p = beacon_pick_position(&fix, &c);
    TEST_ASSERT_EQUAL_INT(BEACON_FIX_2D, p.fix);                       /* a fix wins over the fixed one */
}

static void test_build_frame(void)
{
    beacon_config c = cfg();
    beacon_position p = { .has_position = true, .lat = 51.4779, .lon = -0.0015, .fix = BEACON_FIX_3D };
    uint8_t f[26];
    TEST_ASSERT_EQUAL_INT(BEACON_COMPACT_BYTES, beacon_build_frame(&c, &p, 1, 3, f, 14));
    beacon b;
    TEST_ASSERT_EQUAL_INT(0, beacon_decode(f, 14, &b));
    TEST_ASSERT_EQUAL_STRING("N0CALL-7", b.callsign);
    TEST_ASSERT_EQUAL_INT32(514779000, b.lat_e7);
    TEST_ASSERT_EQUAL_INT32(-15000, b.lon_e7);
    TEST_ASSERT_EQUAL_UINT8(1, b.emergency);

    TEST_ASSERT_EQUAL_INT(BEACON_FULL_BYTES, beacon_build_frame(&c, &p, 1, 3, f, 26));
    TEST_ASSERT_EQUAL_INT(0, beacon_decode(f, 26, &b));
    TEST_ASSERT_EQUAL_UINT8(3, b.seq);
    TEST_ASSERT_EQUAL_UINT8(BEACON_FIX_3D, b.fix_type);

    c.callsign[0] = '\0';
    TEST_ASSERT_TRUE(beacon_build_frame(&c, &p, 0, 0, f, 14) < 0);    /* no callsign, no beacon */
    c = cfg();
    p.has_position = false;
    TEST_ASSERT_TRUE(beacon_build_frame(&c, &p, 0, 0, f, 14) < 0);
}

static void test_intervals(void)
{
    TEST_ASSERT_EQUAL_INT(0, beacon_interval_s(false, 900, 0, 120));     /* reports off: none */
    TEST_ASSERT_EQUAL_INT(900, beacon_interval_s(true, 900, 0, 120));
    TEST_ASSERT_EQUAL_INT(120, beacon_interval_s(false, 900, 1, 120));   /* an emergency overrides */
    TEST_ASSERT_EQUAL_INT(120, beacon_interval_s(true, 900, 2, 120));
}

static beacon heard(const char *call, double lat, int code)
{
    beacon b = {0};
    snprintf(b.callsign, sizeof b.callsign, "%s", call);
    b.lat_e7 = (int32_t) lround(lat * 1e7);
    b.lon_e7 = 10000000;
    b.emergency = (uint8_t) code;
    return b;
}

static void test_stations_table(void)
{
    beacon a = heard("AA1A", 1.0, 0), b = heard("BB2B", 2.0, 2);
    beacon_heard(&a, 100);
    beacon_heard(&b, 200);
    beacon a2 = heard("AA1A", 1.5, 0);
    beacon_heard(&a2, 300);                  /* moved */
    beacon old = heard("BB2B", 9.0, 0);
    beacon_heard(&old, 50);                  /* older than what we have: ignored */

    beacon_station s[8];
    int n = beacon_stations(s, 8);
    TEST_ASSERT_EQUAL_INT(2, n);
    TEST_ASSERT_EQUAL_STRING("AA1A", s[0].callsign);   /* newest first */
    TEST_ASSERT_EQUAL_DOUBLE(1.5, s[0].lat);
    TEST_ASSERT_EQUAL_STRING("BB2B", s[1].callsign);
    TEST_ASSERT_EQUAL_DOUBLE(2.0, s[1].lat);
    TEST_ASSERT_EQUAL_INT(2, s[1].emergency);

    char path[400];
    snprintf(path, sizeof path, "%s/stations.tsv", g_dir);
    TEST_ASSERT_TRUE(beacon_stations_save(path));
    beacon_stations_reset();
    TEST_ASSERT_EQUAL_INT(0, beacon_stations(s, 8));
    TEST_ASSERT_TRUE(beacon_stations_load(path));
    n = beacon_stations(s, 8);
    TEST_ASSERT_EQUAL_INT(2, n);
    TEST_ASSERT_EQUAL_STRING("AA1A", s[0].callsign);
    TEST_ASSERT_EQUAL_DOUBLE(300, s[0].heard_at);

    FILE *f = fopen(path, "a");              /* junk lines are skipped */
    fputs("not a line\nBAD CALL!\t1\t2\t0\t0\t-\t5\n", f);
    fclose(f);
    beacon_stations_reset();
    TEST_ASSERT_TRUE(beacon_stations_load(path));
    TEST_ASSERT_EQUAL_INT(2, beacon_stations(s, 8));
}

static void test_table_full(void)
{
    char call[16];
    for (int i = 0; i < BEACON_STATIONS_MAX; i++)
    {
        snprintf(call, sizeof call, "S%d", i);
        beacon b = heard(call, 0, 0);
        beacon_heard(&b, 1000 + i);
    }
    beacon n = heard("NEWONE", 0, 0);
    beacon_heard(&n, 5000);
    static beacon_station s[BEACON_STATIONS_MAX];
    TEST_ASSERT_EQUAL_INT(BEACON_STATIONS_MAX, beacon_stations(s, BEACON_STATIONS_MAX));
    TEST_ASSERT_EQUAL_STRING("NEWONE", s[0].callsign);
    for (int i = 0; i < BEACON_STATIONS_MAX; i++)
        TEST_ASSERT_NOT_EQUAL(0, strcmp("S0", s[i].callsign));   /* the oldest went */
}

static void test_received_into_log(void)
{
    beacon b = heard("N0CALL", 51.4779, 8);
    b.lon_e7 = -15000;
    uint8_t f[14];
    TEST_ASSERT_EQUAL_INT(14, beacon_encode(&b, f, 14));
    uint64_t before = digi_log_latest_id();
    beacon_on_station_frame(f, sizeof f, NULL);
    TEST_ASSERT_TRUE(digi_log_latest_id() > before);
    char *json = digi_log_last_json(1);
    TEST_ASSERT_NOT_NULL(json);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(json, "\"mode\":\"BEACON\""), json);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(json, "\"from\":\"N0CALL\""), json);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(json, "\"latitude\":51.4779000"), json);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(json, "\"emergency\":8"), json);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(json, "\"radio_mode\":\"DATAC16\""), json);
    free(json);

    beacon_station s[4];
    TEST_ASSERT_EQUAL_INT(1, beacon_stations(s, 4));
    TEST_ASSERT_EQUAL_STRING("N0CALL", s[0].callsign);

    uint8_t junk[14] = { 0xE0 };               /* no callsign: dropped, nothing logged */
    uint64_t id = digi_log_latest_id();
    beacon_on_station_frame(junk, sizeof junk, NULL);
    TEST_ASSERT_EQUAL_UINT64(id, digi_log_latest_id());
}

/* ── the gateways heard (layout 2) ── */

/* Built by Mercury's gw_beacon_build: K6ORJ 7102500 Hz CM87 2300 Hz, p2p (6) */
static const uint8_t gw_k6orj[14] =
    {0xE2,0xF3,0x96,0x98,0x01,0x00,0x00,0x24,0x60,0x6C,0x00,0x18,0x13,0x1A};

static beacon_gateway gw(const char *call, uint32_t hz, const char *grid, int bw, uint8_t svc)
{
    beacon_gateway g = {0};
    snprintf(g.callsign, sizeof g.callsign, "%s", call);
    g.frequency_hz = hz;
    snprintf(g.grid, sizeof g.grid, "%s", grid);
    g.bandwidth_hz = bw;
    g.service = svc;
    return g;
}

/* A gateway beacon on the air goes into the gateways, not the position
 * stations, and not the digital-message log. */
static void test_gateway_received(void)
{
    uint64_t id = digi_log_latest_id();
    beacon_on_station_frame(gw_k6orj, sizeof gw_k6orj, NULL);
    TEST_ASSERT_EQUAL_UINT64(id, digi_log_latest_id());
    beacon_station s[2];
    TEST_ASSERT_EQUAL_INT(0, beacon_stations(s, 2));

    beacon_gateway_heard g[2];
    TEST_ASSERT_EQUAL_INT(1, beacon_gateways(g, 2));
    TEST_ASSERT_EQUAL_STRING("K6ORJ", g[0].callsign);
    TEST_ASSERT_EQUAL_UINT32(7102500, g[0].frequency_hz);
    TEST_ASSERT_EQUAL_STRING("CM87", g[0].grid);
    TEST_ASSERT_EQUAL_INT(2300, g[0].bandwidth_hz);
    TEST_ASSERT_EQUAL_HEX64(1ull << 6, g[0].services);
    TEST_ASSERT_TRUE(g[0].heard_at > 0);

    uint8_t bad[14];                            /* no callsign: dropped */
    memcpy(bad, gw_k6orj, sizeof bad);
    memset(bad + 1, 0, 6);
    beacon_on_station_frame(bad, sizeof bad, NULL);
    TEST_ASSERT_EQUAL_INT(1, beacon_gateways(g, 2));
}

/* Each beacon names one service: a callsign's services add up; the rest is
 * its newest beacon's, and an older one only adds its service. */
static void test_gateway_services_collect(void)
{
    beacon_gateway a = gw("K7EK-10", 7101000, "DN13", 2300, 5);   /* rms */
    beacon_gateway_heard_add(&a, 1000);
    beacon_gateway b = gw("K7EK-10", 7103000, "DN13", 500, 7);    /* bbs, retuned */
    beacon_gateway_heard_add(&b, 2000);
    beacon_gateway none = gw("K7EK-10", 7103000, "DN13", 500, 0); /* not said: adds nothing */
    beacon_gateway_heard_add(&none, 2500);
    beacon_gateway old = gw("K7EK-10", 3585000, "", 2750, 4);     /* chat, an older beacon */
    beacon_gateway_heard_add(&old, 500);

    beacon_gateway_heard g[2];
    TEST_ASSERT_EQUAL_INT(1, beacon_gateways(g, 2));
    TEST_ASSERT_EQUAL_HEX64(1ull << 4 | 1ull << 5 | 1ull << 7, g[0].services);
    TEST_ASSERT_EQUAL_UINT32(7103000, g[0].frequency_hz);          /* the newest's */
    TEST_ASSERT_EQUAL_INT(500, g[0].bandwidth_hz);
    TEST_ASSERT_EQUAL_STRING("DN13", g[0].grid);
    TEST_ASSERT_EQUAL_DOUBLE(2500, g[0].heard_at);

    beacon_gateway other = gw("VA3NB", 0, "", 0, 0);
    beacon_gateway_heard_add(&other, 3000);
    TEST_ASSERT_EQUAL_INT(2, beacon_gateways(g, 2));
    TEST_ASSERT_EQUAL_STRING("VA3NB", g[0].callsign);              /* newest first */
    TEST_ASSERT_EQUAL_HEX64(0, g[0].services);
    TEST_ASSERT_EQUAL_INT(1, beacon_gateways(g, 1));
}

/* A service the gateway stopped naming goes after 48 h of its beacons; one
 * that went silent keeps its last known services. */
static void test_gateway_service_dropped(void)
{
    const double h = 3600, t0 = 1000;
    beacon_gateway rms = gw("K7EK-10", 7101000, "DN13", 2300, 5);
    beacon_gateway bbs = gw("K7EK-10", 7101000, "DN13", 2300, 7);
    beacon_gateway_heard_add(&rms, t0);
    beacon_gateway_heard_add(&bbs, t0 + 48 * h);
    beacon_gateway_heard g[1];
    TEST_ASSERT_EQUAL_INT(1, beacon_gateways(g, 1));
    TEST_ASSERT_EQUAL_HEX64(1ull << 5 | 1ull << 7, g[0].services);

    /* the times of the services outlive a restart */
    char path[300];
    snprintf(path, sizeof path, "%s/gateways-drop.tsv", g_dir);
    TEST_ASSERT_TRUE(beacon_gateways_save(path));
    beacon_gateways_reset();
    TEST_ASSERT_TRUE(beacon_gateways_load(path));

    beacon_gateway_heard_add(&bbs, t0 + 48 * h + 1);
    TEST_ASSERT_EQUAL_INT(1, beacon_gateways(g, 1));
    TEST_ASSERT_EQUAL_HEX64(1ull << 7, g[0].services);

    beacon_gateway_heard_add(&rms, t0);                           /* too old to count */
    TEST_ASSERT_EQUAL_INT(1, beacon_gateways(g, 1));
    TEST_ASSERT_EQUAL_HEX64(1ull << 7, g[0].services);
}

/* All 63 services fit in a line of the file. */
static void test_gateway_all_services_saved(void)
{
    for (int c = 1; c <= BEACON_SERVICE_MAX; c++)
    {
        beacon_gateway g = gw("K7EK-10", 7101000, "DN13", 2300, (uint8_t) c);
        beacon_gateway_heard_add(&g, 1798156800.0 + c);
    }
    char path[300];
    snprintf(path, sizeof path, "%s/gateways-all.tsv", g_dir);
    TEST_ASSERT_TRUE(beacon_gateways_save(path));
    beacon_gateways_reset();
    TEST_ASSERT_TRUE(beacon_gateways_load(path));
    beacon_gateway_heard g[2];
    TEST_ASSERT_EQUAL_INT(1, beacon_gateways(g, 2));
    TEST_ASSERT_EQUAL_HEX64(~1ull, g[0].services);
}

static int  g_saves;
static bool g_save_ok;
static bool fake_save(const char *path) { (void) path; g_saves++; errno = ENOSPC; return g_save_ok; }

/* A full disk: one try a minute, not one a second. */
static void test_save_retry_waits(void)
{
    beacon_table_saver s = {0};
    g_saves = 0;
    g_save_ok = false;
    for (int t = 0; t < 120; t++)
        TEST_ASSERT_FALSE(beacon_table_save(&s, "x", fake_save, 1000 + t));
    TEST_ASSERT_EQUAL_INT(2, g_saves);
    g_save_ok = true;
    TEST_ASSERT_FALSE(beacon_table_save(&s, "x", fake_save, 1119));
    TEST_ASSERT_TRUE(beacon_table_save(&s, "x", fake_save, 1120));
    TEST_ASSERT_TRUE(beacon_table_save(&s, "x", fake_save, 1121));   /* at once again */
    g_save_ok = false;
    TEST_ASSERT_FALSE(beacon_table_save(&s, "x", fake_save, 1122));
    g_save_ok = true;
    TEST_ASSERT_TRUE(beacon_table_save(&s, "x", fake_save, INFINITY)); /* shutting down */
}

static void test_gateways_full(void)
{
    for (int i = 0; i <= BEACON_GATEWAYS_MAX; i++)
    {
        char call[10];
        snprintf(call, sizeof call, "G%d", i);
        beacon_gateway g = gw(call, 7000000, "", 0, 1);
        beacon_gateway_heard_add(&g, 100 + i);
    }
    static beacon_gateway_heard all[BEACON_GATEWAYS_MAX + 1];
    TEST_ASSERT_EQUAL_INT(BEACON_GATEWAYS_MAX, beacon_gateways(all, BEACON_GATEWAYS_MAX + 1));
    for (int i = 0; i < BEACON_GATEWAYS_MAX; i++)
        TEST_ASSERT_NOT_EQUAL(0, strcmp("G0", all[i].callsign));   /* the oldest went */
}

static void test_gateways_legacy_mask(void)
{
    char path[300];
    snprintf(path, sizeof path, "%s/legacy.tsv", g_dir);
    FILE *f = fopen(path, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("K6ORJ\t7102500\tCM87\t2300\t40\t1001.500\n"
          "AB1\t0\t-\t0\t800000000000000a\t999.000\n"
          "BAD\t0\t-\t0\t1002.000\t6:1001.000,broken\n", f);
    fclose(f);
    for (int i = 0; i < 2; i++)
    {
        beacon_gateways_reset();
        TEST_ASSERT_TRUE(beacon_gateways_load(path));
        beacon_gateway_heard g[3];
        TEST_ASSERT_EQUAL_INT(2, beacon_gateways(g, 3));
        TEST_ASSERT_EQUAL_DOUBLE(1001.5, g[0].heard_at);
        TEST_ASSERT_EQUAL_HEX64(1ull << 6, g[0].services);
        TEST_ASSERT_EQUAL_DOUBLE(999, g[1].heard_at);
        TEST_ASSERT_EQUAL_HEX64(0x800000000000000aULL, g[1].services);
        TEST_ASSERT_TRUE(beacon_gateways_save(path));
    }
}

static void test_gateways_save_load(void)
{
    beacon_gateway a = gw("K6ORJ", 7102500, "CM87", 2300, 6);
    beacon_gateway_heard_add(&a, 1000.5);
    beacon_gateway b = gw("K6ORJ", 7102500, "CM87", 2300, 63);
    beacon_gateway_heard_add(&b, 1001);
    beacon_gateway c = gw("AB1", 0, "", 0, 0);
    beacon_gateway_heard_add(&c, 999);

    char path[300];
    snprintf(path, sizeof path, "%s/gateways.tsv", g_dir);
    TEST_ASSERT_TRUE(beacon_gateways_save(path));
    beacon_gateways_reset();
    TEST_ASSERT_TRUE(beacon_gateways_load(path));

    beacon_gateway_heard g[4];
    TEST_ASSERT_EQUAL_INT(2, beacon_gateways(g, 4));
    TEST_ASSERT_EQUAL_STRING("K6ORJ", g[0].callsign);
    TEST_ASSERT_EQUAL_UINT32(7102500, g[0].frequency_hz);
    TEST_ASSERT_EQUAL_STRING("CM87", g[0].grid);
    TEST_ASSERT_EQUAL_INT(2300, g[0].bandwidth_hz);
    TEST_ASSERT_EQUAL_HEX64(1ull << 6 | 1ull << 63, g[0].services);
    TEST_ASSERT_EQUAL_DOUBLE(1001, g[0].heard_at);
    TEST_ASSERT_EQUAL_STRING("AB1", g[1].callsign);
    TEST_ASSERT_EQUAL_STRING("", g[1].grid);
    TEST_ASSERT_EQUAL_UINT32(0, g[1].frequency_hz);

    FILE *f = fopen(path, "a");                 /* lines that don't parse are skipped */
    TEST_ASSERT_NOT_NULL(f);
    fputs("garbage\n", f);
    fputs("bad call\t1\t-\t0\t0\t1.0\n", f);
    fclose(f);
    beacon_gateways_reset();
    TEST_ASSERT_TRUE(beacon_gateways_load(path));
    TEST_ASSERT_EQUAL_INT(2, beacon_gateways(g, 4));

    beacon_gateways_reset();
    snprintf(path, sizeof path, "%s/none.tsv", g_dir);
    TEST_ASSERT_FALSE(beacon_gateways_load(path));
    TEST_ASSERT_EQUAL_INT(0, beacon_gateways(g, 4));
}

/* The SOS that also goes over UUCP or NNCP: the compact beacon the
 * station would send now, with any code up to "emergency over". */
static void test_build_now(void)
{
    beacon_config c = cfg();
    beacon_reconfigure(&c);
    memset(&g_gps, 0, sizeof g_gps);
    uint8_t f[BEACON_COMPACT_BYTES];
    TEST_ASSERT_EQUAL_INT(BEACON_E_NO_SOURCE, beacon_build_now(2, f, sizeof f));   /* no position */

    c.has_fixed = true;
    c.fixed_lat = 4.5;
    c.fixed_lon = -75.7;
    beacon_reconfigure(&c);
    TEST_ASSERT_EQUAL_INT(BEACON_COMPACT_BYTES, beacon_build_now(BEACON_EMERGENCY_OVER, f, sizeof f));
    beacon b;
    TEST_ASSERT_EQUAL_INT(0, beacon_decode(f, sizeof f, &b));
    TEST_ASSERT_EQUAL_STRING("N0CALL-7", b.callsign);
    TEST_ASSERT_EQUAL_INT(BEACON_EMERGENCY_OVER, b.emergency);
    TEST_ASSERT_EQUAL_INT32(45000000, b.lat_e7);
    TEST_ASSERT_EQUAL_INT(BEACON_E_RANGE, beacon_build_now(BEACON_EMERGENCY_COMPACT_MAX + 1, f, sizeof f));
    TEST_ASSERT_EQUAL_INT(BEACON_E_RANGE, beacon_build_now(-1, f, sizeof f));
}

static void test_queued_into_log(void)
{
    beacon b = heard("B0AC", 4.5, 2);
    uint8_t f[BEACON_COMPACT_BYTES];
    TEST_ASSERT_EQUAL_INT(BEACON_COMPACT_BYTES, beacon_encode(&b, f, sizeof f));
    TEST_ASSERT_EQUAL_INT(0, beacon_on_queued_frame(f, sizeof f, "nncp", 0));
    char *json = digi_log_last_json(1);
    TEST_ASSERT_NOT_NULL(json);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(json, "emergency 2 via nncp"), json);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(json, "\"radio_mode\":null"), json);   /* not heard on the air */
    free(json);
    beacon_station s[4];
    TEST_ASSERT_EQUAL_INT(1, beacon_stations(s, 4));
    TEST_ASSERT_EQUAL_STRING("B0AC", s[0].callsign);
    TEST_ASSERT_EQUAL_INT(2, s[0].emergency);

    uint8_t junk[BEACON_COMPACT_BYTES] = { 0xE0 };
    TEST_ASSERT_EQUAL_INT(BEACON_E_CALLSIGN, beacon_on_queued_frame(junk, sizeof junk, NULL, 0));
}

static void put(const char *dir, const char *name, const void *data, size_t len)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *fp = fopen(path, "wb");
    TEST_ASSERT_NOT_NULL(fp);
    TEST_ASSERT_EQUAL_size_t(len, fwrite(data, 1, len, fp));
    fclose(fp);
}

static bool there(const char *dir, const char *name)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    return access(path, F_OK) == 0;
}

/* What dec_beacon leaves: taken, as heard; what isn't a beacon: removed;
 * what is still being written, and what isn't a file: left alone. */
static void test_drop_scan(void)
{
    char drop[300];
    snprintf(drop, sizeof drop, "%s/drop", g_dir);
    TEST_ASSERT_EQUAL_INT(0, beacon_drop_scan(drop, 16));      /* no directory yet */
    TEST_REQUIRE(mkdir(drop, 0770) == 0);

    beacon b = heard("B0AD", 3.0, 1);
    uint8_t f[BEACON_COMPACT_BYTES], big[100] = {0};
    TEST_ASSERT_EQUAL_INT(BEACON_COMPACT_BYTES, beacon_encode(&b, f, sizeof f));
    memcpy(big, f, sizeof f);
    put(drop, "uucp-1.000000001-42", f, sizeof f);
    put(drop, ".uucp-1.000000002-43", f, sizeof f);   /* still being written */
    put(drop, "nncp-1.000000003-44", "abc", 3);
    put(drop, "queue-1.000000004-45", big, sizeof big);
    char sub[400];
    snprintf(sub, sizeof sub, "%s/a-directory", drop);
    TEST_REQUIRE(mkdir(sub, 0770) == 0);

    TEST_ASSERT_EQUAL_INT(3, beacon_drop_scan(drop, 16));
    TEST_ASSERT_FALSE(there(drop, "uucp-1.000000001-42"));
    TEST_ASSERT_FALSE(there(drop, "nncp-1.000000003-44"));
    TEST_ASSERT_FALSE(there(drop, "queue-1.000000004-45"));
    TEST_ASSERT_TRUE(there(drop, ".uucp-1.000000002-43"));
    TEST_ASSERT_TRUE(there(drop, "a-directory"));

    beacon_station s[4];
    TEST_ASSERT_EQUAL_INT(1, beacon_stations(s, 4));
    TEST_ASSERT_EQUAL_STRING("B0AD", s[0].callsign);
    char *json = digi_log_last_json(1);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(json, "via uucp"), json);
    free(json);

    /* At most max per scan. */
    put(drop, "uucp-2", f, sizeof f);
    put(drop, "uucp-3", f, sizeof f);
    TEST_ASSERT_EQUAL_INT(1, beacon_drop_scan(drop, 1));
    TEST_ASSERT_EQUAL_INT(1, beacon_drop_scan(drop, 1));
    TEST_ASSERT_EQUAL_INT(0, beacon_drop_scan(drop, 1));
}

/* An SOS and its "emergency over" apply in the order they were sent, by
 * the time in dec_beacon's names, whatever order they arrive in. */
static void test_drop_order(void)
{
    char drop[300];
    snprintf(drop, sizeof drop, "%s/order", g_dir);
    TEST_REQUIRE(mkdir(drop, 0770) == 0);
    beacon sos = heard("B0AE", 3.0, 1), over = heard("B0AE", 3.0, BEACON_EMERGENCY_OVER);
    uint8_t fs[BEACON_COMPACT_BYTES], fo[BEACON_COMPACT_BYTES];
    TEST_ASSERT_EQUAL_INT(BEACON_COMPACT_BYTES, beacon_encode(&sos, fs, sizeof fs));
    TEST_ASSERT_EQUAL_INT(BEACON_COMPACT_BYTES, beacon_encode(&over, fo, sizeof fo));

    /* in one scan: the "over" sorts after the SOS, though its name sorts first */
    put(drop, "nncp-1700000002000-9.0-1", fo, sizeof fo);
    put(drop, "uucp-1700000001000-9.0-2", fs, sizeof fs);
    TEST_ASSERT_EQUAL_INT(2, beacon_drop_scan(drop, 16));
    beacon_station s[4];
    TEST_ASSERT_EQUAL_INT(1, beacon_stations(s, 4));
    TEST_ASSERT_EQUAL_INT(BEACON_EMERGENCY_OVER, s[0].emergency);

    /* across scans: an SOS sent before the "over" doesn't undo it */
    put(drop, "uucp-1700000000500-9.0-3", fs, sizeof fs);
    TEST_ASSERT_EQUAL_INT(1, beacon_drop_scan(drop, 16));
    TEST_ASSERT_EQUAL_INT(1, beacon_stations(s, 4));
    TEST_ASSERT_EQUAL_INT(BEACON_EMERGENCY_OVER, s[0].emergency);
}

/* A file that cannot be removed is handled once and then left alone, not
 * again every second; an unfinished one dec_beacon left long ago goes. */
static void test_drop_stuck_and_stale(void)
{
    char drop[300];
    snprintf(drop, sizeof drop, "%s/stuck", g_dir);
    TEST_REQUIRE(mkdir(drop, 0770) == 0);
    beacon b = heard("B0AF", 3.0, 1);
    uint8_t f[BEACON_COMPACT_BYTES];
    TEST_ASSERT_EQUAL_INT(BEACON_COMPACT_BYTES, beacon_encode(&b, f, sizeof f));

    put(drop, ".uucp-1-9.0-1", f, sizeof f);
    char path[512];
    snprintf(path, sizeof path, "%s/.uucp-1-9.0-1", drop);
    struct utimbuf old = { .actime = 1, .modtime = 1 };
    TEST_REQUIRE(utime(path, &old) == 0);
    put(drop, "uucp-1700000000000-9.0-2", f, sizeof f);

    TEST_REQUIRE(chmod(drop, 0550) == 0);   /* nothing can be removed */
    if (access(path, W_OK) == 0 && geteuid() == 0)
    {
        chmod(drop, 0770);
        TEST_IGNORE_MESSAGE("root removes files from a read-only directory");
    }
    uint64_t id = digi_log_latest_id();
    TEST_ASSERT_EQUAL_INT(1, beacon_drop_scan(drop, 16));
    TEST_ASSERT_TRUE(digi_log_latest_id() > id);
    id = digi_log_latest_id();
    TEST_ASSERT_EQUAL_INT(0, beacon_drop_scan(drop, 16));   /* not again */
    TEST_ASSERT_EQUAL_UINT64(id, digi_log_latest_id());

    TEST_REQUIRE(chmod(drop, 0770) == 0);
    beacon_drop_scan(drop, 16);
    TEST_ASSERT_FALSE(there(drop, ".uucp-1-9.0-1"));        /* the unfinished one, long ago */
}

static void test_emergency_codes(void)
{
    TEST_ASSERT_EQUAL_INT(0, beacon_set_emergency(2));
    TEST_ASSERT_EQUAL_INT(2, beacon_emergency());
    TEST_ASSERT_EQUAL_INT(EINVAL, beacon_set_emergency(31));   /* "over" is sent by clearing */
    TEST_ASSERT_EQUAL_INT(EINVAL, beacon_set_emergency(-1));
    TEST_ASSERT_EQUAL_INT(0, beacon_set_emergency(0));
    TEST_ASSERT_EQUAL_INT(0, beacon_emergency());
}

int main(void)
{
    const char *t = getenv("TMPDIR");
    snprintf(g_dir, sizeof g_dir, "%s/beacon-tx-XXXXXX", t && t[0] ? t : "/tmp");
    TEST_REQUIRE(mkdtemp(g_dir));
    digi_log_set_dir(g_dir);

    UNITY_BEGIN();
    RUN_TEST(test_position_sources);
    RUN_TEST(test_build_frame);
    RUN_TEST(test_intervals);
    RUN_TEST(test_stations_table);
    RUN_TEST(test_table_full);
    RUN_TEST(test_received_into_log);
    RUN_TEST(test_gateway_received);
    RUN_TEST(test_gateway_services_collect);
    RUN_TEST(test_gateway_service_dropped);
    RUN_TEST(test_gateway_all_services_saved);
    RUN_TEST(test_save_retry_waits);
    RUN_TEST(test_gateways_full);
    RUN_TEST(test_gateways_save_load);
    RUN_TEST(test_gateways_legacy_mask);
    RUN_TEST(test_build_now);
    RUN_TEST(test_queued_into_log);
    RUN_TEST(test_drop_scan);
    RUN_TEST(test_drop_order);
    RUN_TEST(test_drop_stuck_and_stale);
    RUN_TEST(test_emergency_codes);
    int rc = UNITY_END();

    char cmd[300];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", g_dir);
    if (system(cmd)) {}
    return rc;
}
