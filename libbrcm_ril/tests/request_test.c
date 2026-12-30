/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * For development only: requests that Android does not make by itself. Run it
 * after rild has started the modem, and stop rild before. It sends nothing to
 * the network. The message that it writes to the SIM card is deleted again.
 */
/* for their inner parts */
#include "../data.c"
#undef LOG_TAG
#define lock toolkit_lock
#include "../toolkit.c"
#undef lock
#undef LOG_TAG
#include "../sim_files.c"
#undef LOG_TAG
#include "../gps.c"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../modem.h"
#include "../ril.h"

const RIL_RadioFunctions *open_RIL_Init(const struct RIL_Env *e, int argc, char **argv);

static const RIL_RadioFunctions *functions;
static pthread_mutex_t test_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static bool done;
static RIL_Errno error;
static uint8_t result[4096];
static size_t result_size;
static char result_text[2048];
static int failures;

static void on_complete(RIL_Token t, RIL_Errno e, void *data, size_t size)
{
    pthread_mutex_lock(&test_lock);
    memset(result, 0, sizeof(result));
    result_text[0] = 0;
    error = e;
    result_size = size;
    if (data)
        memcpy(result, data, size < sizeof(result) - 1 ? size : sizeof(result) - 1);
    if (data && *(int *)t == RIL_REQUEST_SIM_IO)
        snprintf(result_text, sizeof(result_text), "%s",
                 ((RIL_SIM_IO_Response *)data)->simResponse);
    if (data && *(int *)t == RIL_REQUEST_GSM_GET_BROADCAST_SMS_CONFIG) {
        RIL_GSM_BroadcastSmsConfigInfo **infos = data;
        for (size_t i = 0; i < size / sizeof(infos[0]); i++)
            sprintf(result_text + strlen(result_text), " %d-%d", infos[i]->fromServiceId,
                    infos[i]->toServiceId);
    }
    if (data && *(int *)t == RIL_REQUEST_QUERY_AVAILABLE_NETWORKS) {
        char **fields = data;
        for (size_t i = 0; i + 3 < size / sizeof(fields[0]); i += 4)
            printf("  %s, %s, %s, %s\n", fields[i], fields[i + 1], fields[i + 2], fields[i + 3]);
    }
    done = true;
    pthread_cond_signal(&changed);
    pthread_mutex_unlock(&test_lock);
}

static int event, test_sim;
static char ussd_type;
static char ussd_text[700];
static int first_event, first_number; /* since it was set to 0 */
static uint8_t event_data[512];
static size_t event_size;

static void on_event(int number, const void *data, size_t size, RIL_SOCKET_ID sim)
{
    printf("  event %d, %zu bytes\n", number, size);
    if (number == RIL_UNSOL_ON_USSD) {
        ussd_type = ((const char *const *)data)[0][0];
        snprintf(ussd_text, sizeof(ussd_text), "%s", ((const char *const *)data)[1]);
    }
    event = number;
    if (!first_event) {
        first_event = number;
        first_number = data && size >= sizeof(int) ? *(const int *)data : -1;
    }
    event_size = size;
    memset(event_data, 0, sizeof(event_data));
    memcpy(event_data, data, data && size < sizeof(event_data) ? size : 0);
}

static void on_timed(RIL_TimedCallback callback, void *param, const struct timeval *time)
{
}

static bool ask(int number, const void *data, size_t size)
{
    struct timespec end;
    clock_gettime(CLOCK_REALTIME, &end);
    end.tv_sec += 400;
    done = false;
    error = RIL_E_GENERIC_FAILURE;
    functions->onRequest(number, (void *)data, size, &number,
                         test_sim ? RIL_SOCKET_2 : RIL_SOCKET_1);
    pthread_mutex_lock(&test_lock);
    int failed = 0;
    while (!done && !failed)
        failed = pthread_cond_timedwait(&changed, &test_lock, &end);
    pthread_mutex_unlock(&test_lock);
    if (!done) {
        printf("request %d: no answer\n", number);
        exit(1);
    }
    return !error;
}

static void check(const char *what, bool ok)
{
    printf("%s: %s (error %d)\n", what, ok ? "ok" : "FAILED", error);
    failures += !ok;
}

/* A record of the list of messages; the first byte is 0 if it is free */
static bool read_message(int record)
{
    RIL_SIM_IO_v6 io = {
        .command = 0xb2, .fileid = 0x6f3c, .path = "3F007F10", .p1 = record, .p2 = 4, .p3 = 176,
    };
    return ask(RIL_REQUEST_SIM_IO, &io, sizeof(io));
}

static void test_messages(void)
{
    /* "Hello" from +15551001 */
    static char pdu[] = "04089151550110000062212150000000" "05C8329BFD06";
    RIL_SMS_WriteArgs args = { .status = 1, .pdu = pdu };

    check("write a message", ask(RIL_REQUEST_WRITE_SMS_TO_SIM, &args, sizeof(args)));
    int record = *(int *)result;
    if (error || record < 1)
        return;
    printf("  record %d\n", record);
    check("read it", read_message(record) && !strncmp(result_text, "01", 2) &&
                     !strncmp(result_text + 2, "00", 2) &&
                     !strncmp(result_text + 4, pdu, strlen(pdu)));
    if (strncmp(result_text + 4, pdu, strlen(pdu))) {
        printf("  this is not the test message, it stays\n");
        return;
    }
    check("delete it", ask(RIL_REQUEST_DELETE_SMS_ON_SIM, &record, sizeof(record)));
    check("it is gone", read_message(record) && !strncmp(result_text, "00", 2));

    int bad = 0;
    check("refuse record 0", !ask(RIL_REQUEST_DELETE_SMS_ON_SIM, &bad, sizeof(bad)));
    args.pdu = (char *)"04xx";
    check("refuse a bad message", !ask(RIL_REQUEST_WRITE_SMS_TO_SIM, &args, sizeof(args)));
}

static void test_center(void)
{
    char center[64];
    bool ok = ask(RIL_REQUEST_GET_SMSC_ADDRESS, NULL, 0) && result[0] == '"';
    check("get the service center", ok);
    if (!ok)
        return;
    snprintf(center, sizeof(center), "%s", (char *)result);
    printf("  %zu characters, with +: %d\n", strlen(center), center[1] == '+');
    if (strlen(center) < 8)
        return;
    check("set the same", ask(RIL_REQUEST_SET_SMSC_ADDRESS, center, sizeof(char *)));
    check("it is still the same", ask(RIL_REQUEST_GET_SMSC_ADDRESS, NULL, 0) &&
                                  !strcmp(center, (char *)result));
    check("refuse a bad one", !ask(RIL_REQUEST_SET_SMSC_ADDRESS, "+61abc", sizeof(char *)));
}

static bool set_types(int from, int to, bool selected)
{
    RIL_GSM_BroadcastSmsConfigInfo info = { from, to, 0, 0xff, selected }, *list[] = { &info };
    return ask(RIL_REQUEST_GSM_SET_BROADCAST_SMS_CONFIG, list, sizeof(list));
}

static bool activate(int off)
{
    return ask(RIL_REQUEST_GSM_SMS_BROADCAST_ACTIVATION, &off, sizeof(off));
}

/* What the modem itself says */
static char modem_types[512];
static void read_modem_types(void)
{
    struct modem_question q;
    const SmsApi_GetCBMI_Rsp *ids;
    if (MODEM_ASK(&q, 0, 0x42c5, SmsApi_GetCBMI) && (ids = q.data)) {
        modem_types[0] = 0;
        const MS_T_MN_CB_MSG_ID_RANGE *range =
            ids->sms_CB_MSG_IDS.sms_CB_MSG_ID_RANGE_LIST.ms_T_MN_CB_MSG_ID_RANGE;
        for (int i = 0; i < ids->sms_CB_MSG_IDS.num_of_msgid && i < 29; i++)
            sprintf(modem_types + strlen(modem_types), " %d-%d", range[i].start_pos,
                    range[i].stop_pos);
        printf("  modem:%s\n", modem_types);
    } else {
        strcpy(modem_types, "?");
    }
    modem_end(&q);
}

static bool has_types(const char *expected)
{
    return ask(RIL_REQUEST_GSM_GET_BROADCAST_SMS_CONFIG, NULL, 0) &&
           !strcmp(result_text, expected);
}

static void test_cell_messages(void)
{
    char old[sizeof(modem_types)];
    read_modem_types();
    strcpy(old, modem_types);

    check("want a few", set_types(4352, 4353, true) && set_types(919, 919, true) && activate(0));
    read_modem_types();
    check("the modem has them", strstr(modem_types, "919-919") &&
                                strstr(modem_types, "4352-435") && !strstr(modem_types, "50-50"));
    check("all alerts", set_types(4352, 6399, true));
    check("without a part", set_types(4400, 4500, false));
    check("the list", has_types(" 919-919 4352-4399 4501-6399"));
    check("none", set_types(0, 0xffff, false) && has_types(""));

    bool ok = true;
    int from, to, length;
    for (const char *s = old; sscanf(s, " %d-%d%n", &from, &to, &length) == 2; s += length)
        ok = ok && set_types(from, to, true);
    read_modem_types();
    check("the old ones again", ok && strlen(old) == strlen(modem_types));
    check("stop", activate(1));
}

/* As if they came from the modem */
static void test_received(void)
{
    static const uint8_t full[] = { /* "Test", then "carriage return" to the end */
        0xd4, 0xf2, 0x9c, 0xde, 0x68, 0x34, 0x1a, 0x8d,
    };
    SmsSimMsg message = { .smsMti = 0, .pduSize = 4, .textData = { 0x00, 0x04, 0xab, 0x0c } };
    SmsStoredSmsCb cell = {
        .Serial = 0x4012, .MsgId = 0x1112, .Dcs = 0x0f, .NbPages = 3, .NoPage = 2, .NoOctets = 4,
        .values = { 0xd4, 0xf2, 0x9c, 0x0e },
    };
    SmsIncMsgStoredResult stored = { .rec_no = 4 };

    on_modem_notification(0, 0x400, 0, &message);
    check("message", event == RIL_UNSOL_RESPONSE_NEW_SMS &&
                     !strcmp((char *)event_data, "0004AB0C"));
    on_modem_notification(0, 0x404, 0, &message);
    check("report", event == RIL_UNSOL_RESPONSE_NEW_SMS_STATUS_REPORT &&
                    !strcmp((char *)event_data, "000004AB0C"));
    on_modem_notification(0, 0x401, 0, &stored);
    check("on the SIM", event == RIL_UNSOL_RESPONSE_NEW_SMS_ON_SIM && *(int *)event_data == 5);
    on_modem_notification(0, 0x402, 0, &cell);
    check("alert", event == RIL_UNSOL_RESPONSE_NEW_BROADCAST_SMS && event_size == 88 &&
                   !memcmp(event_data, "\x40\x12\x11\x12\x0f\x23", 6) &&
                   !memcmp(event_data + 6, full, sizeof(full)));
    cell.Dcs = 0x48; /* 16 bit characters stay as they are */
    on_modem_notification(0, 0x402, 0, &cell);
    check("other alert", event_data[6 + 3] == 0x0e && !event_data[6 + 4]);
    event = 0;
    on_modem_notification(0, 0x400, 0, NULL);
    check("nothing without content", !event);
}

/* No call is made */
static void test_calls(void)
{
    int number = 5;
    RIL_Dial bad = { .address = "12x4" };
    CallStatusMsg status = { .callIndex = 1, .cCallType = 0, .cCallState = 6 };
    VoiceCallConnectMsg connected = { .callIndex = 1 };
    VoiceCallPreConnectMsg progress = { .callIndex = 1, .progressInd = 8 };
    VoiceCallReleaseMsg end = { .callIndex = 1, .cause = 17 };

    check("no calls", ask(RIL_REQUEST_GET_CURRENT_CALLS, NULL, 0) && !result_size);
    check("refuse a bad number", !ask(RIL_REQUEST_DIAL, &bad, sizeof(bad)));
    check("its cause", ask(RIL_REQUEST_LAST_CALL_FAIL_CAUSE, NULL, 0) &&
                       *(int *)result == CALL_FAIL_INVALID_NUMBER_FORMAT);
    check("nothing to end", !ask(RIL_REQUEST_HANGUP, &number, sizeof(number)));
    check("nothing to answer", !ask(RIL_REQUEST_ANSWER, NULL, 0));
    check("nothing to switch", !ask(RIL_REQUEST_SWITCH_WAITING_OR_HOLDING_AND_ACTIVE, NULL, 0));
    check("nothing to join", !ask(RIL_REQUEST_CONFERENCE, NULL, 0));
    check("no tone", !ask(RIL_REQUEST_DTMF_START, "5", sizeof(char *)));
    check("mute", ask(RIL_REQUEST_SET_MUTE, &number, sizeof(number)) &&
                  ask(RIL_REQUEST_GET_MUTE, NULL, 0) && *(int *)result == 1);
    number = 0;
    ask(RIL_REQUEST_SET_MUTE, &number, sizeof(number));

    first_event = 0;
    on_modem_notification(0, 0x310, 0, &status);
    check("the phone plays the tone", first_event == RIL_UNSOL_RINGBACK_TONE && first_number == 1);
    first_event = 0;
    on_modem_notification(0, 0x301, 0, &connected);
    check("until somebody answers", first_event == RIL_UNSOL_RINGBACK_TONE && !first_number);
    on_modem_notification(0, 0x304, 0, &progress);
    first_event = 0;
    on_modem_notification(0, 0x310, 0, &status);
    check("not when the network does", first_event == RIL_UNSOL_RESPONSE_CALL_STATE_CHANGED);
    on_modem_notification(0, 0x305, 0, &end);
    check("busy", ask(RIL_REQUEST_LAST_CALL_FAIL_CAUSE, NULL, 0) &&
                  *(int *)result == CALL_FAIL_BUSY);
    on_modem_notification(0, 0x305, 352, NULL);
    check("still busy", ask(RIL_REQUEST_LAST_CALL_FAIL_CAUSE, NULL, 0) &&
                        *(int *)result == CALL_FAIL_BUSY);
    check("emergency numbers", is_emergency_number(0, "112") && is_emergency_number(0, "911") &&
                               is_emergency_number(0, "000") && !is_emergency_number(0, "11") &&
                               !is_emergency_number(0, "1123") && !is_emergency_number(0, "") &&
                               !is_emergency_number(0, "112,911"));
}

static void test_text(void)
{
    static const uint8_t hello[] = { 0xe8, 0x32, 0x9b, 0xfd, 0x06 };
    static const uint8_t seven[] = { 0x31, 0xd9, 0x8c, 0x56, 0xb3, 0xdd, 0x1a }; /* 1234567, CR */
    static const uint8_t euro[] = { 0x9b, 0x32 };
    static const uint8_t wide[] = { 0x00, 0x41, 0x20, 0xac, 0xd8, 0x3d, 0xde, 0x00 };
    uint8_t code[10];
    char text[40];

    check("write a code", write_7bit(code, 10, "*100#") == 5 && !memcmp(code, "*100#", 5));
    check("write others", write_7bit(code, 10, "@\xe2\x82\xac") == 3 && !code[0] &&
                          code[1] == 0x1b && code[2] == 0x65);
    check("not possible", write_7bit(code, 10, "\xe0\xa4\x95") == -1 &&
                          write_7bit(code, 4, "*100#") == -1 && write_7bit(code, 4, "\xff") == -1);
    read_text(text, sizeof(text), 0x0f, hello, sizeof(hello));
    check("read 7 bit", !strcmp(text, "hello"));
    read_text(text, sizeof(text), 0x0f, seven, sizeof(seven));
    check("without the filling", !strcmp(text, "1234567"));
    read_text(text, sizeof(text), 0x0f, euro, sizeof(euro));
    check("read the euro sign", !strcmp(text, "\xe2\x82\xac"));
    read_text(text, sizeof(text), 0x48, wide, sizeof(wide));
    check("read 16 bit", !strcmp(text, "A\xe2\x82\xac\xf0\x9f\x98\x80"));
    read_text(text, 4, 0x48, wide, sizeof(wide));
    check("only what fits", !strcmp(text, "A"));
}

/* Nothing is changed in the network, and no code is sent */
static void test_services(void)
{
    static SS_SrvInd started = { .ss_Operation = 0x3c, .ss_SrvType = 10 };
    static SS_SrvRel end = { .ss_Operation = 0x3b, .ss_SrvType = 11 };
    static CC_NotifySsInd held = { .ss_NotifySs = { .include = 0x10, .ss_CallHold = 1 } };
    int old[2], number = 1, none = 0, bad = 7;
    char *password[] = { "AO", "1", "12", "1" }, *group[] = { "AB", "1", "1234", "1" };
    char *change[] = { "AB", "1234", "abcd" };
    RIL_CallForwardInfo forward = { .status = 2, .number = "123" };

    check("own number setting", ask(RIL_REQUEST_GET_CLIR, NULL, 0) && result_size == 8);
    memcpy(old, result, sizeof(old));
    printf("  %d %d\n", old[0], old[1]);
    check("hide it", ask(RIL_REQUEST_SET_CLIR, &number, sizeof(number)));
    check("it is hidden", ask(RIL_REQUEST_GET_CLIR, NULL, 0) && *(int *)result == 1);
    check("as before", ask(RIL_REQUEST_SET_CLIR, &old[0], sizeof(old[0])) &&
                       ask(RIL_REQUEST_GET_CLIR, NULL, 0) && *(int *)result == old[0]);
    check("refuse another", !ask(RIL_REQUEST_SET_CLIR, &bad, sizeof(bad)));
    ask(RIL_REQUEST_QUERY_CALL_WAITING, &none, sizeof(none));
    printf("  call waiting: error %d\n", error);
    check("refuse a bad password", !ask(RIL_REQUEST_SET_FACILITY_LOCK, password, 16));
    check("refuse to bar a group", !ask(RIL_REQUEST_SET_FACILITY_LOCK, group, 16));
    check("refuse a bad new one", !ask(RIL_REQUEST_CHANGE_BARRING_PASSWORD, change, 12));
    check("refuse a bad action", !ask(RIL_REQUEST_SET_CALL_FORWARD, &forward, sizeof(forward)));
    check("the SIM lock still works", ask(RIL_REQUEST_QUERY_FACILITY_LOCK,
                                          (char *[]) { "SC", "", "7" }, 12));
    uint8_t notices = 0, now = 0;
    modem_get_element(0, 0x107, &notices, 1);
    check("notices", ask(RIL_REQUEST_SET_SUPP_SVC_NOTIFICATION, &number, sizeof(number)) &&
                     modem_get_element(0, 0x107, &now, 1) && now == 1);
    printf("  before: %d\n", notices);
    modem_set_element(0, 0x107, &notices, 1);
    check("refuse a bad code", !ask(RIL_REQUEST_SEND_USSD, "\xe0\xa4\x95", sizeof(char *)));

    started.u.value_0xa = (SS_UssdInfo) { .dcs = 0x0f, .length = 5,
                                            .data = { 0xe8, 0x32, 0x9b, 0xfd, 0x06 } };
    ussd_type = 0;
    on_modem_notification(0, 0xa26, 0, &end);
    check("no session", !ussd_type);
    on_modem_notification(0, 0xa27, 0, &started);
    check("the network asks", ussd_type == '1' && !strcmp(ussd_text, "hello"));
    on_modem_notification(0, 0xa26, 0, &end);
    check("and ends it", ussd_type == '0' && !ussd_text[0]);
    end.ss_SrvType = 12;
    on_modem_notification(0, 0xa27, 0, &started);
    on_modem_notification(0, 0xa26, 0, &end);
    check("with an error", ussd_type == '4');
    first_event = 0;
    on_modem_notification(0, 0x352, 0, &held);
    check("on hold", first_event == RIL_UNSOL_SUPP_SVC_NOTIFICATION && first_number == 1);
}

/* No connection is made */
static bool has_networks(int first, int second)
{
    int32_t networks[2] = { -1, -1 };
    modem_get_element(0, 0xd03, &networks[0], sizeof(networks[0]));
    modem_get_element(1, 0xd03, &networks[1], sizeof(networks[1]));
    return networks[0] == first && networks[1] == second;
}

static void test_data(void)
{
    char *settings[] = { "1", "0", "test", "", "", "0", "IP", NULL };
    char *number[] = { "8", "0" };
    int type, gsm = PREF_NET_TYPE_GSM_ONLY, on = 1;
    char command[100];
    static const PCHPDPAddressIE both = { .data = { 22, 1, 0x8d, 10, 1, 2, 3, 0xfe, 0x80, 0, 0, 0,
                                                    0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8 } };
    static const PCHPDPAddressIE unknown = { .data = { 2, 1, 0x99 } };
    static const PCHDNSAddr none, server = { .data = { 10, 0, 0, 53 } };
    struct connection *c;

    check("no connections", ask(RIL_REQUEST_DATA_CALL_LIST, NULL, 0) && !result_size);
    if (!has_data_network(0))
        check("no network", !ask(RIL_REQUEST_SETUP_DATA_CALL, settings, sizeof(settings)) &&
                            error == RIL_E_OP_NOT_ALLOWED_BEFORE_REG_TO_NW);
    check("nothing to end", ask(RIL_REQUEST_DEACTIVATE_DATA_CALL, number, sizeof(number)));
    check("network type", ask(RIL_REQUEST_GET_PREFERRED_NETWORK_TYPE, NULL, 0));
    type = *(int *)result;
    check("only 2G", ask(RIL_REQUEST_SET_PREFERRED_NETWORK_TYPE, &gsm, sizeof(gsm)) &&
                     ask(RIL_REQUEST_GET_PREFERRED_NETWORK_TYPE, NULL, 0) &&
                     *(int *)result == gsm);
    check("as before", ask(RIL_REQUEST_SET_PREFERRED_NETWORK_TYPE, &type, sizeof(type)) &&
                       has_networks(2, 0));
    check("data allowed", ask(RIL_REQUEST_ALLOW_DATA, &on, sizeof(on)));
    test_sim = 1;
    check("data for the other SIM", ask(RIL_REQUEST_ALLOW_DATA, &on, sizeof(on)) &&
                                    has_networks(0, 2));
    test_sim = 0;
    check("and back", ask(RIL_REQUEST_ALLOW_DATA, &on, sizeof(on)) && has_networks(2, 0));

    check("causes", convert_cause(75) == 27 && convert_cause(77) == 29 &&
                    convert_cause(106) == 8 && convert_cause(1) == PDP_FAIL_ERROR_UNSPECIFIED);
    c = new_connection(0);
    check("unknown address", c && !read_addresses(c, &unknown));
    check("addresses", c && read_addresses(c, &both) &&
                       !strcmp(c->addresses, "10.1.2.3 fe80::102:304:506:708") &&
                       !strcmp(c->gateways, "10.1.2.1 fe80::102:304:506:708"));
    add_server(c->servers, sizeof(c->servers), AF_INET, &none, &server);
    add_server(c->servers, sizeof(c->servers), AF_INET, &none, &none);
    add_server(c->servers, sizeof(c->servers), AF_INET, &server, &none);
    check("name servers", !strcmp(c->servers, "10.0.0.53 10.0.0.53"));
    c->active = interface_up(c);
    check("interface", c->active);
    snprintf(command, sizeof(command), "ip addr show %s", c->name);
    fflush(stdout);
    system(command);
    check("in the list", ask(RIL_REQUEST_DATA_CALL_LIST, NULL, 0) &&
                         result_size == sizeof(RIL_Data_Call_Response_v11));
    GPRSDeactInd ended = { .cid = 8, .cause = 36 };
    first_event = 0;
    on_modem_notification(0, 0x621, 0, &ended);
    check("the network ends it", first_event == RIL_UNSOL_DATA_CALL_LIST_CHANGED &&
                                 !connections[0].used);
    system(command);
}

static struct command make_command(const char *text)
{
    struct command command;
    memset(&command, 0, sizeof(command));
    command.size = read_hex(text, command.data, sizeof(command.data));
    return command;
}

/* Nothing is sent to the SIM card */
static void test_toolkit(void)
{
    static const char display[] = "D0108103012180820281028D05044F70656E";
    static const char call[] = "D01181030110008202818386069121436587F9";
    static const char changed[] = "D0128103010101820281829207013F007F206F07";
    struct command command;
    struct field details;
    char number[NUMBER_MAX];
    ProactiveCmdData message;

    command = make_command(display);
    check("a command", read_details(&command, &details) && details.data[1] == 0x21);
    struct reply r = make_reply(&details, RESULT_GOOD, NOTHING_MORE);
    check("its answer", r.size == 12 &&
                        !memcmp(r.data, "\x81\x03\x01\x21\x80\x82\x02\x82\x81\x83\x01\x00", 12));
    command.size--;
    check("too short", !read_details(&command, &details));

    memset(&message, 0, sizeof(message));
    message.data_len = read_hex(display, message.data, sizeof(message.data));
    first_event = 0;
    on_modem_notification(0, 0x2694, 0, &message);
    check("it waits", !first_event);
    check("Android is ready", ask(RIL_REQUEST_REPORT_STK_SERVICE_IS_RUNNING, NULL, 0));
    check("it comes", first_event == RIL_UNSOL_STK_PROACTIVE_COMMAND);
    first_event = 0;
    on_modem_notification(0, 0x812, 0, NULL);
    check("the end", first_event == RIL_UNSOL_STK_SESSION_END);

    command = make_command(call);
    check("number", read_number(&command, number, sizeof(number)) &&
                    !strcmp(number, "+123456789"));
    command = make_command(changed);
    check("changed file", get_file(&command) == 0x6f07);
    check("bad envelope", !ask(RIL_REQUEST_STK_SEND_ENVELOPE_COMMAND, "D3x", 3) &&
                          error == RIL_E_INVALID_ARGUMENTS);
    check("bad response", !ask(RIL_REQUEST_STK_SEND_TERMINAL_RESPONSE, "", 0) &&
                          error == RIL_E_INVALID_ARGUMENTS);
    int yes = 1;
    check("no call wanted", !ask(RIL_REQUEST_STK_HANDLE_CALL_SETUP_REQUESTED_FROM_SIM, &yes,
                                 sizeof(yes)));
}

/* Nothing is written: that needs the PIN2 */
static void test_fixed_numbers(void)
{
    static const char text[] = "4F70656EFFFF069121436587F9FFFFFFFFFFFFFF";
    static const char unicode[] = "8001200042FF069121436587F9FFFFFFFFFFFFFF";
    uint8_t data[DATA_MAX];
    struct entry e;
    RIL_SIM_IO_v6 io = { .command = COMMAND_UPDATE_RECORD, .fileid = FILE_FIXED_NUMBERS,
                         .path = "3F007F20", .p1 = 1, .p2 = 4, .p3 = 20, .data = (char *)text };
    int size = read_hex(text, data, sizeof(data));

    check("allowed number", read_entry(&e, data, size) && !strcmp(e.number, "+123456789") &&
                            e.type == 0x91 && !e.coding && e.name_size == 4 &&
                            !memcmp(e.name, "Open", 4));
    size = read_hex(unicode, data, sizeof(data));
    check("other letters", read_entry(&e, data, size) && e.coding == NAME_UCS2 &&
                           e.name_size == 4 && !memcmp(e.name, "\x01\x20\x00\x42", 4));
    memset(data, 0xff, sizeof(data));
    check("deleted", read_entry(&e, data, 20) && !e.number[0] && !e.name_size);
    data[6] = 12;
    check("too long", !read_entry(&e, data, 20));
    check("no PIN2", !ask(RIL_REQUEST_SIM_IO, &io, sizeof(io)) && error == RIL_E_SIM_PIN2);
}

/* This side is the GPS program */
static void test_gps(void)
{
    static const char directory[] = "/data/local/tmp/ril_gps";
    static const int wanted[] = { MESSAGE_CLOCK_WANTED, MESSAGE_CLOCK_NOT_WANTED,
                                  MESSAGE_CELLS_WANTED };
    struct header h = { sizeof(h), MARK_NUMBER, 0, MARK_NUMBER, 0, sizeof(int32_t), 0, 0 };
    int32_t reply[9];

    mkdir(directory, 0700);
    start_gps(directory);
    int in = open_pipe(directory, ".rild.to_server", O_RDONLY);
    int out = open_pipe(directory, ".rild.to_client", O_WRONLY);
    for (int i = 0; i < 3; i++) {
        h.type = wanted[i];
        write(out, &h, sizeof(h));
        bool ok = read_all(in, reply, sizeof(reply));
        printf("  answer %d: %d\n", reply[4], reply[8]);
        check("GPS", ok && reply[0] == sizeof(reply) && reply[7] == 4 &&
                     reply[4] == (i == 2 ? MESSAGE_CELLS : MESSAGE_CLOCK_STATE));
    }
    check("clock off", clock_device < 0);
    set_clock(true);
    check("clock device", clock_device >= 0);
    set_clock(false);
    close(out);
    close(in);
    unlink("/data/local/tmp/ril_gps/.rild.to_server");
    unlink("/data/local/tmp/ril_gps/.rild.to_client");
    rmdir(directory);
}

static void test_networks(void)
{
    int number = 2, off = 0;

    check("TTY mode", ask(RIL_REQUEST_QUERY_TTY_MODE, NULL, 0) && !*(int *)result);
    check("TTY on", ask(RIL_REQUEST_SET_TTY_MODE, &number, sizeof(number)) &&
                    ask(RIL_REQUEST_QUERY_TTY_MODE, NULL, 0) && *(int *)result == 2);
    check("TTY off", ask(RIL_REQUEST_SET_TTY_MODE, &off, sizeof(off)) &&
                     ask(RIL_REQUEST_QUERY_TTY_MODE, NULL, 0) && !*(int *)result);
    check("bad number", !ask(RIL_REQUEST_SET_NETWORK_SELECTION_MANUAL, "50x01", 5) &&
                        error == RIL_E_INVALID_ARGUMENTS);
    if (!has_data_network(0))
        check("no cells", !ask(RIL_REQUEST_GET_NEIGHBORING_CELL_IDS, NULL, 0) &&
                          error == RIL_E_OP_NOT_ALLOWED_BEFORE_REG_TO_NW);
    /* without any network the modem says that it failed */
    bool found = ask(RIL_REQUEST_QUERY_AVAILABLE_NETWORKS, NULL, 0);
    printf("search: %s\n", found ? "networks above" : "nothing found");
    ask(RIL_REQUEST_SET_NETWORK_SELECTION_AUTOMATIC, NULL, 0);
    printf("automatic: error %d\n", error);
}

static void test_memory(void)
{
    int available = 1;
    check("there is memory", ask(RIL_REQUEST_REPORT_SMS_MEMORY_STATUS, &available,
                                 sizeof(available)));
}

int main(void)
{
    static const struct RIL_Env env = {
        .OnRequestComplete = on_complete, .OnUnsolicitedResponse = on_event,
        .RequestTimedCallback = on_timed,
    };
    functions = open_RIL_Init(&env, 0, NULL);
    if (!functions) {
        printf("cannot start, is rild stopped?\n");
        return 1;
    }
    check("SIM status", ask(RIL_REQUEST_GET_SIM_STATUS, NULL, 0));
    test_messages();
    test_center();
    test_memory();
    test_received();
    test_calls();
    test_text();
    test_services();
    test_data();
    test_toolkit();
    test_fixed_numbers();
    test_gps();
    test_networks();
    test_cell_messages();
    printf("%d failures\n", failures);
    return failures != 0;
}
