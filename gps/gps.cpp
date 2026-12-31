/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * GPS HAL. The work is done by glgps, Broadcom's GPS service. This passes Android's requests to it
 * and its answers back, through two named pipes.
 *
 * glgps may start later than Android, or again after a crash. What it has to know (the server for
 * assistance data, the mode, and whether to search) is kept here and sent on each connection.
 */
#define LOG_TAG "gps_hawaii"

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <string>

#include <hardware/gps.h>
#include <log/log.h>

#include "message.h"

#define PIPE_TO_SERVICE "/data/.gps.interface.pipe.to_gpsd"
#define PIPE_TO_HAL "/data/.gps.interface.pipe.to_jni"

/* How long a request waits for the connection */
static const int CONNECT_TIMEOUT_MS = 1000;
/* A time that may be more than this wrong is no help. */
static const int MAX_TIME_UNCERTAINTY_MS = 2000;

/* What glgps takes and sends as blocks of bytes has the layout of Android 4. */
struct ServiceSvInfo {
    uint32_t size;
    int32_t prn;
    float snr, elevation, azimuth;
};

struct ServiceSvStatus {
    uint32_t size;
    int32_t count;
    ServiceSvInfo list[32];
    uint32_t ephemeris, almanac, used;
};

struct ServiceAGpsStatus {
    uint32_t size;
    uint16_t type;
    uint16_t status;
    uint32_t ipaddr;
};

struct ServiceRefLocation {
    uint16_t type;
    uint16_t pad;
    union {
        struct {
            uint16_t type;
            uint16_t mcc, mnc, lac;
            uint32_t cid;
        } cell;
        uint8_t mac[6];
    };
};

struct ServiceSuplServer {
    uint16_t type;
    char host[258];
    int32_t port;
    int32_t ssl;
};

struct ServiceCell {
    uint32_t type;      /* 1: GSM, 2: UMTS */
    uint32_t flags;
    uint16_t mcc, mnc;
    union {
        struct {
            uint16_t lac, cid;
        } gsm;
        uint32_t umtsCid;
    };
    uint8_t neighbours[0x24fc - 0x10];
    uint32_t valid;
};

static_assert(sizeof(GpsLocation) == 0x38, "GpsLocation is not what glgps sends");
static_assert(sizeof(GpsNiNotification) == 0x1120, "GpsNiNotification is not what glgps sends");
static_assert(sizeof(ServiceSvStatus) == 0x294, "ServiceSvStatus");
static_assert(GPS_MAX_SVS >= 32, "GpsSvStatus has no place for all satellites");
static_assert(sizeof(ServiceAGpsStatus) == 12, "ServiceAGpsStatus");
static_assert(sizeof(ServiceRefLocation) == 16, "ServiceRefLocation");
static_assert(sizeof(ServiceSuplServer) == 0x10c, "ServiceSuplServer");
static_assert(sizeof(ServiceCell) == 0x2500, "ServiceCell");

/* Set once by Android before anything is sent that they answer */
static GpsCallbacks *sGps;
static GpsXtraCallbacks *sXtra;
static AGpsCallbacks *sAGps;
static GpsNiCallbacks *sNi;
static AGpsRilCallbacks *sRil;

/* sLock guards the connection and the state below. sSendLock is held while writing, and is taken
 * first. It keeps messages whole, and the state on a new connection ahead of new requests. */
static pthread_mutex_t sSendLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t sLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sConnectedCond;
static int sFd = -1;
static pthread_t sThread;
static bool sThreadRuns;

static struct {
    bool started;

    bool hasServer;
    uint16_t serverType;
    std::string serverHost;
    int serverPort;

    bool hasMode;
    uint32_t mode, recurrence, interval;

    bool hasNetwork;
    int connected, networkType, roaming;
    std::string networkInfo;
    bool hasNetworkInfo;

    bool cellForRil, cellForSupl;   /* who asked for the cell */
} sState;

/* Only used by the thread that reads */
enum { WAKE_GPS = 1, WAKE_MODEM = 2 };
static unsigned sWakeLocks;

/* With sSendLock held */
static int sendLocked(int fd, OutMessage &message)
{
    int ret = message.send(fd);
    if (ret)
        ALOGE("Cannot write to glgps: %s", strerror(-ret));
    return ret;
}

static int sendMessage(OutMessage &message, bool wait = true)
{
    pthread_mutex_lock(&sLock);
    if (sFd < 0 && wait && sThreadRuns && !pthread_equal(pthread_self(), sThread)) {
        struct timespec until;
        clock_gettime(CLOCK_MONOTONIC, &until);
        until.tv_sec += CONNECT_TIMEOUT_MS / 1000;
        while (sFd < 0 && pthread_cond_timedwait(&sConnectedCond, &sLock, &until) == 0)
            ;
    }
    pthread_mutex_unlock(&sLock);

    pthread_mutex_lock(&sSendLock);
    pthread_mutex_lock(&sLock);
    int fd = sFd;
    pthread_mutex_unlock(&sLock);
    int ret = -ENOTCONN;
    if (fd >= 0)
        ret = sendLocked(fd, message);
    else
        ALOGW("glgps is not there");
    pthread_mutex_unlock(&sSendLock);
    return ret ? -1 : 0;
}

static OutMessage extension(int number, const void *data, size_t size)
{
    /* The three numbers are for requests that wait for an answer. */
    OutMessage message(TO_EXTENSION, number);
    message.addInt(-1).addInt(-1).addPointer(0);
    uint32_t count = data ? size : 0;
    message.addBytes(&count, sizeof(count));
    if (count)
        message.addBytes(data, count);
    return message;
}

static int sendExtension(int number, const void *data, size_t size)
{
    OutMessage message = extension(number, data, size);
    return sendMessage(message);
}

static int sendSimple(int number)
{
    OutMessage message(TO_INTERFACE, number);
    return sendMessage(message);
}

static OutMessage suplServerMessage(uint16_t type, const std::string &host, int port)
{
    ServiceSuplServer server;
    memset(&server, 0, sizeof(server));
    server.type = type;
    strncpy(server.host, host.c_str(), 255);
    server.port = port;
    return extension(EXT_SUPL_SERVER, &server, sizeof(server));
}

static OutMessage serverMessage(uint16_t type, const std::string &host, int port)
{
    OutMessage message(TO_INTERFACE, AGPS_SET_SERVER);
    message.addBytes(&type, sizeof(type)).addString(host.c_str()).addInt(port);
    return message;
}

static OutMessage modeMessage(uint32_t mode, uint32_t recurrence, uint32_t interval)
{
    /* glgps gets no wish for the accuracy, and is to find the position at once. */
    const uint32_t accuracy = 0xffffffff, time = 1;
    OutMessage message(TO_INTERFACE, GPS_SET_POSITION_MODE);
    message.addBytes(&mode, 4).addBytes(&recurrence, 4).addBytes(&interval, 4);
    message.addBytes(&accuracy, 4).addBytes(&time, 4);
    return message;
}

static void reportStatus(GpsStatusValue value)
{
    GpsStatus status;
    memset(&status, 0, sizeof(status));
    status.size = sizeof(status);
    status.status = value;
    if (sGps && sGps->status_cb)
        sGps->status_cb(&status);
}

static void wakeLock(unsigned who, bool hold)
{
    unsigned before = sWakeLocks;
    sWakeLocks = hold ? before | who : before & ~who;
    if (!sGps)
        return;
    if (!before && sWakeLocks)
        sGps->acquire_wakelock_cb();
    else if (before && !sWakeLocks)
        sGps->release_wakelock_cb();
}

static int sendNiMessage(const void *data, uint32_t size)
{
    if (!data || !size)
        return -1;
    sendExtension(EXT_SEND_NI_MESSAGE, data, size);
    OutMessage message(TO_INTERFACE, RIL_NI_MESSAGE);
    message.addBytes(&size, sizeof(size)).addBytes(data, size);
    return sendMessage(message);
}

static int sendNetworkState(int connected, int type, int roaming, const char *info)
{
    OutMessage message(TO_INTERFACE, RIL_NETWORK_STATE);
    message.addInt(connected).addInt(type).addInt(roaming).addString(info);
    return sendMessage(message);
}

/* What comes from glgps */

static void onSvStatus(const ServiceSvStatus *from)
{
    GpsSvStatus status;
    memset(&status, 0, sizeof(status));
    status.size = sizeof(status);
    status.num_svs = from->count;
    for (int i = 0; i < from->count; i++) {
        GpsSvInfo *info = &status.sv_list[i];
        info->size = sizeof(*info);
        info->prn = from->list[i].prn;
        info->snr = from->list[i].snr;
        info->elevation = from->list[i].elevation;
        info->azimuth = from->list[i].azimuth;
    }
    status.ephemeris_mask = from->ephemeris;
    status.almanac_mask = from->almanac;
    status.used_in_fix_mask = from->used;
    if (sGps->sv_status_cb)
        sGps->sv_status_cb(&status);
}

static void onAGpsStatus(const ServiceAGpsStatus *from)
{
    AGpsStatus status;
    memset(&status, 0, sizeof(status));
    status.size = sizeof(status);
    status.type = from->type;
    status.status = from->status;
    status.ipaddr = from->ipaddr;
    struct sockaddr_in *address = (struct sockaddr_in *)&status.addr;
    address->sin_family = AF_INET;
    address->sin_addr.s_addr = from->ipaddr;
    if (sAGps && sAGps->status_cb)
        sAGps->status_cb(&status);
}

static void onNiNotify(const void *data)
{
    GpsNiNotification notification;
    memcpy(&notification, data, sizeof(notification));
    notification.requestor_id[sizeof(notification.requestor_id) - 1] = 0;
    notification.text[sizeof(notification.text) - 1] = 0;
    notification.extras[sizeof(notification.extras) - 1] = 0;
    if (sNi && sNi->notify_cb)
        sNi->notify_cb(&notification);
}

static void requestCell(bool forSupl, uint32_t flags)
{
    pthread_mutex_lock(&sLock);
    if (forSupl)
        sState.cellForSupl = true;
    else
        sState.cellForRil = true;
    pthread_mutex_unlock(&sLock);
    if (sRil && sRil->request_refloc)
        sRil->request_refloc(flags);
}

static bool onInterface(InMessage &m)
{
    switch (m.number()) {
    case GPS_LOCATION: {
        const void *data = m.readBytes(sizeof(GpsLocation));
        GpsLocation location;
        if (!m.complete() || !data)
            return false;
        memcpy(&location, data, sizeof(location));
        if (sGps->location_cb)
            sGps->location_cb(&location);
        return true;
    }
    case GPS_STATUS: {
        const void *data = m.readBytes(sizeof(GpsStatus));
        GpsStatus status;
        if (!m.complete() || !data)
            return false;
        memcpy(&status, data, sizeof(status));
        reportStatus(status.status);
        return true;
    }
    case GPS_SV_STATUS: {
        const void *data = m.readBytes(sizeof(ServiceSvStatus));
        ServiceSvStatus status;
        if (!m.complete() || !data)
            return false;
        memcpy(&status, data, sizeof(status));
        if (status.count < 0 || status.count > 32)
            return false;
        onSvStatus(&status);
        return true;
    }
    case GPS_NMEA: {
        GpsUtcTime time = 0;
        const void *data = m.readBytes(sizeof(time));
        if (data)
            memcpy(&time, data, sizeof(time));
        int length = m.readInt();
        const char *text = length > 0 ? (const char *)m.readBytes(length) : NULL;
        if (!m.complete())
            return false;
        if (text && sGps->nmea_cb)
            sGps->nmea_cb(time, text, length);
        return true;
    }
    case GPS_CAPABILITIES: {
        uint32_t capabilities = m.readWord();
        if (!m.complete())
            return false;
        if (sGps->set_capabilities_cb)
            sGps->set_capabilities_cb(capabilities);
        return true;
    }
    case GPS_ACQUIRE_WAKELOCK:
        wakeLock(WAKE_GPS, true);
        return true;
    case GPS_RELEASE_WAKELOCK:
        wakeLock(WAKE_GPS, false);
        return true;
    case GPS_REQUEST_UTC_TIME:
        if (sGps->request_utc_time_cb)
            sGps->request_utc_time_cb();
        return true;
    case XTRA_DOWNLOAD_REQUEST:
        if (sXtra && sXtra->download_request_cb)
            sXtra->download_request_cb();
        return true;
    case AGPS_STATUS: {
        const void *data = m.readBytes(sizeof(ServiceAGpsStatus));
        ServiceAGpsStatus status;
        if (!m.complete() || !data)
            return false;
        memcpy(&status, data, sizeof(status));
        onAGpsStatus(&status);
        return true;
    }
    case NI_NOTIFY: {
        const void *data = m.readBytes(sizeof(GpsNiNotification));
        if (!m.complete() || !data)
            return false;
        onNiNotify(data);
        return true;
    }
    case RIL_REQUEST_SETID: {
        uint32_t flags = m.readWord();
        if (!m.complete())
            return false;
        if (sRil && sRil->request_setid)
            sRil->request_setid(flags);
        return true;
    }
    case RIL_REQUEST_REFLOC: {
        uint32_t flags = m.readWord();
        if (!m.complete())
            return false;
        requestCell(false, flags);
        return true;
    }
    }
    return false;
}

static bool onExtension(InMessage &m)
{
    m.readInt();
    m.readInt();
    m.readPointer();
    uint32_t size = m.readWord();
    const void *data = size ? m.readBytes(size) : NULL;
    if (!m.complete())
        return false;

    switch (m.number()) {
    case EXT_REQUEST_NETWORK_STATE: {
        pthread_mutex_lock(&sLock);
        bool known = sState.hasNetwork;
        int connected = sState.connected, type = sState.networkType, roaming = sState.roaming;
        std::string info = sState.networkInfo;
        bool hasInfo = sState.hasNetworkInfo;
        pthread_mutex_unlock(&sLock);
        if (known)
            sendNetworkState(connected, type, roaming, hasInfo ? info.c_str() : NULL);
        return true;
    }
    case EXT_REQUEST_UTC_TIME:
        if (sGps->request_utc_time_cb)
            sGps->request_utc_time_cb();
        return true;
    case EXT_NI_MESSAGE:
        sendNiMessage(data, size);
        return true;
    case EXT_NI_NOTIFY:
        if (!data || size != sizeof(GpsNiNotification))
            return false;
        onNiNotify(data);
        return true;
    case EXT_ACQUIRE_WAKELOCK:
        wakeLock(WAKE_MODEM, true);
        return true;
    case EXT_RELEASE_WAKELOCK:
        wakeLock(WAKE_MODEM, false);
        return true;
    case EXT_REQUEST_CELL:
        requestCell(true, AGPS_RIL_REQUEST_REFLOC_CELLID);
        return true;
    case EXT_SV_STATUS:             /* satellites that Android's structure has no place for */
    case EXT_FACTORY_TEST_BEGIN:
    case EXT_FACTORY_TEST_END:
    case EXT_MS_ASSISTED:
        return true;
    }
    return false;
}

/* The connection */

static int openPipe(const char *path, int flags)
{
    if (mkfifo(path, 0660) == 0)
        chmod(path, 0660);
    else if (errno != EEXIST)
        ALOGE("Cannot make %s: %s", path, strerror(errno));
    int fd = TEMP_FAILURE_RETRY(open(path, flags | O_CLOEXEC));
    if (fd < 0)
        ALOGE("Cannot open %s: %s", path, strerror(errno));
    return fd;
}

/* The first messages on a connection. From then on others may send. */
static void onConnected(int fd)
{
    pthread_mutex_lock(&sSendLock);
    OutMessage init(TO_INTERFACE, GPS_INIT);
    sendLocked(fd, init);

    pthread_mutex_lock(&sLock);
    auto state = sState;
    pthread_mutex_unlock(&sLock);
    if (state.hasServer) {
        OutMessage supl = suplServerMessage(state.serverType, state.serverHost, state.serverPort);
        sendLocked(fd, supl);
        OutMessage server = serverMessage(state.serverType, state.serverHost, state.serverPort);
        sendLocked(fd, server);
    }
    if (state.hasMode) {
        OutMessage mode = modeMessage(state.mode, state.recurrence, state.interval);
        sendLocked(fd, mode);
    }
    if (state.started) {
        OutMessage start(TO_INTERFACE, GPS_START);
        sendLocked(fd, start);
    }

    pthread_mutex_lock(&sLock);
    sFd = fd;
    pthread_cond_broadcast(&sConnectedCond);
    pthread_mutex_unlock(&sLock);
    pthread_mutex_unlock(&sSendLock);
}

static void readerThread(void *)
{
    pthread_mutex_lock(&sLock);
    sThread = pthread_self();
    sThreadRuns = true;
    pthread_mutex_unlock(&sLock);

    for (;;) {
        /* Each of them waits until glgps opens its end, in the same order. */
        int out = openPipe(PIPE_TO_SERVICE, O_WRONLY);
        int in = out < 0 ? -1 : openPipe(PIPE_TO_HAL, O_RDONLY);
        if (in >= 0) {
            ALOGI("Connected to glgps");
            onConnected(out);

            InMessage message;
            int ret;
            while ((ret = message.receive(in)) == 0) {
                bool known = false;
                if (message.group() == FROM_INTERFACE)
                    known = onInterface(message);
                else if (message.group() == FROM_EXTENSION)
                    known = onExtension(message);
                if (!known)
                    ALOGW("Message %d/%#x is unknown or damaged", message.group(),
                          message.number());
            }
            ALOGW("Lost glgps: %s", strerror(-ret));

            /* A blocked writer wakes up once nobody can read any longer, that is glgps. */
            pthread_mutex_lock(&sSendLock);
            pthread_mutex_lock(&sLock);
            sFd = -1;
            pthread_mutex_unlock(&sLock);
            pthread_mutex_unlock(&sSendLock);
            wakeLock(WAKE_GPS | WAKE_MODEM, false);
        }
        if (in >= 0)
            close(in);
        if (out >= 0)
            close(out);
        usleep(100000);
    }
}

/* GpsInterface */

static int gpsInit(GpsCallbacks *callbacks)
{
    static bool done;
    if (!callbacks)
        return -1;
    sGps = callbacks;
    if (done)
        return 0;

    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&sConnectedCond, &attr);
    pthread_condattr_destroy(&attr);
    /* The callbacks may only be called by a thread that Android made. */
    if (!callbacks->create_thread_cb("gps_hawaii", readerThread, NULL))
        return -1;
    done = true;
    return 0;
}

/* With sSendLock held, so that a connection that is being made has either the old state or sees the
 * message. Without a connection the state is all there is to do. */
static int setStarted(bool started)
{
    pthread_mutex_lock(&sSendLock);
    pthread_mutex_lock(&sLock);
    sState.started = started;
    if (!started)
        sState.hasMode = false;
    int fd = sFd;
    pthread_mutex_unlock(&sLock);
    int ret = 0;
    if (fd >= 0) {
        OutMessage message(TO_INTERFACE, started ? GPS_START : GPS_STOP);
        ret = sendLocked(fd, message);
    }
    pthread_mutex_unlock(&sSendLock);
    return ret ? -1 : 0;
}

static int gpsStart()
{
    reportStatus(GPS_STATUS_ENGINE_ON);
    reportStatus(GPS_STATUS_SESSION_BEGIN);
    return setStarted(true);
}

static int gpsStop()
{
    int ret = setStarted(false);
    reportStatus(GPS_STATUS_SESSION_END);
    reportStatus(GPS_STATUS_ENGINE_OFF);
    return ret;
}

static void gpsCleanup()
{
    /* glgps keeps running, and the thread with it. Android calls init again to use it. */
    pthread_mutex_lock(&sLock);
    bool started = sState.started;
    pthread_mutex_unlock(&sLock);
    if (started)
        gpsStop();
}

static int gpsInjectTime(GpsUtcTime time, int64_t reference, int uncertainty)
{
    if (uncertainty >= MAX_TIME_UNCERTAINTY_MS)
        return 0;
    OutMessage message(TO_INTERFACE, GPS_INJECT_TIME);
    message.addBytes(&time, 8).addBytes(&reference, 8).addInt(uncertainty);
    return sendMessage(message);
}

static int gpsInjectLocation(double latitude, double longitude, float accuracy)
{
    OutMessage message(TO_INTERFACE, GPS_INJECT_LOCATION);
    message.addDouble(latitude).addDouble(longitude).addFloat(accuracy);
    return sendMessage(message);
}

static void gpsDeleteAidingData(GpsAidingData flags)
{
    sendExtension(EXT_DELETE_AIDING_DATA, &flags, sizeof(flags));
}

static int gpsSetPositionMode(GpsPositionMode mode, GpsPositionRecurrence recurrence,
                              uint32_t interval, uint32_t, uint32_t)
{
    sendExtension(EXT_POSITION_MODE, &mode, sizeof(mode));

    pthread_mutex_lock(&sLock);
    sState.hasMode = true;
    sState.mode = mode;
    sState.recurrence = recurrence;
    sState.interval = interval;
    pthread_mutex_unlock(&sLock);
    OutMessage message = modeMessage(mode, recurrence, interval);
    return sendMessage(message);
}

/* Assistance data */

static int xtraInit(GpsXtraCallbacks *callbacks)
{
    sXtra = callbacks;
    return 0;
}

static int xtraInject(char *data, int length)
{
    OutMessage message(TO_INTERFACE, XTRA_INJECT_DATA);
    message.addInt(length);
    if (length > 0)
        message.addBytes(data, length);
    return sendMessage(message);
}

static const GpsXtraInterface sXtraInterface = {
    sizeof(GpsXtraInterface),
    xtraInit,
    xtraInject,
};

static void agpsInit(AGpsCallbacks *callbacks)
{
    sAGps = callbacks;
}

static int agpsOpen(const char *apn)
{
    OutMessage message(TO_INTERFACE, AGPS_DATA_CONN_OPEN);
    message.addString(apn);
    return sendMessage(message);
}

static int agpsOpenWithType(const char *apn, ApnIpType)
{
    return agpsOpen(apn);
}

static int agpsClosed()
{
    return sendSimple(AGPS_DATA_CONN_CLOSED);
}

static int agpsFailed()
{
    return sendSimple(AGPS_DATA_CONN_FAILED);
}

static int agpsSetServer(AGpsType type, const char *host, int port)
{
    if (!host)
        return -1;
    pthread_mutex_lock(&sLock);
    sState.hasServer = true;
    sState.serverType = type;
    sState.serverHost = host;
    sState.serverPort = port;
    pthread_mutex_unlock(&sLock);

    OutMessage supl = suplServerMessage(type, host, port);
    sendMessage(supl);
    OutMessage message = serverMessage(type, host, port);
    return sendMessage(message);
}

static const AGpsInterface sAGpsInterface = {
    sizeof(AGpsInterface),
    agpsInit,
    agpsOpen,
    agpsClosed,
    agpsFailed,
    agpsSetServer,
    agpsOpenWithType,
};

/* Requests for the position that come through the network */

static void niInit(GpsNiCallbacks *callbacks)
{
    sNi = callbacks;
}

static void niRespond(int id, GpsUserResponseType response)
{
    OutMessage message(TO_INTERFACE, NI_RESPOND);
    message.addInt(id).addInt(response);
    sendMessage(message);
    int32_t value = response;
    sendExtension(EXT_NI_RESPONSE, &value, sizeof(value));
}

static const GpsNiInterface sNiInterface = {
    sizeof(GpsNiInterface),
    niInit,
    niRespond,
};

/* What the phone knows about its network */

static void rilInit(AGpsRilCallbacks *callbacks)
{
    sRil = callbacks;
}

static void sendCellForSupl(const AGpsRefLocation *location)
{
    ServiceCell *cell = (ServiceCell *)calloc(1, sizeof(ServiceCell));
    if (!cell)
        return;
    cell->mcc = location->u.cellID.mcc;
    cell->mnc = location->u.cellID.mnc;
    cell->valid = 1;
    if (location->type == AGPS_REF_LOCATION_TYPE_GSM_CELLID) {
        cell->type = 1;
        cell->gsm.lac = location->u.cellID.lac;
        cell->gsm.cid = location->u.cellID.cid;
    } else {
        cell->type = 2;
        cell->umtsCid = location->u.cellID.cid;
    }
    sendExtension(EXT_CELL, cell, sizeof(*cell));
    free(cell);
    sendExtension(EXT_CELL, NULL, 0);
}

static void rilSetRefLocation(const AGpsRefLocation *location, size_t size)
{
    if (!location || size < sizeof(*location))
        return;
    pthread_mutex_lock(&sLock);
    bool forRil = sState.cellForRil, forSupl = sState.cellForSupl;
    sState.cellForRil = sState.cellForSupl = false;
    pthread_mutex_unlock(&sLock);

    bool isCell = location->type == AGPS_REF_LOCATION_TYPE_GSM_CELLID ||
                  location->type == AGPS_REF_LOCATION_TYPE_UMTS_CELLID;
    if (forRil) {
        ServiceRefLocation to;
        memset(&to, 0, sizeof(to));
        to.type = location->type;
        if (isCell) {
            to.cell.type = location->type;
            to.cell.mcc = location->u.cellID.mcc;
            to.cell.mnc = location->u.cellID.mnc;
            to.cell.lac = location->u.cellID.lac;
            to.cell.cid = location->u.cellID.cid;
        } else {
            memcpy(to.mac, location->u.mac.mac, sizeof(to.mac));
        }
        uint32_t count = sizeof(to);
        OutMessage message(TO_INTERFACE, RIL_SET_REF_LOCATION);
        message.addBytes(&to, sizeof(to)).addBytes(&count, sizeof(count));
        sendMessage(message);
    }
    if (forSupl && isCell)
        sendCellForSupl(location);
}

static void rilSetSetId(AGpsSetIDType type, const char *id)
{
    OutMessage message(TO_INTERFACE, RIL_SET_SET_ID);
    message.addBytes(&type, sizeof(type)).addString(id);
    sendMessage(message);
}

static void rilNiMessage(uint8_t *data, size_t size)
{
    sendNiMessage(data, size);
}

static void rilNetworkState(int connected, int type, int roaming, const char *info)
{
    pthread_mutex_lock(&sLock);
    sState.hasNetwork = true;
    sState.connected = connected;
    sState.networkType = type;
    sState.roaming = roaming;
    sState.hasNetworkInfo = info != NULL;
    sState.networkInfo = info ? info : "";
    pthread_mutex_unlock(&sLock);
    sendNetworkState(connected, type, roaming, info);
}

static void rilNetworkAvailability(int available, const char *apn)
{
    OutMessage message(TO_INTERFACE, RIL_NETWORK_AVAILABILITY);
    message.addInt(available).addString(apn);
    sendMessage(message);
}

static const AGpsRilInterface sRilInterface = {
    sizeof(AGpsRilInterface),
    rilInit,
    rilSetRefLocation,
    rilSetSetId,
    rilNiMessage,
    rilNetworkState,
    rilNetworkAvailability,
};

static const void *gpsGetExtension(const char *name)
{
    if (!strcmp(name, GPS_XTRA_INTERFACE))
        return &sXtraInterface;
    if (!strcmp(name, AGPS_INTERFACE))
        return &sAGpsInterface;
    if (!strcmp(name, GPS_NI_INTERFACE))
        return &sNiInterface;
    if (!strcmp(name, AGPS_RIL_INTERFACE))
        return &sRilInterface;
    return NULL;
}

static const GpsInterface sGpsInterface = {
    sizeof(GpsInterface),
    gpsInit,
    gpsStart,
    gpsStop,
    gpsCleanup,
    gpsInjectTime,
    gpsInjectLocation,
    gpsDeleteAidingData,
    gpsSetPositionMode,
    gpsGetExtension,
};

/* The module */

static const GpsInterface *getInterface(struct gps_device_t *)
{
    return &sGpsInterface;
}

static int closeDevice(struct hw_device_t *device)
{
    free(device);
    return 0;
}

static int openDevice(const struct hw_module_t *module, const char *, struct hw_device_t **device)
{
    struct gps_device_t *dev = (struct gps_device_t *)calloc(1, sizeof(*dev));
    if (!dev)
        return -ENOMEM;
    dev->common.tag = HARDWARE_DEVICE_TAG;
    dev->common.module = const_cast<struct hw_module_t *>(module);
    dev->common.close = closeDevice;
    dev->get_gps_interface = getInterface;
    *device = &dev->common;
    return 0;
}

static struct hw_module_methods_t sMethods = {
    .open = openDevice,
};

struct hw_module_t HAL_MODULE_INFO_SYM = {
    .tag = HARDWARE_MODULE_TAG,
    .module_api_version = 1,
    .hal_api_version = 0,
    .id = GPS_HARDWARE_MODULE_ID,
    .name = "GPS for Broadcom hawaii",
    .author = "The LineageOS Project",
    .methods = &sMethods,
    .dso = NULL,
    .reserved = {0},
};
