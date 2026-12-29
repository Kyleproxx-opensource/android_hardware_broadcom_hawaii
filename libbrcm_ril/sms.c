/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Text messages, and messages to everybody in a cell, such as emergency alerts.
 */
#define LOG_TAG "RIL"

#include <log/log.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "modem.h"
#include "ril.h"

enum { PDU_MAX = 180, SMSC_MAX = 12 };

static RIL_Errno error_of(int result)
{
    switch (result) {
    case 0x38:
    case 0x68:
    case 0x95:
    case 0x160:
        return RIL_E_FDN_CHECK_FAILURE;
    case 0x79:
        return RIL_E_SMS_SEND_FAIL_RETRY;
    }
    return RIL_E_GENERIC_FAILURE;
}

static void answer_result(const struct request *request, bool ok)
{
    answer(request, ok ? RIL_E_SUCCESS : RIL_E_GENERIC_FAILURE, NULL, 0);
}

/* A question whose answer has no content */
#define TELL(sim, answer, function, ...) ({ \
    struct modem_question q_; \
    bool ok_ = MODEM_ASK(&q_, sim, answer, function, ##__VA_ARGS__); \
    modem_end(&q_); \
    ok_; \
})

/*
 * Sending
 */

enum { ELEMENT_MORE_MESSAGES = 0x404 };
enum { ANSWER_REFUSED_BY_SIM = 0x2632 };
enum { SENT = 0x200, SENT_AND_ACCEPTED = 0x21e };

/* Between the parts of a long message the connection to the network stays. Only the queue
 * for sending uses this. */
static bool more_messages[SIM_COUNT_MAX];

static void expect_more_messages(int sim, bool more)
{
    if (more_messages[sim] == more)
        return;
    more_messages[sim] = more;
    if (more) {
        modem_set_flag(sim, ELEMENT_MORE_MESSAGES, 1);
        TELL(sim, 0x42fb, SmsApi_StartMultiSmsTransferReq);
    } else {
        TELL(sim, 0x42fd, SmsApi_StopMultiSmsTransferReq);
        modem_set_flag(sim, ELEMENT_MORE_MESSAGES, 0);
    }
}

/* 3GPP TS 24.011 E.2: trying again can help */
static bool is_temporary(int cause)
{
    return cause == 38 || cause == 41 || cause == 42 || cause == 47;
}

void send_sms(const struct request *request)
{
    char *const *strings = request->data;
    int sim = request->sim;
    bool more = request->number == RIL_REQUEST_SEND_SMS_EXPECT_MORE;
    uint8_t smsc[SMSC_MAX], pdu[PDU_MAX];
    Sms_411Addr center;
    int smsc_size, size;

    if (request->size < 2 * sizeof(char *) ||
        (smsc_size = read_hex(strings[0], smsc, sizeof(smsc))) < 0 ||
        (size = read_hex(strings[1], pdu, sizeof(pdu))) <= 0) {
        answer(request, RIL_E_INVALID_SMS_FORMAT, NULL, 0);
        return;
    }
    memset(&center, 0, sizeof(center)); /* that of the SIM */
    if (smsc_size && smsc[0]) {
        if (smsc[0] >= smsc_size) {
            answer(request, RIL_E_INVALID_SMSC_ADDRESS, NULL, 0);
            return;
        }
        center.Len = smsc[0]; /* with the type */
        center.Toa = smsc[1];
        memcpy(center.data, &smsc[2], smsc[0] - 1);
    }

    struct modem_question q;
    RIL_SMS_Response response = { .errorCode = -1 };
    RIL_Errno error = RIL_E_GENERIC_FAILURE;
    const SmsSubmitRspMsg *result;

    if (more)
        expect_more_messages(sim, true);
    modem_begin(&q, sim, 0x406);
    q.other_answer = ANSWER_REFUSED_BY_SIM;
    q.timeout = 180; /* the modem has its own limits */
    CAPI2_SmsApi_SendSMSPduReq(&q.client, size, pdu, &center);
    bool ok = modem_wait(&q);
    result = q.answer == 0x406 ? q.data : NULL;
    if (q.answer == ANSWER_REFUSED_BY_SIM) {
        ALOGE("sim %d: the SIM card does not allow this message", sim);
    } else if (!ok) {
        error = error_of(q.result);
    } else if (result) {
        response.messageRef = result->tpMr;
        response.errorCode = result->networkCause;
        if (result->result)
            error = error_of(result->result);
        else if (result->networkCause == SENT || result->networkCause == SENT_AND_ACCEPTED)
            error = RIL_E_SUCCESS;
        else if (is_temporary(result->networkCause))
            error = RIL_E_SMS_SEND_FAIL_RETRY;
        ALOGI("sim %d: message sent, result %d, cause %d", sim, result->result,
              result->networkCause);
    }
    modem_end(&q);
    if (error || !more)
        expect_more_messages(sim, false);
    answer(request, error, &response, sizeof(response));
}

/*
 * Receiving. The network sends the next message after the answer to the last one.
 */

/* What to tell the network */
enum { ACK_OK = 0, ACK_ERROR = 1, ACK_NO_MEMORY = 2, ACK_SIM_ERROR = 3 };

/* 3GPP TS 23.040 9.2.3.22 */
enum {
    CAUSE_SIM_FULL = 0xd0,
    CAUSE_NO_SIM_STORAGE = 0xd1,
    CAUSE_NO_MEMORY = 0xd3,
    CAUSE_TOOLKIT_BUSY = 0xd4,
    CAUSE_DOWNLOAD_ERROR = 0xd5,
};

/* EF_SMSS, 3GPP TS 31.102 4.2.9. Its second byte tells after a restart that a
 * message was refused because there was no memory. */
enum { FILE_SMS_STATUS = 0x6f43, SMS_STATUS_FLAG = 1, NO_MEMORY = 0xfe, HAS_MEMORY = 0xff };

/* What the last message was, for the answer. Set before Android hears of the message. */
static volatile int last_type[SIM_COUNT_MAX];

static bool send_ack(int sim, int ack)
{
    return TELL(sim, 0x42f9, SmsApi_SendAckToNetwork, last_type[sim], ack);
}

/* false: it could not be read or written */
static bool access_sms_status(int sim, bool update, uint8_t *flag)
{
    static const uint16_t path[] = { 0x3f00, 0x7f10 };
    struct modem_question q;
    const SIM_RESTRICTED_ACCESS_DATA *result;
    uint8_t data[2] = { *flag };

    bool ok = MODEM_ASK(&q, sim, 0xc60, SimApi_SubmitRestrictedAccessReq, 0,
                        update ? 0xd6 : 0xb0, FILE_SMS_STATUS, is_usim(sim) ? 0x7fff : 0x7f10, 0,
                        SMS_STATUS_FLAG, 1, 1, path, data) &&
              (result = q.data) && !result->simAccess && result->sw1 == 0x90;
    if (ok && !update) {
        ok = result->data_len >= 1;
        if (ok)
            *flag = result->data[0];
    }
    modem_end(&q);
    return ok;
}

static void refuse_for_memory(int sim)
{
    uint8_t flag = NO_MEMORY;
    send_ack(sim, ACK_NO_MEMORY);
    if (!access_sms_status(sim, true, &flag))
        ALOGE("sim %d: cannot store that there is no memory", sim);
}

void acknowledge_sms(const struct request *request)
{
    const int *numbers = request->data;
    int cause = request->size >= 2 * sizeof(int) ? numbers[1] : 0;
    int sim = request->sim;
    bool ok = true;

    if (numbers[0] == 1)
        ok = send_ack(sim, ACK_OK);
    else if (cause == CAUSE_NO_MEMORY || cause == CAUSE_DOWNLOAD_ERROR)
        refuse_for_memory(sim);
    else if (cause == CAUSE_SIM_FULL || cause == CAUSE_NO_SIM_STORAGE ||
             cause == CAUSE_TOOLKIT_BUSY)
        ok = send_ack(sim, ACK_SIM_ERROR);
    else
        ok = send_ack(sim, ACK_ERROR);
    answer_result(request, ok);
}

/* The modem cannot send the content of the answer, only whether it was good */
void acknowledge_sms_with_pdu(const struct request *request)
{
    char *const *strings = request->data;
    bool good = request->size >= sizeof(char *) && strings[0] && strings[0][0] == '1';
    answer_result(request, send_ack(request->sim, good ? ACK_OK : ACK_ERROR));
}

void report_sms_memory(const struct request *request)
{
    const int *available = request->data;
    int sim = request->sim;
    uint8_t flag = HAS_MEMORY;
    bool ok = true;

    if (*available && access_sms_status(sim, false, &flag) && flag == NO_MEMORY) {
        flag = HAS_MEMORY;
        ok = access_sms_status(sim, true, &flag) && TELL(sim, 0x4135, SmsApi_SendMemAvailInd);
    }
    answer_result(request, ok);
}

/*
 * Messages on the SIM card
 */

enum { STORAGE_SIM = 0, SLOT_ANY = 0xffff };
enum { STATUS_READ = 1, STATUS_UNREAD = 3, STATUS_SENT = 5, STATUS_UNSENT = 7 };
enum { SIM_ACCESS_FULL = 0x10 };
enum { CLASS_SIM = 2 };

/* The number of the record, from 1. 0: error, *error is that of the SIM */
static int write_to_sim(int sim, const uint8_t *pdu, int size, int status, int slot, int *error)
{
    struct modem_question q;
    const SIM_SMS_UPDATE_RESULT *result;
    int record = 0;

    *error = -1;
    if (MODEM_ASK(&q, sim, 0x410, SmsApi_WriteSMSPduToSIMSlotReq, size, pdu, status, slot) &&
        (result = q.data)) {
        *error = result->simAccess;
        if (!result->simAccess)
            record = result->rec_no + 1;
    }
    modem_end(&q);
    return record;
}

/* The number of places for messages, *free: how many have none. -1: error */
static int get_storage(int sim, int *free)
{
    struct modem_question q;
    const SmsApi_GetSMSStorageStatus_Rsp *result;
    int count = -1;

    if (MODEM_ASK(&q, sim, 0x42b5, SmsApi_GetSMSStorageStatus, STORAGE_SIM) && (result = q.data)) {
        *free = result->NbFree;
        count = result->NbFree + result->NbUsed;
    }
    modem_end(&q);
    return count;
}

/* The job for the modem's message that it has read the SIM card */
static void check_storage(const struct request *request)
{
    int free, count = get_storage(request->sim, &free);
    if (count > 0 && !free)
        send_event(RIL_UNSOL_SIM_SMS_STORAGE_FULL, NULL, 0, request->sim);
}

void write_sms_to_sim(const struct request *request)
{
    static const int statuses[] = { STATUS_UNREAD, STATUS_READ, STATUS_UNSENT, STATUS_SENT };
    const RIL_SMS_WriteArgs *args = request->data;
    uint8_t pdu[PDU_MAX] = { 0 }; /* starts with the service center, 0: none */
    int start = read_hex(args->smsc, pdu, SMSC_MAX), error;
    int size = start < 0 ? -1 : read_hex(args->pdu, &pdu[start ? start : 1], PDU_MAX - SMSC_MAX);

    if (size <= 0 || args->status < 0 || args->status > 3) {
        answer(request, RIL_E_INVALID_SMS_FORMAT, NULL, 0);
        return;
    }
    size += start ? start : 1;
    int record = write_to_sim(request->sim, pdu, size, statuses[args->status], SLOT_ANY, &error);
    if (record) {
        answer_number(request, record);
        return;
    }
    if (error == SIM_ACCESS_FULL)
        send_event(RIL_UNSOL_SIM_SMS_STORAGE_FULL, NULL, 0, request->sim);
    answer(request, error == SIM_ACCESS_FULL ? RIL_E_SIM_FULL : RIL_E_GENERIC_FAILURE, NULL, 0);
}

void delete_sms_on_sim(const struct request *request)
{
    const int *record = request->data;
    struct modem_question q;
    const SmsMsgDeleteResult *result;

    if (*record < 1 || *record > 255) {
        answer(request, RIL_E_INVALID_ARGUMENTS, NULL, 0);
        return;
    }
    bool ok = MODEM_ASK(&q, request->sim, 0xc53, SmsApi_DeleteSmsMsgByIndexReq, STORAGE_SIM,
                        *record - 1) &&
              (result = q.data) && !result->simAccess;
    modem_end(&q);
    answer_result(request, ok);
}

/* 3GPP TS 23.040 9.2.3.9 */
static bool is_replacement(int protocol)
{
    return protocol >= 0x41 && protocol <= 0x47;
}

/* The place of the message that this one replaces */
static int find_replaced(int sim, const SmsSimMsg *message)
{
    int free, count = get_storage(sim, &free), found = SLOT_ANY;

    for (int i = 0; i < count && found == SLOT_ANY; i++) {
        struct modem_question q;
        const SmsSimMsg *old;
        if (MODEM_ASK(&q, sim, 0x40a, SmsApi_ReadSmsMsgReq, STORAGE_SIM, i) && (old = q.data) &&
            !old->simAccess && old->smsMti == message->smsMti &&
            old->u.value_0x0.procId == message->u.value_0x0.procId &&
            old->smsAddress.TypeOfAddress == message->smsAddress.TypeOfAddress &&
            !strncmp((const char *)old->smsAddress.data, (const char *)message->smsAddress.data,
                     sizeof(old->smsAddress.data)))
            found = i;
        modem_end(&q);
    }
    return found;
}

static int pdu_size(const SmsSimMsg *message)
{
    return message->pduSize < sizeof(message->textData) ? message->pduSize :
                                                          sizeof(message->textData);
}

/* The job for a new message that belongs on the SIM card */
static void store_message(const struct request *request)
{
    const SmsSimMsg *message = request->data;
    int sim = request->sim, error, slot = SLOT_ANY;

    if (is_replacement(message->u.value_0x0.procId))
        slot = find_replaced(sim, message);
    int record = write_to_sim(sim, message->textData, pdu_size(message), STATUS_UNREAD, slot,
                              &error);
    if (record) {
        send_ack(sim, ACK_OK);
        send_event(RIL_UNSOL_RESPONSE_NEW_SMS_ON_SIM, &record, sizeof(record), sim);
    } else if (error == SIM_ACCESS_FULL) {
        send_ack(sim, ACK_SIM_ERROR);
        send_event(RIL_UNSOL_SIM_SMS_STORAGE_FULL, NULL, 0, sim);
    } else {
        send_ack(sim, ACK_ERROR);
    }
}

/* An old way to tell that there is voice mail: the sender is a number of 2 digits */
static bool is_voice_mail(const SmsAddress *sender)
{
    const char *number = (const char *)sender->data;
    return (sender->TypeOfAddress & 0x7f) == 0x50 && strlen(number) == 4 &&
           (number[0] == '1' || number[0] == '9') && (number[1] == '0' || number[1] == '1');
}

static void send_pdu(int sim, int event, const uint8_t *pdu, int size)
{
    char text[2 * (PDU_MAX + 1) + 1];
    write_hex(text, pdu, size);
    send_event(event, text, strlen(text), sim);
}

void on_sms(int sim, const void *content)
{
    const SmsSimMsg *message = content;
    if (!message)
        return;
    last_type[sim] = message->smsMti;
    if (message->u.value_0x0.smsDcs.smsMsgClass == CLASS_SIM &&
        !is_voice_mail(&message->smsAddress) && message->u.value_0x0.procId != 0x40)
        run_later(sim, store_message, message, sizeof(*message));
    else
        send_pdu(sim, RIL_UNSOL_RESPONSE_NEW_SMS, message->textData, pdu_size(message));
}

/* A sent message has arrived */
void on_sms_report(int sim, const void *content)
{
    const SmsSimMsg *message = content;
    uint8_t pdu[1 + sizeof(message->textData)] = { 0 }; /* no service center */
    if (!message)
        return;
    last_type[sim] = message->smsMti;
    memcpy(&pdu[1], message->textData, pdu_size(message));
    send_pdu(sim, RIL_UNSOL_RESPONSE_NEW_SMS_STATUS_REPORT, pdu, 1 + pdu_size(message));
}

/* The modem has stored a message itself */
void on_sms_stored(int sim, const void *content)
{
    const SmsIncMsgStoredResult *result = content;
    if (!result || result->simAccess)
        return;
    int record = result->rec_no + 1;
    send_event(RIL_UNSOL_RESPONSE_NEW_SMS_ON_SIM, &record, sizeof(record), sim);
}

void on_sms_ready(int sim)
{
    run_later(sim, check_storage, NULL, 0);
}

/*
 * The service center
 */

void get_smsc(const struct request *request)
{
    struct modem_question q;
    const SmsApi_GetSMSrvCenterNumber_Rsp *result;
    char text[64] = "";

    if (MODEM_ASK(&q, request->sim, 0x427d, SmsApi_GetSMSrvCenterNumber, 0xff) &&
        (result = q.data)) {
        int type = result->smsAddress.TypeOfAddress;
        snprintf(text, sizeof(text), "\"%s%.40s\",%d", type == 0x91 ? "+" : "",
                 (const char *)result->smsAddress.data, type);
    }
    modem_end(&q);
    if (text[0])
        answer_text(request, text);
    else
        answer(request, RIL_E_GENERIC_FAILURE, NULL, 0);
}

/* The number alone, or as in get_smsc() */
void set_smsc(const struct request *request)
{
    const char *text = request->data;
    SmsAddress address;
    size_t length;

    text += *text == '"';
    length = strspn(text + (*text == '+'), "0123456789") + (*text == '+');
    memset(&address, 0, sizeof(address));
    if (length < 3 || length >= sizeof(address.data) - 1 ||
        (text[length] && text[length] != '"')) {
        answer(request, RIL_E_INVALID_SMSC_ADDRESS, NULL, 0);
        return;
    }
    address.TypeOfAddress = *text == '+' ? 0x91 : 0x81;
    memcpy(address.data, text, length);
    answer_result(request, TELL(request->sim, 0x427b, SmsApi_SendSMSSrvCenterNumberUpdateReq,
                                &address, 0xff));
}

/*
 * Messages to everybody in a cell. Each has a number that tells what it is
 * about. Android gives only the changes, the modem wants all ranges.
 */

enum { CHANNELS = 0x10000 };
enum { MODEM_LIST_MAX = 20 }; /* channels, not ranges */
enum { RANGES_MAX = sizeof(MS_MN_CB_MSG_ID_RANGE_LIST) / sizeof(MS_MN_CB_MSG_ID_RANGE) };

static struct cell_messages {
    bool active;
    uint8_t channels[CHANNELS / 8]; /* the wanted ones */
} cell_messages[SIM_COUNT_MAX];

static bool has_channel(const uint8_t *channels, int channel)
{
    return channel < CHANNELS && channels[channel / 8] & 1 << channel % 8;
}

/* Returns the number of ranges, -1: too many */
static int find_ranges(const uint8_t *channels, MS_MN_CB_MSG_ID_RANGE *ranges)
{
    int count = 0;
    for (int i = 0; i < CHANNELS; i++) {
        if (!has_channel(channels, i))
            continue;
        if (count == RANGES_MAX)
            return -1;
        ranges[count].start_pos = i;
        while (has_channel(channels, i + 1))
            i++;
        ranges[count++].stop_pos = i;
    }
    return count;
}

static bool stop_cell_messages(int sim)
{
    return TELL(sim, 0x408, SmsApi_StopReceivingCellBroadcastReq);
}

/* The modem's own list. It keeps it when it is off, and it holds only a few. */
static bool set_modem_list(int sim, const uint8_t *channels)
{
    struct modem_question q;
    const SmsApi_GetCBMI_Rsp *answer;
    SMS_CB_MSG_IDS old;
    uint8_t missing[CHANNELS / 8];

    bool ok = MODEM_ASK(&q, sim, 0x42c5, SmsApi_GetCBMI) && (answer = q.data);
    if (ok)
        old = answer->sms_CB_MSG_IDS;
    modem_end(&q);
    if (!ok)
        return false;

    memcpy(missing, channels, sizeof(missing));
    const MS_T_MN_CB_MSG_ID_RANGE *ranges = old.sms_CB_MSG_ID_RANGE_LIST.ms_T_MN_CB_MSG_ID_RANGE;
    for (int i = 0; i < old.num_of_msgid && i < (int)(sizeof(old.sms_CB_MSG_ID_RANGE_LIST) /
                                                      sizeof(ranges[0])); i++) {
        for (int channel = ranges[i].start_pos; channel <= ranges[i].stop_pos; channel++) {
            char text[8];
            missing[channel / 8] &= ~(1 << channel % 8);
            snprintf(text, sizeof(text), "%d", channel);
            if (!has_channel(channels, channel) &&
                !TELL(sim, 0x42c1, SmsApi_RemoveCellBroadcastChnlReq, text))
                return false;
        }
    }
    for (int channel = 0; channel < CHANNELS; channel++) {
        uint8_t bytes[2] = { channel, channel >> 8 };
        if (has_channel(missing, channel) &&
            !TELL(sim, 0x42bf, SmsApi_AddCellBroadcastChnlReq, bytes, sizeof(bytes)))
            return false;
    }
    return true;
}

static bool start_cell_messages(int sim, const uint8_t *channels)
{
    MS_MN_CB_MSG_IDS ids;

    memset(&ids, 0, sizeof(ids));
    ids.result = /* here this is the number of ranges */
        find_ranges(channels, ids.ms_MN_CB_MSG_ID_RANGE_LIST.ms_MN_CB_MSG_ID_RANGE);
    if (!ids.result)
        return stop_cell_messages(sim);
    if (ids.result < 0) {
        ALOGE("sim %d: too many ranges of cell messages", sim);
        return false;
    }
    int count = 0;
    for (int i = 0; i < CHANNELS; i++)
        count += has_channel(channels, i);
    if (count <= MODEM_LIST_MAX && set_modem_list(sim, channels))
        return TELL(sim, 0x408, SmsApi_StartReceivingCellBroadcastReq);
    return TELL(sim, 0x41b5, SmsApi_StartCellBroadcastForCMASReq, &ids, NULL);
}

void set_cell_message_types(const struct request *request)
{
    const RIL_GSM_BroadcastSmsConfigInfo *infos = request->data;
    struct cell_messages *messages = &cell_messages[request->sim];
    uint8_t channels[sizeof(messages->channels)];

    memcpy(channels, messages->channels, sizeof(channels));
    for (size_t i = 0; i < request->size / sizeof(*infos); i++) {
        for (int j = infos[i].fromServiceId; j >= 0 && j <= infos[i].toServiceId && j < CHANNELS;
             j++) {
            if (infos[i].selected)
                channels[j / 8] |= 1 << j % 8;
            else
                channels[j / 8] &= ~(1 << j % 8);
        }
    }
    bool ok = !messages->active || start_cell_messages(request->sim, channels);
    if (ok)
        memcpy(messages->channels, channels, sizeof(channels));
    answer_result(request, ok);
}

void get_cell_message_types(const struct request *request)
{
    MS_MN_CB_MSG_ID_RANGE ranges[RANGES_MAX];
    RIL_GSM_BroadcastSmsConfigInfo infos[RANGES_MAX], *pointers[RANGES_MAX];
    int count = find_ranges(cell_messages[request->sim].channels, ranges);

    for (int i = 0; i < count; i++) {
        infos[i] = (RIL_GSM_BroadcastSmsConfigInfo) {
            ranges[i].start_pos, ranges[i].stop_pos, 0, 0xff, 1,
        };
        pointers[i] = &infos[i];
    }
    answer(request, count < 0 ? RIL_E_GENERIC_FAILURE : RIL_E_SUCCESS, pointers,
           count > 0 ? count * sizeof(pointers[0]) : 0);
}

void activate_cell_messages(const struct request *request)
{
    const int *off = request->data;
    struct cell_messages *messages = &cell_messages[request->sim];
    bool ok = *off ? stop_cell_messages(request->sim) :
                     start_cell_messages(request->sim, messages->channels);
    if (ok)
        messages->active = !*off;
    answer_result(request, ok);
}

/* 3GPP TS 23.038 5 */
static bool is_7bit(int coding)
{
    if (coding >> 6 == 1 || coding >> 4 == 9)
        return !(coding & 0xc);
    return coding != 0x11 && (coding >> 4 != 0xf || !(coding & 4));
}

/* The end of a page that is not full: 7 bit characters, all of them "carriage return" */
static void fill_page(uint8_t *page, int used, int size)
{
    for (int bit = used * 8 / 7 * 7; bit < size * 8 / 7 * 7; bit++) {
        int mask = 1 << bit % 8;
        if (0x0d >> bit % 7 & 1)
            page[bit / 8] |= mask;
        else
            page[bit / 8] &= ~mask;
    }
}

void on_cell_message(int sim, const void *content)
{
    const SmsStoredSmsCb *message = content;
    uint8_t pdu[6 + sizeof(message->values)] = { 0 }; /* 3GPP TS 23.041 9.4.1.2 */

    if (!message)
        return;
    int used = message->NoOctets < sizeof(message->values) ? message->NoOctets :
                                                             sizeof(message->values);
    pdu[0] = message->Serial >> 8;
    pdu[1] = message->Serial;
    pdu[2] = message->MsgId >> 8;
    pdu[3] = message->MsgId;
    pdu[4] = message->Dcs;
    pdu[5] = message->NoPage << 4 | (message->NbPages & 0xf);
    memcpy(&pdu[6], message->values, used);
    if (is_7bit(message->Dcs))
        fill_page(&pdu[6], used, sizeof(message->values));
    ALOGI("sim %d: cell message 0x%x, page %d of %d", sim, message->MsgId, message->NoPage,
          message->NbPages);
    send_event(RIL_UNSOL_RESPONSE_NEW_BROADCAST_SMS, pdu, sizeof(pdu), sim);
}
