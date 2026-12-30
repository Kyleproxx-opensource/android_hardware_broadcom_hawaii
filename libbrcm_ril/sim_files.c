/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Android's access to the files on the SIM card.
 */
#define LOG_TAG "RIL"

#include <string.h>

#include "modem.h"
#include "ril.h"

enum {
    FILE_IMAGES = 0x4f20,
    FILE_FIXED_NUMBERS = 0x6f3b,
    DIRECTORY_ROOT = 0x3f00,
    DIRECTORY_APP = 0x7fff, /* of the application in use */
};

enum { PATH_MAX_LEVELS = 5, DATA_MAX = 255 };

/* 3GPP TS 31.102 4.2. Android asks for them with the path that they have on a 2G SIM. */
static const uint16_t usim_files[] = {
    0x6f05, 0x6f06, 0x6f07, 0x6f09, 0x6f2c, 0x6f31, 0x6f32, 0x6f37, 0x6f38, 0x6f39, 0x6f3b,
    0x6f3c, 0x6f3e, 0x6f3f, 0x6f40, 0x6f41, 0x6f42, 0x6f43, 0x6f45, 0x6f46, 0x6f47, 0x6f48,
    0x6f49, 0x6f4b, 0x6f4c, 0x6f4d, 0x6f4e, 0x6f4f, 0x6f50, 0x6f55, 0x6f56, 0x6f57, 0x6f58,
    0x6f60, 0x6f61, 0x6f62, 0x6f78, 0x6f7b, 0x6f7e, 0x6fad, 0x6fb1, 0x6fb2, 0x6fb3, 0x6fb4,
    0x6fb5, 0x6fb6, 0x6fb7, 0x6fc3, 0x6fc5, 0x6fc6, 0x6fc7, 0x6fc8, 0x6fc9, 0x6fca, 0x6fcb,
    0x6fcc, 0x6fcd, 0x6fce, 0x6fcf, 0x6fd0, 0x6fd1, 0x6fd2, 0x6fd5, 0x6fd7,
};

/* 3GPP TS 31.103 4.2 */
static const uint16_t isim_files[] = {
    0x6f02, 0x6f03, 0x6f04, 0x6f06, 0x6f07, 0x6f09, 0x6fad, 0x6fd5, 0x6fd7,
};

#define CONTAINS(list, file) contains(list, sizeof(list) / sizeof(list[0]), file)
static bool contains(const uint16_t *list, size_t count, int file)
{
    for (size_t i = 0; i < count; i++) {
        if (list[i] == file)
            return true;
    }
    return false;
}

struct place {
    uint8_t socket;
    int directory;
    uint16_t path[PATH_MAX_LEVELS];
    int levels;
};

static bool find_place(struct place *place, int sim, const RIL_SIM_IO_v6 *io)
{
    uint8_t path[(PATH_MAX_LEVELS + 1) * 2];
    int length = read_hex(io->path, path, sizeof(path));
    if (length < 0 || length % 2)
        return false;

    memset(place, 0, sizeof(*place));
    if (length) {
        place->levels = length / 2 - 1;
        for (int i = 0; i < place->levels; i++)
            place->path[i] = path[2 * i] << 8 | path[2 * i + 1];
        place->directory = path[length - 2] << 8 | path[length - 1];
    }

    int isim = isim_sockets[sim];
    if (is_usim(sim) && CONTAINS(usim_files, io->fileid)) {
        place->directory = DIRECTORY_APP;
    } else if (isim >= 0 && CONTAINS(isim_files, io->fileid)) {
        place->directory = DIRECTORY_APP;
        place->socket = isim;
    } else if (io->fileid == 0x6fb7) { /* emergency numbers */
        place->directory = DIRECTORY_GSM;
    } else {
        return true;
    }
    place->path[0] = DIRECTORY_ROOT;
    place->levels = 1;
    return true;
}

/*
 * Android wants the description of a file as a 2G SIM gives it, 3GPP TS 51.011
 * 9.2.1. A USIM has another one, ETSI TS 102 221 11.1.1.3.
 */
enum { DESCRIPTION_SIZE = 15 };

static void convert_description(uint8_t *out, int file, const uint8_t *in, int length)
{
    memset(out, 0, DESCRIPTION_SIZE);
    out[4] = file >> 8;
    out[5] = file;
    out[6] = 4; /* a file */
    /* who may read and change it: the USIM's own rules are elsewhere */
    out[8] = file == FILE_IMAGES || file == 0x4f30 ? 0x14 : 0x11;
    out[10] = file == 0x6f3c ? 0x55 :
              file == FILE_IMAGES || file == 0x4f30 || file == 0x6fcb ? 0x44 : 0x22;
    out[11] = 1;
    out[12] = 2;

    int i = length >= 2 && in[0] == 0x62 ? (in[1] == 0x81 ? 3 : 2) : 0;
    while (i + 2 <= length && i + 2 + in[i + 1] <= length) {
        const uint8_t *value = &in[i + 2];
        int size = in[i + 1];
        if (in[i] == 0x80 && size == 2) {
            memcpy(&out[2], value, 2);
        } else if (in[i] == 0x82 && size >= 2) {
            out[13] = (value[0] & 7) >> 1; /* 0: no records, 1: linear, 3: cyclic */
            if (size >= 5)
                out[14] = value[3]; /* the length of a record */
        }
        i += 2 + size;
    }
}

static bool is_good(int sw1, int sw2)
{
    return sw1 == 0x90 || sw1 == 0x91 || sw1 == 0x9e || sw1 == 0x9f ||
           (sw1 == 0x92 && !(sw2 & 0xf0));
}

int access_sim_file(int sim, int command, int file, int directory, int p1, int p2, int p3,
                    uint8_t *data)
{
    static const uint16_t path[] = { DIRECTORY_ROOT };
    uint8_t buffer[DATA_MAX] = { 0 };
    struct modem_question q;
    const SIM_RESTRICTED_ACCESS_DATA *result = NULL;
    int size = -1;

    if (is_usim(sim))
        directory = DIRECTORY_APP;
    if (command == COMMAND_UPDATE_BINARY)
        memcpy(buffer, data, p3);
    if (MODEM_ASK(&q, sim, 0xc60, SimApi_SubmitRestrictedAccessReq, 0, command, file, directory,
                  p1, p2, p3, 1, path, buffer) &&
        (result = q.data) && !result->simAccess && result->sw1 == 0x90) {
        size = 0;
        if (command != COMMAND_UPDATE_BINARY) {
            size = result->data_len < p3 ? result->data_len : p3;
            memcpy(data, result->data, size);
        }
    }
    if (size < 0 && q.data)
        ALOGI("sim %d: file %x, record %d: access %d, status %x%02x", sim, file, p1,
              result->simAccess, result->sw1, result->sw2);
    modem_end(&q);
    return size;
}

int get_sim_record_size(int sim, int file, int directory, int *count)
{
    static const uint16_t path[] = { DIRECTORY_ROOT };
    static const uint8_t nothing[DATA_MAX];
    struct modem_question q;
    const SIM_RESTRICTED_ACCESS_DATA *result;
    int size = 0;

    if (is_usim(sim))
        directory = DIRECTORY_APP;
    if (MODEM_ASK(&q, sim, 0xc60, SimApi_SubmitRestrictedAccessReq, 0, COMMAND_GET_RESPONSE, file,
                  directory, 0, 0, DESCRIPTION_SIZE, 1, path, nothing) &&
        (result = q.data) && !result->simAccess && is_good(result->sw1, result->sw2) &&
        result->data_len >= DESCRIPTION_SIZE && result->data_len <= 256) {
        uint8_t description[DESCRIPTION_SIZE];
        if (is_usim(sim))
            convert_description(description, file, result->data, result->data_len);
        else
            memcpy(description, result->data, DESCRIPTION_SIZE);
        size = description[14];
        *count = size ? (description[2] << 8 | description[3]) / size : 0;
    }
    modem_end(&q);
    return size;
}

/*
 * The allowed numbers. The modem has a copy of them, so it must write them itself.
 */

enum { NUMBER_PART = 14, NUMBER_BYTES = 10, INTERNATIONAL = 1, UNUSED = 0xff };
enum { NAME_7BIT = 0, NAME_UCS2 = 0x80 }; /* also the first byte of such a name */
enum { LIST_FIXED_NUMBERS = 1 };

struct entry {
    int type; /* of the number */
    char number[2 * NUMBER_BYTES + 2];
    int coding, name_size;
    uint8_t name[DATA_MAX + 1];
};

/* A record of TS 31.102 4.2.24: the name, then 14 bytes for the number */
static bool read_entry(struct entry *entry, const uint8_t *data, int size)
{
    const uint8_t *number = &data[size - NUMBER_PART];
    int max = size - NUMBER_PART, length = 0;

    memset(entry, 0, sizeof(*entry));
    entry->type = 0x81;
    if (max < 0)
        return false;
    int used = 0;
    while (used < size && data[used] == UNUSED)
        used++;
    if (used == size)
        return true; /* it is deleted */

    if (number[0] < 2 || number[0] > 1 + NUMBER_BYTES)
        return false;
    entry->type = number[1];
    if ((entry->type >> 4 & 7) == INTERNATIONAL)
        entry->number[length++] = '+';
    for (int i = 0; i < 2 * (number[0] - 1); i++) {
        int digit = i % 2 ? number[2 + i / 2] >> 4 : number[2 + i / 2] & 15;
        if (digit == 15)
            break;
        if (digit > 13) /* not used */
            return false;
        entry->number[length++] = "0123456789*#p?"[digit];
    }
    if (entry->number[0] == '+' && (entry->number[1] == '*' || entry->number[1] == '#'))
        return false;

    if (max && data[0] == NAME_UCS2) {
        entry->coding = NAME_UCS2;
        for (int i = 1; i + 1 < max && (data[i] != UNUSED || data[i + 1] != UNUSED); i += 2) {
            entry->name[entry->name_size++] = data[i];
            entry->name[entry->name_size++] = data[i + 1];
        }
    } else {
        while (entry->name_size < max && data[entry->name_size] != UNUSED) {
            entry->name[entry->name_size] = data[entry->name_size];
            entry->name_size++;
        }
    }
    return length > 0;
}

static void write_fixed_number(const struct request *request, const RIL_SIM_IO_v6 *io,
                               const uint8_t *data, int size)
{
    enum { RECORD_WITH_NUMBER = 4 };
    struct entry entry;
    struct modem_question q;
    const PBK_WRITE_ENTRY_RSP *result;
    char text[] = "";
    RIL_SIM_IO_Response response = { .sw1 = 0x90, .simResponse = text };

    if (size != io->p3 || io->p2 != RECORD_WITH_NUMBER || io->p1 < 1 ||
        !read_entry(&entry, data, size)) {
        answer(request, RIL_E_INVALID_ARGUMENTS, NULL, 0);
        return;
    }
    if (!io->pin2 || !io->pin2[0]) {
        answer(request, RIL_E_SIM_PIN2, NULL, 0);
        return;
    }
    RIL_Errno error = verify_pin2(request->sim, io->pin2);
    if (error) {
        answer(request, error, NULL, 0);
        return;
    }
    bool ok = MODEM_ASK(&q, request->sim, 0x509, PbkApi_SendWriteEntryReq, LIST_FIXED_NUMBERS, 0,
                        io->p1 - 1, entry.type, entry.number[0] ? entry.number : NULL,
                        entry.coding, entry.name_size, entry.name_size ? entry.name : NULL) &&
              (result = q.data) && !result->pbk_WRITE_RESULT;
    modem_end(&q);
    answer(request, ok ? RIL_E_SUCCESS : RIL_E_GENERIC_FAILURE, &response, sizeof(response));
}

void sim_io(const struct request *request)
{
    const RIL_SIM_IO_v6 *io = request->data;
    int sim = request->sim;
    struct place place;
    uint8_t data[DATA_MAX] = { 0 };

    int size = read_hex(io->data, data, sizeof(data));
    if (!find_place(&place, sim, io) || size < 0) {
        answer(request, RIL_E_GENERIC_FAILURE, NULL, 0);
        return;
    }
    if (io->fileid == FILE_FIXED_NUMBERS && io->command == COMMAND_UPDATE_RECORD) {
        write_fixed_number(request, io, data, size);
        return;
    }
    if (io->pin2 && io->pin2[0]) {
        RIL_Errno error = verify_pin2(sim, io->pin2);
        if (error) {
            answer(request, error, NULL, 0);
            return;
        }
    }

    struct modem_question q;
    const SIM_RESTRICTED_ACCESS_DATA *result;
    char text[2 * 256 + 1] = "";
    RIL_SIM_IO_Response response = { .simResponse = text };
    RIL_Errno error = RIL_E_GENERIC_FAILURE;

    if (MODEM_ASK(&q, sim, 0xc60, SimApi_SubmitRestrictedAccessReq, place.socket, io->command,
                  io->fileid, place.directory, io->p1, io->p2, io->p3, place.levels, place.path,
                  data) &&
        (result = q.data) && !result->simAccess && result->data_len <= 256) {
        if (result->data_len && io->command == COMMAND_GET_RESPONSE && is_usim(sim)) {
            uint8_t description[DESCRIPTION_SIZE];
            convert_description(description, io->fileid, result->data, result->data_len);
            write_hex(text, description, sizeof(description));
        } else {
            write_hex(text, result->data, result->data_len);
        }
        response.sw1 = result->sw1;
        response.sw2 = result->sw2;
        if (is_good(result->sw1, result->sw2))
            error = RIL_E_SUCCESS;
    }
    modem_end(&q);
    answer(request, error, &response, sizeof(response));
}
