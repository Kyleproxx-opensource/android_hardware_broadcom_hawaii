/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * The messages between the GPS HAL and glgps, Broadcom's GPS service. A message is its length in
 * bytes, the group, the number, and the arguments. Everything is padded to 4 bytes. Numbers and
 * strings have a mark in front that tells the type, blocks of bytes only their size.
 */
#ifndef HAWAII_GPS_MESSAGE_H
#define HAWAII_GPS_MESSAGE_H

#include <stddef.h>
#include <stdint.h>

#include <vector>

/* The groups */
enum {
    TO_INTERFACE = 0,       /* Android's functions */
    FROM_INTERFACE = 1,     /* Android's callbacks */
    TO_EXTENSION = 2,       /* additions for Samsung, each with one block of bytes */
    FROM_EXTENSION = 3,
};

/* TO_INTERFACE */
enum {
    GPS_INIT = 0,
    GPS_START = 1,
    GPS_STOP = 2,
    GPS_CLEANUP = 3,
    GPS_INJECT_TIME = 4,
    GPS_INJECT_LOCATION = 5,
    GPS_DELETE_AIDING_DATA = 7,
    GPS_SET_POSITION_MODE = 8,
    XTRA_INJECT_DATA = 9,
    AGPS_DATA_CONN_OPEN = 10,
    AGPS_DATA_CONN_CLOSED = 11,
    AGPS_DATA_CONN_FAILED = 12,
    AGPS_SET_SERVER = 13,
    NI_RESPOND = 14,
    RIL_SET_REF_LOCATION = 15,
    RIL_SET_SET_ID = 16,
    RIL_NI_MESSAGE = 17,
    RIL_NETWORK_STATE = 18,
    RIL_NETWORK_AVAILABILITY = 19,
};

/* FROM_INTERFACE */
enum {
    GPS_LOCATION = 0x100,
    GPS_STATUS = 0x101,
    GPS_SV_STATUS = 0x102,
    GPS_NMEA = 0x103,
    GPS_CAPABILITIES = 0x104,
    GPS_ACQUIRE_WAKELOCK = 0x105,
    GPS_RELEASE_WAKELOCK = 0x106,
    GPS_REQUEST_UTC_TIME = 0x107,
    XTRA_DOWNLOAD_REQUEST = 0x108,
    AGPS_STATUS = 0x109,
    NI_NOTIFY = 0x10a,
    RIL_REQUEST_SETID = 0x10b,
    RIL_REQUEST_REFLOC = 0x10c,
};

/* FROM_EXTENSION */
enum {
    EXT_REQUEST_NETWORK_STATE = 0x0f,
    EXT_SV_STATUS = 0x10,
    EXT_REQUEST_UTC_TIME = 0x11,
    EXT_NI_MESSAGE = 0x12,
    EXT_NI_NOTIFY = 0x13,
    EXT_FACTORY_TEST_BEGIN = 0x15,
    EXT_FACTORY_TEST_END = 0x16,
    EXT_MS_ASSISTED = 0x17,
    EXT_ACQUIRE_WAKELOCK = 0x1e,
    EXT_RELEASE_WAKELOCK = 0x1f,
    EXT_REQUEST_CELL = 0x23,
};

/* TO_EXTENSION */
enum {
    EXT_SUPL_SERVER = 0x18,
    EXT_SEND_NI_MESSAGE = 0x19,
    EXT_DELETE_AIDING_DATA = 0x1a,
    EXT_NI_RESPONSE = 0x1c,
    EXT_POSITION_MODE = 0x1d,
    EXT_CELL = 0x24,
};

class OutMessage {
public:
    OutMessage(int group, int number);

    OutMessage &addInt(int value);
    OutMessage &addPointer(uint32_t value);
    OutMessage &addDouble(double value);
    OutMessage &addFloat(float value);
    OutMessage &addString(const char *value);
    OutMessage &addBytes(const void *data, size_t size);

    /* Writes all of it to a blocking file, returns 0 or -errno. */
    int send(int fd);

private:
    void put(const void *data, size_t size);
    void putMarked(uint32_t mark, const void *data, size_t size);

    std::vector<uint8_t> mData;
};

class InMessage {
public:
    InMessage() : mPos(0), mGood(false), mGroup(-1), mNumber(-1) {}

    /* Waits for a message. Returns 0, or -errno if the connection cannot be used any longer. */
    int receive(int fd);

    int group() const { return mGroup; }
    int number() const { return mNumber; }

    int readInt();
    uint32_t readPointer();
    /* A block of exactly this size. NULL for an empty one, and if something is wrong. */
    const void *readBytes(size_t size);
    /* A block that is an unsigned number. */
    uint32_t readWord();
    /* Whether everything read so far was there, and nothing is left. */
    bool complete() const { return mGood && mPos == mData.size(); }
    bool good() const { return mGood; }

private:
    const uint8_t *take(size_t size);
    uint32_t readMarked(uint32_t mark);

    std::vector<uint8_t> mData;
    size_t mPos;
    bool mGood;
    int mGroup, mNumber;
};

#endif
