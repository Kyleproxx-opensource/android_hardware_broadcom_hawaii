/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Services that the network keeps settings for: forwarding, waiting and barring
 * of calls, and the own number. 3GPP TS 24.080, the numbers are from TS 29.002.
 */
#define LOG_TAG "RIL"

#include <errno.h>
#include <log/log.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "modem.h"
#include "ril.h"

enum {
    REGISTER = 10,
    ERASE = 11,
    ACTIVATE = 12,
    DEACTIVATE = 13,
    INTERROGATE = 14,
    CHANGE_PASSWORD = 17,
};

enum { SERVICE_CLIP = 0x11, SERVICE_CLIR = 0x12, SERVICE_WAITING = 0x41 };

/* What an answer has */
enum {
    HAS_FORWARDING_0 = 0,
    HAS_FORWARDING = 1,
    HAS_BARRING = 2,
    HAS_STATUS = 4,
    HAS_GROUPS = 6,
    HAS_GENERAL = 7,
    HAS_ERROR = 12, /* and all after it */
};
enum { ERROR_WRONG_PASSWORD = 38 };

enum { STATUS_ACTIVE = 1, STATUS_PROVISIONED = 4 };

/* The element of the modem with the default for new calls, and one that switches notices on */
enum { ELEMENT_CLIR = 0x102, ELEMENT_NOTICES = 0x107 };

enum { GROUPS_MAX = 13, PASSWORD_LENGTH = 4, NETWORK_TIMEOUT = 60 };

/*
 * Questions to the network. Its answer has another transaction number, and only one
 * question for each SIM is possible at a time.
 */

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t answered = PTHREAD_COND_INITIALIZER;
static struct {
    bool waiting, done, refused;
    SS_SrvRel answer;
} network[SIM_COUNT_MAX];

void on_service_answer(int sim, const void *content)
{
    pthread_mutex_lock(&lock);
    if (network[sim].waiting && content) {
        network[sim].answer = *(const SS_SrvRel *)content;
        network[sim].done = true;
        pthread_cond_broadcast(&answered);
    }
    pthread_mutex_unlock(&lock);
}

/* The SIM card does not allow it */
void on_service_refused(int sim)
{
    pthread_mutex_lock(&lock);
    if (network[sim].waiting) {
        network[sim].done = network[sim].refused = true;
        pthread_cond_broadcast(&answered);
    }
    pthread_mutex_unlock(&lock);
}

static RIL_Errno convert_result(int result)
{
    return result == 0x38 || result == 0x68 || result == 0x95 || result == 0x160 ?
               RIL_E_FDN_CHECK_FAILURE : RIL_E_GENERIC_FAILURE;
}

/* Only for the queue of the services */
static RIL_Errno ask_network(int sim, SsApi_SrvReq *service, SS_SrvRel *answer)
{
    RIL_Errno error = RIL_E_SUCCESS;
    struct modem_question q;
    struct timespec end;

    pthread_mutex_lock(&lock);
    network[sim].waiting = true;
    network[sim].done = network[sim].refused = false;
    pthread_mutex_unlock(&lock);

    if (!MODEM_ASK(&q, sim, MODEM_ANY, SsApi_SsSrvReq, service))
        error = convert_result(q.result);
    else if (q.answer == 0xa26)
        on_service_answer(sim, q.data);
    else if (q.answer != 0x3b2b)
        error = RIL_E_GENERIC_FAILURE;
    modem_end(&q);

    clock_gettime(CLOCK_REALTIME, &end);
    end.tv_sec += NETWORK_TIMEOUT;
    pthread_mutex_lock(&lock);
    for (int e = 0; !error && !network[sim].done;) {
        if (e == ETIMEDOUT) {
            ALOGE("sim %d: no answer of the network", sim);
            error = RIL_E_GENERIC_FAILURE;
        } else {
            e = pthread_cond_timedwait(&answered, &lock, &end);
        }
    }
    network[sim].waiting = false;
    if (!error && network[sim].refused)
        error = RIL_E_GENERIC_FAILURE;
    if (!error)
        *answer = network[sim].answer;
    pthread_mutex_unlock(&lock);

    if (!error && answer->ss_SrvType >= HAS_ERROR) {
        int code = answer->u.value_0xc.ss_ErrorCode;
        ALOGE("sim %d: service %x, operation %d: refused, type %d, error %d", sim,
              service->ss_SrvReq.ss_Code, service->ss_SrvReq.ss_Operation, answer->ss_SrvType,
              answer->ss_SrvType == HAS_ERROR ? code : -1);
        error = answer->ss_SrvType == HAS_ERROR && code == ERROR_WRONG_PASSWORD ?
                    RIL_E_PASSWORD_INCORRECT : RIL_E_GENERIC_FAILURE;
    }
    return error;
}

/*
 * Groups of services
 */

enum { BEARER = 0x82, TELESERVICE = 0x83 };

/* The classes of Android are bits: voice 1, data 2, fax 4, SMS 8, data synchronous 16
 * and asynchronous 32, packet 64 and PAD 128 */
enum { CLASS_VOICE = 1, CLASS_ALL = 255 };

static const struct group {
    int service_class;
    BasicSrvGroup group;
} groups[] = {
    { 1, { TELESERVICE, 0x10 } },
    { 2, { TELESERVICE, 0x70 } },
    { 4, { TELESERVICE, 0x60 } },
    { 5, { TELESERVICE, 0x80 } },
    { 8, { TELESERVICE, 0x20 } },
    { 12, { TELESERVICE, 0x70 } },
    { 13, { TELESERVICE, 0x00 } },
    { 16, { BEARER, 0x58 } },
    { 32, { BEARER, 0x50 } },
    { 48, { BEARER, 0x00 } },
    { 64, { BEARER, 0x10 } },
    { 80, { BEARER, 0x68 } },
    { 128, { BEARER, 0x20 } },
    { 135, { TELESERVICE, 0x80 } },
    { 160, { BEARER, 0x60 } },
    { 240, { BEARER, 0x00 } },
};

/* Nothing means all of them */
static void set_group(BasicSrvGroup *group, int service_class)
{
    memset(group, 0, sizeof(*group));
    for (size_t i = 0; i < sizeof(groups) / sizeof(groups[0]); i++) {
        if (groups[i].service_class == service_class)
            *group = groups[i].group;
    }
}

static int get_class(const BasicSrvGroup *group)
{
    int content = group->content;
    if (group->basicSrvType == TELESERVICE) {
        if (content == 0x11 || content == 0x12 || content >> 4 == 0xd) /* kinds of speech */
            return CLASS_VOICE;
        if (content == 0x21 || content == 0x22)
            content = 0x20;
        if (content >= 0x61 && content <= 0x63)
            content = 0x60;
        if (content == 0x70)
            return 12;
    }
    for (size_t i = 0; i < sizeof(groups) / sizeof(groups[0]); i++) {
        if (groups[i].group.basicSrvType == group->basicSrvType &&
            groups[i].group.content == content)
            return groups[i].service_class;
    }
    return 0;
}

static int get_groups(const SS_BasicSrvInfo *list)
{
    int classes = 0;
    for (int i = 0; i < list->listSize && i < GROUPS_MAX; i++)
        classes |= get_class(&list->basicSrvGroup[i]);
    return classes;
}

static void answer_error(const struct request *request, RIL_Errno error)
{
    answer(request, error, NULL, 0);
}

/*
 * Waiting calls, and own number
 */

void get_call_waiting(const struct request *request)
{
    int wanted = *(const int *)request->data;
    SsApi_SrvReq service = { .ss_SrvReq = { .ss_Operation = INTERROGATE,
                                            .ss_Code = SERVICE_WAITING } };
    SS_SrvRel result;
    int values[2] = { 0, 0 }; /* on, for which classes */

    set_group(&service.ss_SrvReq.basicSrvGroup, wanted);
    RIL_Errno error = ask_network(request->sim, &service, &result);
    if (!error && result.ss_SrvType == HAS_STATUS) {
        values[0] = result.u.value_0x4 & STATUS_ACTIVE;
        values[1] = wanted ? wanted : CLASS_VOICE;
    } else if (!error && result.ss_SrvType == HAS_GROUPS) {
        values[1] = get_groups(&result.u.value_0x6);
        if (wanted)
            values[1] &= wanted;
        values[0] = values[1] != 0;
    } else if (!error) {
        error = RIL_E_GENERIC_FAILURE;
    }
    answer(request, error, error ? NULL : values, error ? 0 : sizeof(values));
}

void set_call_waiting(const struct request *request)
{
    const int *values = request->data;
    SsApi_SrvReq service = { .ss_SrvReq = { .ss_Operation = values[0] ? ACTIVATE : DEACTIVATE,
                                            .ss_Code = SERVICE_WAITING } };
    SS_SrvRel result;

    set_group(&service.ss_SrvReq.basicSrvGroup, request->size >= 2 * sizeof(int) ? values[1] : 0);
    answer_error(request, ask_network(request->sim, &service, &result));
}

/* Whether we see the numbers of others */
void get_clip(const struct request *request)
{
    SsApi_SrvReq service = { .ss_SrvReq = { .ss_Operation = INTERROGATE,
                                            .ss_Code = SERVICE_CLIP } };
    SS_SrvRel result;
    RIL_Errno error = ask_network(request->sim, &service, &result);

    if (error)
        answer_error(request, error);
    else if (result.ss_SrvType == HAS_STATUS)
        answer_number(request, (result.u.value_0x4 & (STATUS_ACTIVE | STATUS_PROVISIONED)) != 0);
    else
        answer_number(request, 2); /* not known */
}

/* Whether others do not see ours. TS 27.007 7.7: what we want, and what the network does. */
void get_clir(const struct request *request)
{
    SsApi_SrvReq service = { .ss_SrvReq = { .ss_Operation = INTERROGATE,
                                            .ss_Code = SERVICE_CLIR } };
    static const uint8_t options[] = { 1, 3, 4 }; /* always, unless, only when wanted */
    int values[2] = { 0, 2 };
    uint8_t wanted = 0;
    SS_SrvRel result;

    if (!ask_network(request->sim, &service, &result) && result.ss_SrvType == HAS_GENERAL) {
        const SS_GenSrvInfo *info = &result.u.value_0x7;
        if (!(info->ssStatus & STATUS_PROVISIONED))
            values[1] = 0;
        else if (info->include & 1 && info->ss_ClirOption >= 0 && info->ss_ClirOption < 3)
            values[1] = options[info->ss_ClirOption];
    }
    if (!modem_get_element(request->sim, ELEMENT_CLIR, &wanted, sizeof(wanted))) {
        answer_error(request, RIL_E_GENERIC_FAILURE);
        return;
    }
    values[0] = wanted;
    answer(request, RIL_E_SUCCESS, values, sizeof(values));
}

/* The modem keeps this itself, but it wants to be asked like for a service */
void set_clir(const struct request *request)
{
    static const uint8_t operations[] = { ERASE, ACTIVATE, DEACTIVATE };
    int wanted = *(const int *)request->data;
    SsApi_SrvReq service = { .ss_SrvReq = { .ss_Code = SERVICE_CLIR } };
    uint8_t value = 0xff;

    if (wanted < 0 || wanted > 2) {
        answer_error(request, RIL_E_INVALID_ARGUMENTS);
        return;
    }
    service.ss_SrvReq.ss_Operation = operations[wanted];
    bool ok = TELL(request->sim, 0x3b2b, SsApi_SsSrvReq, &service);
    for (int i = 0; ok && i < 30; i++) {
        if (modem_get_element(request->sim, ELEMENT_CLIR, &value, 1) && value == wanted)
            break;
        usleep(100000);
    }
    answer_error(request, ok && value == wanted ? RIL_E_SUCCESS : RIL_E_GENERIC_FAILURE);
}

/*
 * Forwarding
 */

/* In the order of RIL_CallForwardInfo.reason */
static const uint8_t reasons[] = {
    0x21, /* always */
    0x29, /* busy */
    0x2a, /* no answer */
    0x2b, /* cannot be reached */
    0x20, /* all */
    0x28, /* all but always */
};
enum { REASON_COUNT = sizeof(reasons) };

static void write_address(PartyAddress *address, const char *number, bool international)
{
    if (*number == '+') {
        international = true;
        number++;
    }
    address->typeOfNumber = international;
    address->numberPlanId = *number && !number[strspn(number, "0123456789")];
    address->length = strlen(number);
    memcpy(address->data, number, address->length);
}

void set_forwarding(const struct request *request)
{
    static const uint8_t operations[] = { DEACTIVATE, ACTIVATE, INTERROGATE, REGISTER, ERASE };
    const RIL_CallForwardInfo *info = request->data;
    const char *number = info->number ? info->number : "";
    SsApi_SrvReq service = { .configMode_0 = 0 };
    SS_CallForwardInfo *forward = (SS_CallForwardInfo *)service.ss_SrvReq.param;
    SS_SrvRel result;

    if (info->status < 0 || info->status > 4 || info->status == 2 || info->reason < 0 ||
        info->reason >= REASON_COUNT || strlen(number) >= sizeof(forward->partyAddress.data)) {
        answer_error(request, RIL_E_INVALID_ARGUMENTS);
        return;
    }
    service.ss_SrvReq.ss_Operation = operations[info->status];
    if (info->status == 1 && *number)
        service.ss_SrvReq.ss_Operation = REGISTER; /* that also activates it */
    service.ss_SrvReq.ss_Code = reasons[info->reason];
    set_group(&service.ss_SrvReq.basicSrvGroup, info->serviceClass);
    forward->include = 1;
    write_address(&forward->partyAddress, number, info->toa == 0x91);
    if (info->timeSeconds) {
        forward->include |= 4;
        forward->noReplyTime = info->timeSeconds;
    }
    answer_error(request, ask_network(request->sim, &service, &result));
}

static void read_address(char *number, const PartyAddress *address)
{
    int length = address->length < sizeof(address->data) ? address->length :
                                                           sizeof(address->data);
    bool plus = address->typeOfNumber == 1 && length && address->data[0] != '+';
    snprintf(number, sizeof(address->data) + 2, "%s%.*s", plus ? "+" : "", length,
             (const char *)address->data);
}

void get_forwarding(const struct request *request)
{
    const RIL_CallForwardInfo *wanted = request->data;
    RIL_CallForwardInfo infos[GROUPS_MAX], *pointers[GROUPS_MAX];
    char numbers[GROUPS_MAX][sizeof(((PartyAddress *)0)->data) + 2];
    SsApi_SrvReq service = { .ss_SrvReq = { .ss_Operation = INTERROGATE } };
    int count = 1, reason = wanted->reason;
    SS_SrvRel result;

    if (reason < 0 || reason >= REASON_COUNT) {
        answer_error(request, RIL_E_INVALID_ARGUMENTS);
        return;
    }
    service.ss_SrvReq.ss_Code = reasons[reason];
    set_group(&service.ss_SrvReq.basicSrvGroup, wanted->serviceClass);
    RIL_Errno error = ask_network(request->sim, &service, &result);
    if (!error && result.ss_SrvType != HAS_STATUS && result.ss_SrvType != HAS_FORWARDING &&
        result.ss_SrvType != HAS_FORWARDING_0)
        error = RIL_E_GENERIC_FAILURE;
    if (error) {
        answer_error(request, error);
        return;
    }

    for (int i = 0; i < REASON_COUNT; i++) {
        if (reasons[i] == result.ss_Code)
            reason = i;
    }
    memset(infos, 0, sizeof(infos));
    if (result.ss_SrvType == HAS_STATUS) {
        int on = STATUS_ACTIVE | STATUS_PROVISIONED;
        infos[0].status = (result.u.value_0x4 & on) == on;
    } else {
        const SS_FwdFeatureInfo *list = &result.u.value_0x1;
        count = list->listSize < GROUPS_MAX ? list->listSize : GROUPS_MAX;
        for (int i = 0; i < count; i++) {
            const SS_FwdFeature *f = &list->ss_FwdFeature[i];
            const PartyAddress *address = f->include & 0x40 ? &f->partyAddress_9c :
                                          f->include & 4 ? &f->partyAddress_10 : NULL;
            infos[i].status = f->include & 2 ? f->ssStatus & STATUS_ACTIVE : 1;
            infos[i].serviceClass = f->include & 1 ? get_class(&f->basicSrvGroup) : 0;
            infos[i].timeSeconds = f->include & 0x20 ? f->noReplyTime : 0;
            if (address) {
                read_address(numbers[i], address);
                infos[i].number = numbers[i];
                infos[i].toa = address->typeOfNumber == 1 ? 0x91 : 0x81;
            }
        }
    }
    for (int i = 0; i < count; i++) {
        infos[i].reason = reason;
        if (count == 1 && !infos[i].serviceClass)
            infos[i].serviceClass = wanted->serviceClass ? wanted->serviceClass : CLASS_ALL;
        pointers[i] = &infos[i];
    }
    answer(request, RIL_E_SUCCESS, pointers, count * sizeof(pointers[0]));
}

/*
 * Barring
 */

static const struct {
    char name[3];
    uint8_t code;
    bool only_off; /* several ones, which can only be switched off together */
} barrings[] = {
    { "AO", 0x92, false }, /* all outgoing calls */
    { "OI", 0x93, false }, /* outgoing international */
    { "OX", 0x94, false }, /* the same, but not to the home country */
    { "AI", 0x9a, false }, /* all incoming */
    { "IR", 0x9b, false }, /* incoming when abroad */
    { "AB", 0x90, true },
    { "AG", 0x91, true }, /* outgoing */
    { "AC", 0x99, true }, /* incoming */
};

/* Its place in the list, or -1 */
static int find_barring(const char *name)
{
    for (size_t i = 0; name && i < sizeof(barrings) / sizeof(barrings[0]); i++) {
        if (!strcmp(barrings[i].name, name))
            return i;
    }
    return -1;
}

static const char *get_text(const struct request *request, size_t i)
{
    return i < request->size / sizeof(char *) ? ((const char *const *)request->data)[i] : NULL;
}

bool is_barring(const struct request *request)
{
    return find_barring(get_text(request, 0)) >= 0;
}

static int get_class_text(const struct request *request, int i)
{
    const char *text = get_text(request, i);
    return text ? atoi(text) : 0;
}

static bool copy_password(uint8_t *out, const char *password)
{
    if (!password || strlen(password) != PASSWORD_LENGTH ||
        strspn(password, "0123456789") != PASSWORD_LENGTH)
        return false;
    memcpy(out, password, PASSWORD_LENGTH);
    return true;
}

/* Facility, password, class. The answer has the classes. */
void get_barring(const struct request *request)
{
    int wanted = get_class_text(request, 2), classes = 0;
    int code = barrings[find_barring(get_text(request, 0))].code;
    SsApi_SrvReq service = { .ss_SrvReq = { .ss_Operation = INTERROGATE, .ss_Code = code } };
    SS_SrvRel result;

    set_group(&service.ss_SrvReq.basicSrvGroup, wanted);
    RIL_Errno error = ask_network(request->sim, &service, &result);
    if (error) {
        answer_error(request, error);
        return;
    }
    switch (result.ss_SrvType) {
    case HAS_STATUS: {
        int on = STATUS_ACTIVE | STATUS_PROVISIONED;
        if ((result.u.value_0x4 & on) == on)
            classes = wanted ? wanted : CLASS_VOICE;
        break;
    }
    case HAS_GROUPS:
        classes = get_groups(&result.u.value_0x6);
        break;
    case HAS_BARRING: {
        const SS_CallBarInfo *list = &result.u.value_0x2;
        for (int i = 0; i < list->listSize && i < GROUPS_MAX; i++) {
            const SS_CallBarFeature *f = &list->ss_CallBarFeature[i];
            if (!(f->include & 2) || f->ssStatus & STATUS_ACTIVE)
                classes |= f->include & 1 ? get_class(&f->basicSrvGroup) : CLASS_VOICE;
        }
        break;
    }
    default:
        answer_error(request, RIL_E_GENERIC_FAILURE);
        return;
    }
    answer_number(request, classes);
}

/* Facility, "1" is on, password, class */
void set_barring(const struct request *request)
{
    int i = find_barring(get_text(request, 0)), attempts = -1; /* not known */
    const char *on = get_text(request, 1);
    bool active = on && !strcmp(on, "1");
    SsApi_SrvReq service = { .ss_SrvReq = { .ss_Operation = active ? ACTIVATE : DEACTIVATE,
                                            .ss_Code = barrings[i].code } };
    RIL_Errno error = RIL_E_PASSWORD_INCORRECT;
    SS_SrvRel result;

    set_group(&service.ss_SrvReq.basicSrvGroup, get_class_text(request, 3));
    if (active && barrings[i].only_off)
        error = RIL_E_INVALID_ARGUMENTS;
    else if (copy_password(((SS_Password *)service.ss_SrvReq.param)->data_0,
                           get_text(request, 2)))
        error = ask_network(request->sim, &service, &result);
    answer(request, error, &attempts, sizeof(attempts));
}

/* Facility, old and new one */
void change_barring_password(const struct request *request)
{
    int i = find_barring(get_text(request, 0));
    SsApi_SrvReq service = { .ss_SrvReq = { .ss_Operation = CHANGE_PASSWORD } };
    SS_Password *password = (SS_Password *)service.ss_SrvReq.param;
    SS_SrvRel result;

    if (i < 0 || !copy_password(password->data_0, get_text(request, 1)) ||
        !copy_password(password->data_4, get_text(request, 2))) {
        answer_error(request, i < 0 ? RIL_E_INVALID_ARGUMENTS : RIL_E_PASSWORD_INCORRECT);
        return;
    }
    memcpy(password->data_8, password->data_4, PASSWORD_LENGTH);
    service.ss_SrvReq.ss_Code = barrings[i].code;
    answer_error(request, ask_network(request->sim, &service, &result));
}

/*
 * What the network tells about calls, TS 27.007 7.17
 */

enum { FOR_MADE = 0, FOR_RECEIVED = 1 };
enum { INDEX_NONE = 0 };

void set_service_notices(const struct request *request)
{
    bool on = *(const int *)request->data != 0;
    answer_error(request, modem_set_flag(request->sim, ELEMENT_NOTICES, on) ?
                              RIL_E_SUCCESS : RIL_E_GENERIC_FAILURE);
}

static void send_notice(int sim, int type, int code, int index, int toa, const char *number)
{
    RIL_SuppSvcNotification notice = {
        .notificationType = type,
        .code = code,
        .index = index,
        .type = toa,
        .number = (char *)number,
    };
    send_event(RIL_UNSOL_SUPP_SVC_NOTIFICATION, &notice, sizeof(notice), sim);
}

/* The modem's code to that of TS 27.007, or -1 */
static int convert_notice(int code, bool received)
{
    if (received)
        return code == 9 ? 0 : code == 14 ? 1 : code == 27 ? 6 : code == 29 ? 9 : -1;
    switch (code) {
    case 2:
    case 8:
        return 0;
    case 3:
        return 1;
    case 7:
        return 2;
    case 10:
        return 3;
    case 14:
        return 4;
    case 17:
    case 18:
    case 19:
    case 20:
        return 5;
    case 15:
    case 16:
    case 21:
    case 22:
    case 23:
    case 28:
        return 6;
    }
    return -1;
}

/* Asks the modem for the call, so it needs the queue of the calls */
static void handle_notice(const struct request *request)
{
    enum { TRANSFERRED = 24, USER_GROUP = 14 };
    const SS_CallNotification *notice = request->data;
    int type = get_call_type(request->sim, notice->callIndex);

    if (type < 0)
        return;
    if (type & 1 && notice->callNotifySS == TRANSFERRED) {
        const EctRdnInfo *other = &notice->ssNotifyParam.ectRdnInfo;
        char number[sizeof(other->telephoneNumber.data) + 1];
        bool known = other->present_allowed_add == 1 || other->present_restricted_add == 1;
        snprintf(number, sizeof(number), "%.*s", (int)sizeof(other->telephoneNumber.data),
                 (const char *)other->telephoneNumber.data);
        int toa = 0x80 | other->telephoneNumber.gsm_TON << 4 | other->telephoneNumber.gsm_NPI;
        send_notice(request->sim, FOR_RECEIVED, other->ectCallState ? 8 : 7, INDEX_NONE,
                    known ? toa : 0, known ? number : NULL);
        return;
    }
    int code = convert_notice(notice->callNotifySS, type & 1);
    if (code >= 0)
        send_notice(request->sim, type & 1 ? FOR_RECEIVED : FOR_MADE, code,
                    notice->callNotifySS == USER_GROUP ? notice->ssNotifyParam.cug_index :
                                                         INDEX_NONE, 0, NULL);
}

void on_service_notice(int sim, const void *content)
{
    if (content)
        run_later(sim, CALLS, handle_notice, content, sizeof(SS_CallNotification));
}

/* One that comes in a message about a call */
void on_call_notice(int sim, const void *content)
{
    enum { CODE = 1, STATUS = 2, NOTIFICATION = 4, WAITING = 8, HOLD = 0x10, CONFERENCE = 0x20,
           HIDDEN_NUMBER = 0x80, TRANSFER = 0x100 };
    const CC_NotifySsInd *message = content;
    if (!message)
        return;
    const SS_NotifySs *n = &message->ss_NotifySs;
    bool received = message->cCallType & 1;
    int code = -1;

    if (!received) {
        if (n->include & CODE && (!(n->include & STATUS) || n->ssStatus & STATUS_ACTIVE)) {
            int service = n->ss_Code;
            code = service == 0x21 ? 0 : service == 0x28 ? 1 :
                   service >= 0x90 && service <= 0x94 ? 5 :
                   service >= 0x99 && service <= 0x9b ? 6 : -1;
        }
        if (n->include & NOTIFICATION)
            code = n->ssNotific & 2 ? 0 : n->ssNotific & 4 ? 2 : code;
        else if (n->include & WAITING)
            code = 3;
        else if (n->include & HIDDEN_NUMBER)
            code = 7;
        if (code >= 0)
            send_notice(sim, FOR_MADE, code, INDEX_NONE, 0, NULL);
    } else if (n->include & NOTIFICATION && n->ssNotific & 1) {
        send_notice(sim, FOR_RECEIVED, 0, INDEX_NONE, 0, NULL);
        return;
    }

    /* These are told as if the call were received */
    if (n->include & HOLD) {
        send_notice(sim, FOR_RECEIVED, n->ss_CallHold & 1 ? 2 : 3, INDEX_NONE, 0, NULL);
    } else if (n->include & CONFERENCE) {
        send_notice(sim, FOR_RECEIVED, 4, INDEX_NONE, 0, NULL);
    } else if (n->include & TRANSFER) {
        const SS_EctIndInfo *info = &n->ss_EctIndInfo;
        char number[sizeof(info->partyAddress.data) + 2];
        bool known = info->ss_Presentation == 1;
        read_address(number, &info->partyAddress);
        int toa = 0x80 | info->partyAddress.typeOfNumber << 4 | info->partyAddress.numberPlanId;
        send_notice(sim, FOR_RECEIVED, info->ss_EctCallState ? 8 : 7, INDEX_NONE,
                    known ? toa : 0, known ? number : NULL);
    }
}
