/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#include "message.h"

#include <errno.h>
#include <string.h>
#include <unistd.h>

enum : uint32_t {
    MARK_INT = 0x5245ff02,
    MARK_POINTER = 0x5245ff06,
    MARK_DOUBLE = 0x5245ff07,
    MARK_FLOAT = 0x5245ff08,
    MARK_STRING = 0x5245ff09,
};

/* The largest messages are assistance data for some days, less than 100 KB. */
static const uint32_t MAX_MESSAGE = 1 << 20;

static size_t padded(size_t size)
{
    return (size + 3) & ~(size_t)3;
}

OutMessage::OutMessage(int group, int number)
{
    uint32_t length = 0;
    put(&length, sizeof(length));
    addInt(group);
    addInt(number);
}

void OutMessage::put(const void *data, size_t size)
{
    const uint8_t *bytes = (const uint8_t *)data;
    mData.insert(mData.end(), bytes, bytes + size);
    mData.resize(padded(mData.size()));
}

void OutMessage::putMarked(uint32_t mark, const void *data, size_t size)
{
    put(&mark, sizeof(mark));
    put(data, size);
}

OutMessage &OutMessage::addInt(int value)
{
    putMarked(MARK_INT, &value, sizeof(value));
    return *this;
}

OutMessage &OutMessage::addPointer(uint32_t value)
{
    putMarked(MARK_POINTER, &value, sizeof(value));
    return *this;
}

OutMessage &OutMessage::addDouble(double value)
{
    putMarked(MARK_DOUBLE, &value, sizeof(value));
    return *this;
}

OutMessage &OutMessage::addFloat(float value)
{
    putMarked(MARK_FLOAT, &value, sizeof(value));
    return *this;
}

OutMessage &OutMessage::addString(const char *value)
{
    uint32_t size = value ? strlen(value) + 1 : 0;
    putMarked(MARK_STRING, &size, sizeof(size));
    if (size)
        put(value, size);
    return *this;
}

OutMessage &OutMessage::addBytes(const void *data, size_t size)
{
    uint32_t count = data ? size : 0;
    put(&count, sizeof(count));
    if (count)
        put(data, count);
    return *this;
}

int OutMessage::send(int fd)
{
    uint32_t length = mData.size();
    memcpy(mData.data(), &length, sizeof(length));

    size_t done = 0;
    while (done < mData.size()) {
        ssize_t n = TEMP_FAILURE_RETRY(write(fd, mData.data() + done, mData.size() - done));
        if (n < 0)
            return -errno;
        done += n;
    }
    return 0;
}

static int readAll(int fd, void *data, size_t size)
{
    uint8_t *bytes = (uint8_t *)data;
    while (size) {
        ssize_t n = TEMP_FAILURE_RETRY(read(fd, bytes, size));
        if (n < 0)
            return -errno;
        if (n == 0)
            return -EPIPE;
        bytes += n;
        size -= n;
    }
    return 0;
}

int InMessage::receive(int fd)
{
    uint32_t length;
    int ret = readAll(fd, &length, sizeof(length));
    if (ret)
        return ret;
    if (length < sizeof(length) || length > MAX_MESSAGE)
        return -EBADMSG;

    mData.resize(length - sizeof(length));
    ret = readAll(fd, mData.data(), mData.size());
    if (ret)
        return ret;

    mPos = 0;
    mGood = true;
    mGroup = readInt();
    mNumber = readInt();
    return 0;
}

const uint8_t *InMessage::take(size_t size)
{
    size_t left = mData.size() - mPos;
    if (!mGood || size > left || padded(size) > left) {
        mGood = false;
        return NULL;
    }
    const uint8_t *data = mData.data() + mPos;
    mPos += padded(size);
    return data;
}

uint32_t InMessage::readMarked(uint32_t mark)
{
    const uint8_t *data = take(2 * sizeof(uint32_t));
    if (!data)
        return 0;
    uint32_t words[2];
    memcpy(words, data, sizeof(words));
    if (words[0] != mark) {
        mGood = false;
        return 0;
    }
    return words[1];
}

int InMessage::readInt()
{
    return (int)readMarked(MARK_INT);
}

uint32_t InMessage::readPointer()
{
    return readMarked(MARK_POINTER);
}

const void *InMessage::readBytes(size_t size)
{
    const uint8_t *data = take(sizeof(uint32_t));
    if (!data)
        return NULL;
    uint32_t count;
    memcpy(&count, data, sizeof(count));
    if (count == 0)
        return NULL;
    if (count != size) {
        mGood = false;
        return NULL;
    }
    return take(size);
}

uint32_t InMessage::readWord()
{
    uint32_t value = 0;
    const void *data = readBytes(sizeof(value));
    if (data)
        memcpy(&value, data, sizeof(value));
    return value;
}
