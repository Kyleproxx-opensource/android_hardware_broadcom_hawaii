/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * gps_test <library> <empty folder> [random messages]
 *
 * Takes the place of glgps, and prints what a GPS HAL sends to it and what it tells Android. The
 * output of two libraries can be compared. Runs as root, and does not disturb the real glgps: the
 * folder hides /data for this program only. With a number it sends that many damaged messages too.
 */
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#include <vector>

#include <hardware/gps.h>

#include "message.h"

static const char *TO_SERVICE = "/data/.gps.interface.pipe.to_gpsd";
static const char *TO_HAL = "/data/.gps.interface.pipe.to_jni";

static int sIn = -1, sOut = -1;
static pthread_mutex_t sPrint = PTHREAD_MUTEX_INITIALIZER;
static bool sQuiet;

#define PRINT(...) do { \
        pthread_mutex_lock(&sPrint); \
        if (!sQuiet) \
            printf(__VA_ARGS__); \
        fflush(stdout); \
        pthread_mutex_unlock(&sPrint); \
    } while (0)

static bool readAll(void *data, size_t size)
{
    uint8_t *p = (uint8_t *)data;
    while (size) {
        ssize_t n = read(sIn, p, size);
        if (n <= 0)
            return false;
        p += n;
        size -= n;
    }
    return true;
}

static void *service(void *)
{
    uint32_t length;
    while (readAll(&length, 4)) {
        std::vector<uint8_t> data(length - 4);
        if (!readAll(data.data(), data.size()))
            break;
        uint32_t sum = 0;
        for (size_t i = 0; i < data.size(); i++)
            sum = sum * 31 + data[i];
        uint32_t *words = (uint32_t *)data.data();
        pthread_mutex_lock(&sPrint);
        if (!sQuiet) {
            printf("  sent %u/%#x, %u bytes, sum %08x:", words[1], words[3], length, sum);
            for (size_t i = 16; i < data.size() && i < 112; i += 4)
                printf(" %x", words[i / 4]);
            printf("\n");
        }
        fflush(stdout);
        pthread_mutex_unlock(&sPrint);
    }
    PRINT("  closed\n");
    return NULL;
}

static pthread_t sService;

static void connectService()
{
    mkfifo(TO_SERVICE, 0660);
    mkfifo(TO_HAL, 0660);
    sIn = open(TO_SERVICE, O_RDONLY);
    sOut = open(TO_HAL, O_WRONLY);
    pthread_create(&sService, NULL, service, NULL);
}

/* What the HAL calls */

static void onLocation(GpsLocation *l)
{
    PRINT("  location %x %f %f %f %f %f %f %lld\n", l->flags, l->latitude, l->longitude,
          l->altitude, l->speed, l->bearing, l->accuracy, l->timestamp);
}
static void onStatus(GpsStatus *s) { PRINT("  status %d\n", s->status); }
static void onSvStatus(GpsSvStatus *s)
{
    PRINT("  satellites %d: %d %f %f %f, masks %x %x %x\n", s->num_svs, s->sv_list[1].prn,
          s->sv_list[1].snr, s->sv_list[1].elevation, s->sv_list[1].azimuth, s->ephemeris_mask,
          s->almanac_mask, s->used_in_fix_mask);
}
static void onNmea(GpsUtcTime t, const char *text, int length)
{
    PRINT("  nmea %lld %.*s\n", t, length, text);
}
static void onCapabilities(uint32_t c) { PRINT("  capabilities %x\n", c); }
static void onAcquire() { PRINT("  acquire wakelock\n"); }
static void onRelease() { PRINT("  release wakelock\n"); }
static void onUtcTime() { PRINT("  request time\n"); }
static void onXtra() { PRINT("  request assistance data\n"); }
static void onAGpsStatus(AGpsStatus *s)
{
    PRINT("  agps status %d %d %x\n", s->type, s->status, s->ipaddr);
}
static void onNi(GpsNiNotification *n)
{
    PRINT("  ni %d %d %x %d %d %s %s %d %d\n", n->notification_id, n->ni_type, n->notify_flags,
          n->timeout, n->default_response, n->requestor_id, n->text, n->requestor_id_encoding,
          n->text_encoding);
}
static void onSetId(uint32_t flags) { PRINT("  request setid %x\n", flags); }
static void onRefLoc(uint32_t flags) { PRINT("  request cell %x\n", flags); }

struct Start { void (*function)(void *); void *arg; };
static void *run(void *arg)
{
    Start *s = (Start *)arg;
    s->function(s->arg);
    return NULL;
}
static pthread_t createThread(const char *, void (*start)(void *), void *arg)
{
    pthread_t thread;
    pthread_create(&thread, NULL, run, new Start{start, arg});
    return thread;
}

static void step(const char *name)
{
    usleep(120000);
    PRINT("%s\n", name);
}

static void tell(OutMessage message)
{
    message.send(sOut);
    usleep(30000);
}

static OutMessage extension(int number, const void *data, uint32_t size)
{
    OutMessage m(FROM_EXTENSION, number);
    m.addInt(-1).addInt(-1).addPointer(0).addBytes(&size, 4);
    if (size)
        m.addBytes(data, size);
    return m;
}

static void damaged(int count)
{
    srand(1);
    for (int i = 0; i < count; i++) {
        std::vector<uint32_t> w;
        int words = rand() % 40;
        w.push_back(4 * (words + 5));
        w.push_back(0x5245ff02);
        w.push_back(rand() % 4 ? 1 + 2 * (rand() % 2) : rand());
        w.push_back(0x5245ff02);
        w.push_back(w[2] == 1 ? 0x100 + rand() % 15 : rand() % 0x30);
        static const uint32_t sizes[] = { 0, 1, 2, 4, 8, 12, 0x38, 0x294, 0x1120, 0xffffffff,
                                          0xfffffffd, 0x7fffffff };
        for (int k = 0; k < words; k++)
            w.push_back(rand() % 2 ? sizes[rand() % 12] :
                        rand() % 2 ? 0x5245ff00u + rand() % 10 : (uint32_t)rand());
        if (write(sOut, w.data(), 4 * w.size()) < 0)
            break;
    }
}

int main(int argc, char **argv)
{
    if (argc < 3)
        return 1;
    signal(SIGPIPE, SIG_IGN);
    void *lib = dlopen(argv[1], RTLD_NOW);
    if (!lib) {
        printf("%s\n", dlerror());
        return 1;
    }
    if (unshare(CLONE_NEWNS) || mount("none", "/", NULL, MS_REC | MS_PRIVATE, NULL) ||
        mount(argv[2], "/data", NULL, MS_BIND, NULL)) {
        printf("cannot hide /data: %s\n", strerror(errno));
        return 1;
    }

    hw_module_t *module = (hw_module_t *)dlsym(lib, HAL_MODULE_INFO_SYM_AS_STR);
    hw_device_t *device = NULL;
    if (!module || module->methods->open(module, GPS_HARDWARE_MODULE_ID, &device))
        return 1;
    const GpsInterface *gps = ((gps_device_t *)device)->get_gps_interface((gps_device_t *)device);

    static GpsCallbacks callbacks;
    callbacks.size = sizeof(callbacks);
    callbacks.location_cb = onLocation;
    callbacks.status_cb = onStatus;
    callbacks.sv_status_cb = onSvStatus;
    callbacks.nmea_cb = onNmea;
    callbacks.set_capabilities_cb = onCapabilities;
    callbacks.acquire_wakelock_cb = onAcquire;
    callbacks.release_wakelock_cb = onRelease;
    callbacks.create_thread_cb = createThread;
    callbacks.request_utc_time_cb = onUtcTime;
    PRINT("init\n");
    if (gps->init(&callbacks))
        return 1;
    static GpsXtraCallbacks xtraCallbacks = { onXtra, createThread };
    static AGpsCallbacks agpsCallbacks = { onAGpsStatus, createThread };
    static GpsNiCallbacks niCallbacks = { onNi, createThread };
    static AGpsRilCallbacks rilCallbacks = { onSetId, onRefLoc, createThread };
    const GpsXtraInterface *xtra =
            (const GpsXtraInterface *)gps->get_extension(GPS_XTRA_INTERFACE);
    const AGpsInterface *agps = (const AGpsInterface *)gps->get_extension(AGPS_INTERFACE);
    const GpsNiInterface *ni = (const GpsNiInterface *)gps->get_extension(GPS_NI_INTERFACE);
    const AGpsRilInterface *ril = (const AGpsRilInterface *)gps->get_extension(AGPS_RIL_INTERFACE);
    if (!xtra || !agps || !ni || !ril)
        return 1;
    xtra->init(&xtraCallbacks);
    agps->init(&agpsCallbacks);
    ni->init(&niCallbacks);
    ril->init(&rilCallbacks);
    connectService();

    if (argc > 3) {
        usleep(200000);
        sQuiet = true;
        damaged(atoi(argv[3]));
        usleep(500000);
        sQuiet = false;
        PRINT("damaged messages are over\n");
        uint32_t capabilities = 0x17;
        tell(OutMessage(FROM_INTERFACE, GPS_CAPABILITIES).addBytes(&capabilities, 4));
        usleep(300000);
        _exit(0);
    }

    step("server");
    agps->set_server(AGPS_TYPE_SUPL, "supl.example.com", 7276);
    step("position mode");
    gps->set_position_mode(GPS_POSITION_MODE_MS_BASED, GPS_POSITION_RECURRENCE_PERIODIC, 1000, 0,
                           0);
    step("start");
    gps->start();
    step("time");
    gps->inject_time(1483228800123LL, 456789012LL, 35);
    step("bad time");
    gps->inject_time(1483228800123LL, 456789012LL, 5000);
    step("location");
    gps->inject_location(-12.5, 34.25, 1500);
    step("delete");
    gps->delete_aiding_data(GPS_DELETE_EPHEMERIS | GPS_DELETE_TIME);
    step("assistance data");
    std::vector<char> data(76011);
    for (size_t i = 0; i < data.size(); i++)
        data[i] = i * 7 + i / 256;
    xtra->inject_xtra_data(data.data(), data.size());
    step("data connection");
    agps->data_conn_open("internet");
    agps->data_conn_closed();
    agps->data_conn_failed();
    step("ni response");
    ni->respond(77, GPS_NI_RESPONSE_DENY);
    step("network");
    ril->update_network_state(1, AGPS_RIL_NETWORK_TYPE_MOBILE, 0, "extra");
    ril->update_network_state(0, AGPS_RIL_NETWORK_TYPE_WIFI, 1, NULL);
    ril->update_network_availability(1, "internet");
    step("set id");
    ril->set_set_id(AGPS_SETID_TYPE_IMSI, "001010123456789");
    step("ni message");
    uint8_t text[11] = { 0, 11, 1, 2, 3, 4, 5, 6, 7, 8, 9 };
    ril->ni_message(text, sizeof(text));

    step("callbacks");
    GpsLocation location;
    memset(&location, 0, sizeof(location));
    location.size = sizeof(location);
    location.flags = 0x1f;
    location.latitude = -12.5;
    location.longitude = 34.25;
    location.altitude = 100;
    location.speed = 1.5;
    location.bearing = 90;
    location.accuracy = 4;
    location.timestamp = 1483228800123LL;
    tell(OutMessage(FROM_INTERFACE, GPS_LOCATION).addBytes(&location, sizeof(location)));
    GpsStatus status = { sizeof(GpsStatus), GPS_STATUS_ENGINE_ON };
    tell(OutMessage(FROM_INTERFACE, GPS_STATUS).addBytes(&status, sizeof(status)));
    struct {
        uint32_t size;
        int32_t count;
        struct { uint32_t size; int32_t prn; float snr, elevation, azimuth; } list[32];
        uint32_t ephemeris, almanac, used;
    } sv;
    memset(&sv, 0, sizeof(sv));
    sv.size = sizeof(sv);
    sv.count = 2;
    sv.list[1] = { sizeof(sv.list[1]), 17, 33.5, 45, 270 };
    sv.ephemeris = 0x10000;
    sv.almanac = 0x10001;
    sv.used = 0x10000;
    tell(OutMessage(FROM_INTERFACE, GPS_SV_STATUS).addBytes(&sv, sizeof(sv)));
    static const char sentence[] = "$GPGGA,,,,,,0,00,,,M,,M,,*66";
    int64_t time = 1483228800123LL;
    tell(OutMessage(FROM_INTERFACE, GPS_NMEA).addBytes(&time, 8).addInt(sizeof(sentence) - 1)
                 .addBytes(sentence, sizeof(sentence) - 1));
    uint32_t word = 0x17;
    tell(OutMessage(FROM_INTERFACE, GPS_CAPABILITIES).addBytes(&word, 4));
    tell(OutMessage(FROM_INTERFACE, GPS_ACQUIRE_WAKELOCK));
    tell(OutMessage(FROM_INTERFACE, GPS_RELEASE_WAKELOCK));
    tell(OutMessage(FROM_INTERFACE, GPS_REQUEST_UTC_TIME));
    tell(OutMessage(FROM_INTERFACE, XTRA_DOWNLOAD_REQUEST));
    struct { uint32_t size; uint16_t type, status; uint32_t ip; } as = { 12, 1, 2, 0x0100007f };
    tell(OutMessage(FROM_INTERFACE, AGPS_STATUS).addBytes(&as, sizeof(as)));
    static GpsNiNotification n;
    n.size = sizeof(n);
    n.notification_id = 5;
    n.ni_type = GPS_NI_TYPE_UMTS_SUPL;
    n.notify_flags = 3;
    n.timeout = 30;
    strcpy(n.requestor_id, "somebody");
    strcpy(n.text, "asks");
    tell(OutMessage(FROM_INTERFACE, NI_NOTIFY).addBytes(&n, sizeof(n)));
    word = 1;
    tell(OutMessage(FROM_INTERFACE, RIL_REQUEST_SETID).addBytes(&word, 4));

    step("extensions");
    tell(extension(EXT_REQUEST_UTC_TIME, NULL, 0));
    tell(extension(EXT_NI_MESSAGE, text, sizeof(text)));
    tell(extension(EXT_NI_NOTIFY, &n, sizeof(n)));
    tell(extension(EXT_ACQUIRE_WAKELOCK, NULL, 0));
    tell(extension(EXT_RELEASE_WAKELOCK, NULL, 0));

    step("cell for the service");
    AGpsRefLocation cell;
    memset(&cell, 0, sizeof(cell));
    cell.type = AGPS_REF_LOCATION_TYPE_GSM_CELLID;
    cell.u.cellID.type = cell.type;
    cell.u.cellID.mcc = 1;
    cell.u.cellID.mnc = 2;
    cell.u.cellID.lac = 0x1234;
    cell.u.cellID.cid = 0x5678;
    tell(OutMessage(FROM_INTERFACE, RIL_REQUEST_REFLOC).addBytes(&word, 4));
    ril->set_ref_location(&cell, sizeof(cell));
    usleep(100000);
    step("cell for SUPL");
    tell(extension(EXT_REQUEST_CELL, NULL, 0));
    ril->set_ref_location(&cell, sizeof(cell));

    step("service ends and comes back");
    close(sOut);
    /* The reader ends once the HAL closes its side. */
    pthread_join(sService, NULL);
    close(sIn);
    connectService();
    usleep(500000);
    step("stop");
    gps->stop();
    step("end");
    _exit(0);
}
