/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Mobile data. Every connection has a number in the modem, and the kernel's
 * network interface for it is the one with the number minus 8.
 */
#define LOG_TAG "RIL"

#include <arpa/inet.h>
#include <errno.h>
#include <log/log.h>
#include <net/if.h>
#include <netutils/ifc.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include "modem.h"
#include "ril.h"

enum { CONNECTIONS_MAX = 3, FIRST_NUMBER = 8, MTU = 1500 };
enum { ADDRESS_SIZE = INET6_ADDRSTRLEN };
enum { APN_MAX = 100, LOGIN_MAX = 64 };

/* What the kernel needs to know for the interface, include/linux/broadcom/bcm_fuse_net_if.h */
enum { IOCTL_SET_SIM = 0x89f1 };

enum { ACTIVATION_TIMEOUT = 150, REASON_USER = 10 };
enum { RESPONSE_GOOD = 1 };

/* Ways to log in */
enum { LOGIN_CHAP = 0, LOGIN_PAP = 1, LOGIN_NONE = 2 };

/* TS 24.008 10.5.6.4 */
enum { ADDRESS_IPV4 = 0x21, ADDRESS_IPV6 = 0x57, ADDRESS_BOTH = 0x8d };

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct connection {
    bool used; /* also while it is made */
    bool active;
    bool ended; /* by the network, before it was active */
    int sim;
    char ipv4[ADDRESS_SIZE], ipv6[ADDRESS_SIZE];
    char name[8];
    char addresses[2 * ADDRESS_SIZE], servers[4 * ADDRESS_SIZE], gateways[2 * ADDRESS_SIZE];
} connections[CONNECTIONS_MAX];

/*
 * The network interface
 */

static bool set_interface(const struct connection *c, unsigned long request)
{
    int number = c->sim + 1;
    struct ifreq r;
    int s = socket(AF_INET, SOCK_DGRAM, 0);

    memset(&r, 0, sizeof(r));
    strlcpy(r.ifr_name, c->name, sizeof(r.ifr_name));
    if (request == SIOCSIFMTU)
        r.ifr_mtu = MTU;
    else
        r.ifr_data = (void *)&number;
    bool ok = s >= 0 && !ioctl(s, request, &r);
    if (!ok)
        ALOGE("%s: request %lx: %s", c->name, request, strerror(errno));
    if (s >= 0)
        close(s);
    return ok;
}

static bool interface_up(const struct connection *c)
{
    bool ok = set_interface(c, IOCTL_SET_SIM) && set_interface(c, SIOCSIFMTU);

    ifc_init();
    ok = ok && !ifc_up(c->name);
    if (ok && c->ipv4[0])
        ok = !ifc_set_addr(c->name, inet_addr(c->ipv4)) && !ifc_set_prefixLength(c->name, 24);
    ifc_close();
    if (ok && c->ipv6[0])
        ok = !ifc_add_address(c->name, c->ipv6, 64);
    if (!ok)
        ALOGE("%s: cannot be used: %s", c->name, strerror(errno));
    return ok;
}

static void interface_down(const struct connection *c)
{
    if (c->ipv6[0])
        ifc_del_address(c->name, c->ipv6, 64);
    ifc_init();
    if (c->ipv4[0])
        ifc_set_addr(c->name, 0);
    ifc_down(c->name);
    ifc_close();
}

/*
 * The list for Android
 */

static void fill_answer(RIL_Data_Call_Response_v11 *a, const struct connection *c)
{
    memset(a, 0, sizeof(*a));
    a->suggestedRetryTime = -1;
    a->cid = c - connections + FIRST_NUMBER;
    a->active = 2;
    a->type = c->ipv4[0] && c->ipv6[0] ? "IPV4V6" : c->ipv6[0] ? "IPV6" : "IP";
    a->ifname = (char *)c->name;
    a->addresses = (char *)c->addresses;
    a->dnses = (char *)c->servers;
    a->gateways = (char *)c->gateways;
    a->pcscf = "";
    a->mtu = MTU;
}

/* With the lock */
static int fill_list(int sim, RIL_Data_Call_Response_v11 *list)
{
    int count = 0;
    for (int i = 0; i < CONNECTIONS_MAX; i++) {
        if (connections[i].active && connections[i].sim == sim)
            fill_answer(&list[count++], &connections[i]);
    }
    return count;
}

static void send_list(int sim)
{
    RIL_Data_Call_Response_v11 list[CONNECTIONS_MAX];
    pthread_mutex_lock(&lock);
    int count = fill_list(sim, list);
    send_event(RIL_UNSOL_DATA_CALL_LIST_CHANGED, list, count * sizeof(list[0]), sim);
    pthread_mutex_unlock(&lock);
}

void get_connections(const struct request *request)
{
    RIL_Data_Call_Response_v11 list[CONNECTIONS_MAX];
    pthread_mutex_lock(&lock);
    int count = fill_list(request->sim, list);
    answer(request, RIL_E_SUCCESS, list, count * sizeof(list[0]));
    pthread_mutex_unlock(&lock);
}

/* With the lock. Returns whether Android knew it. */
static bool forget(struct connection *c)
{
    bool was_active = c->active;
    if (was_active)
        interface_down(c);
    memset(c, 0, sizeof(*c));
    return was_active;
}

/*
 * Making a connection
 */

static struct connection *new_connection(int sim)
{
    struct connection *c = NULL;
    pthread_mutex_lock(&lock);
    for (int i = 0; i < CONNECTIONS_MAX && !c; i++) {
        if (!connections[i].used) {
            c = &connections[i];
            memset(c, 0, sizeof(*c));
            c->used = true;
            c->sim = sim;
            snprintf(c->name, sizeof(c->name), "rmnet%d", i);
        }
    }
    pthread_mutex_unlock(&lock);
    return c;
}

/* The modem's result to a cause of TS 24.008 10.5.6.6, which Android has too */
static int convert_cause(int result)
{
    if (result >= 73 && result <= 94 && result != 84)
        return result - 48;
    return result == 106 ? PDP_FAIL_OPERATOR_BARRED :
           result == 103 ? PDP_FAIL_PROTOCOL_ERRORS : PDP_FAIL_ERROR_UNSPECIFIED;
}

static void add_word(char *list, size_t size, const char *word)
{
    if (word[0] && list[0])
        strlcat(list, " ", size);
    strlcat(list, word, size);
}

/* The first of the two that is not empty */
static void add_server(char *list, size_t size, int family, const PCHDNSAddr *a,
                       const PCHDNSAddr *b)
{
    static const PCHDNSAddr none;
    const PCHDNSAddr *address = memcmp(a, &none, sizeof(none)) ? a : b;
    char text[ADDRESS_SIZE] = "";
    if (address && memcmp(address, &none, sizeof(none)) &&
        inet_ntop(family, address, text, sizeof(text)))
        add_word(list, size, text);
}

static bool read_addresses(struct connection *c, const PCHPDPAddressIE *address)
{
    const uint8_t *data = &address->data[3];
    int type = address->data[2];
    uint8_t ipv6[16] = { 0xfe, 0x80 }; /* only its second half matters, TS 23.060 9.2.1.1 */

    if (type != ADDRESS_IPV4 && type != ADDRESS_IPV6 && type != ADDRESS_BOTH) {
        ALOGE("sim %d: unknown type of address %x", c->sim, type);
        return false;
    }
    if (type != ADDRESS_IPV6) {
        inet_ntop(AF_INET, data, c->ipv4, sizeof(c->ipv4));
        snprintf(c->gateways, sizeof(c->gateways), "%d.%d.%d.1", data[0], data[1], data[2]);
        data += 4;
    }
    if (type != ADDRESS_IPV4) {
        memcpy(&ipv6[8], &data[8], 8);
        inet_ntop(AF_INET6, ipv6, c->ipv6, sizeof(c->ipv6));
        add_word(c->gateways, sizeof(c->gateways), c->ipv6);
    }
    add_word(c->addresses, sizeof(c->addresses), c->ipv4);
    add_word(c->addresses, sizeof(c->addresses), c->ipv6);
    return true;
}

static void read_servers(struct connection *c, int number)
{
    struct modem_question q;
    const PCHDecodedProtConfig *config;
    if (MODEM_ASK(&q, c->sim, 0x4383, PchExApi_GetDecodedProtConfig, number) &&
        (config = q.data)) {
        if (c->ipv4[0]) {
            add_server(c->servers, sizeof(c->servers), AF_INET, &config->pchdnsAddr_14,
                       &config->pchdnsAddr_28);
            add_server(c->servers, sizeof(c->servers), AF_INET, &config->pchdnsAddr_3c,
                       &config->pchdnsAddr_50);
        }
        if (c->ipv6[0]) {
            add_server(c->servers, sizeof(c->servers), AF_INET6, &config->pchdnsAddr_64, NULL);
            add_server(c->servers, sizeof(c->servers), AF_INET6, &config->pchdnsAddr_78, NULL);
        }
    }
    modem_end(&q);
}

struct settings {
    const char *apn, *user, *password, *type;
    int login;
};

/* Returns 0, or a cause */
static int make_connection(struct connection *c, const struct settings *s)
{
    int number = c - connections + FIRST_NUMBER, cause = PDP_FAIL_ERROR_UNSPECIFIED;
    const PDP_SendPDPActivateReq_Rsp *result;
    struct modem_question q;
    PCHProtConfig options;

    if (!TELL(c->sim, 0x432f, PdpApi_SetPDPContext, number, s->apn[0] ? 3 : 2,
              (const uint8_t *)s->type, (const uint8_t *)s->apn, (const uint8_t *)"", 0, 0))
        return cause;
    bool ok = MODEM_ASK(&q, c->sim, 0x4385, PchExApi_BuildIpConfigOptions, s->user, s->password,
                        s->login) && q.data;
    if (ok)
        options = ((const PchExApi_BuildIpConfigOptions_Rsp *)q.data)->pchProtConfig;
    modem_end(&q);
    if (!ok)
        return cause;

    modem_begin(&q, c->sim, 0x631);
    q.timeout = ACTIVATION_TIMEOUT;
    CAPI2_PchExApi_SendPDPActivateReq(&q.client, number, REASON_USER, &options);
    ok = modem_wait(&q) && (result = q.data);
    bool late = !q.done;
    if (ok && (result->result || result->pchResponseType != RESPONSE_GOOD)) {
        ALOGE("sim %d: no connection, result %d, response %d", c->sim, result->result,
              result->pchResponseType);
        cause = convert_cause(result->result);
        ok = false;
    } else if (ok) {
        ok = read_addresses(c, &result->pchpdpActivatedContext.pchpdpAddressIE);
        late = !ok; /* it must end again */
    }
    modem_end(&q);
    if (ok) {
        read_servers(c, number);
        pthread_mutex_lock(&lock);
        ok = interface_up(c);
        if (!ok)
            interface_down(c);
        pthread_mutex_unlock(&lock);
        late = !ok;
    }
    if (late)
        MODEM_START(c->sim, PchExApi_SendPDPDeactivateReq, number);
    return ok ? 0 : cause;
}

static const char *get_text(const struct request *request, size_t i)
{
    const char *text = i < request->size / sizeof(char *) ?
                           ((const char *const *)request->data)[i] : NULL;
    return text ? text : "";
}

/* Technology, profile, APN, user, password, login, type */
void connect_data(const struct request *request)
{
    const char *type = get_text(request, 6);
    int login = atoi(get_text(request, 5)); /* bits: 1 PAP, 2 CHAP */
    struct settings s = {
        .apn = get_text(request, 2),
        .user = get_text(request, 3),
        .password = get_text(request, 4),
        /* the modem wants these letters */
        .type = !strcmp(type, "IPV4V6") ? "IPv4v6" : !strcmp(type, "IPV6") ? "IPV6" : "IP",
        .login = login == 2 ? LOGIN_CHAP : login ? LOGIN_PAP : LOGIN_NONE,
    };
    RIL_Data_Call_Response_v11 a = { .suggestedRetryTime = -1, .cid = -1, .type = "",
                                     .ifname = "", .addresses = "", .dnses = "",
                                     .gateways = "", .pcscf = "" };
    if (s.login == LOGIN_NONE)
        s.user = s.password = "";
    if (strlen(s.apn) > APN_MAX || strlen(s.user) > LOGIN_MAX || strlen(s.password) > LOGIN_MAX) {
        answer(request, RIL_E_INVALID_ARGUMENTS, NULL, 0);
        return;
    }
    if (!has_data_network(request->sim)) {
        answer(request, RIL_E_OP_NOT_ALLOWED_BEFORE_REG_TO_NW, NULL, 0);
        return;
    }
    struct connection *c = new_connection(request->sim);
    if (!c) {
        a.status = PDP_FAIL_INSUFFICIENT_RESOURCES;
        answer(request, RIL_E_SUCCESS, &a, sizeof(a));
        return;
    }
    a.status = make_connection(c, &s);

    pthread_mutex_lock(&lock);
    if (!a.status && c->ended) {
        interface_down(c);
        a.status = PDP_FAIL_ERROR_UNSPECIFIED;
    }
    if (a.status) {
        memset(c, 0, sizeof(*c));
    } else {
        c->active = true;
        fill_answer(&a, c);
        ALOGI("sim %d: connected, %s", c->sim, c->name);
    }
    answer(request, RIL_E_SUCCESS, &a, sizeof(a));
    pthread_mutex_unlock(&lock);
}

/*
 * Ending it
 */

/* Its number, reason */
void disconnect_data(const struct request *request)
{
    int number = atoi(get_text(request, 0)), i = number - FIRST_NUMBER;
    struct modem_question q;
    bool known = false;

    pthread_mutex_lock(&lock);
    if (i >= 0 && i < CONNECTIONS_MAX)
        known = connections[i].active && connections[i].sim == request->sim;
    pthread_mutex_unlock(&lock);
    if (known) { /* else the network has already ended it */
        bool ok = MODEM_ASK(&q, request->sim, 0x632, PchExApi_SendPDPDeactivateReq, number);
        modem_end(&q);
        if (!ok)
            ALOGE("sim %d: the modem does not end connection %d", request->sim, number);
        pthread_mutex_lock(&lock);
        if (connections[i].active && connections[i].sim == request->sim)
            forget(&connections[i]);
        pthread_mutex_unlock(&lock);
    }
    answer(request, RIL_E_SUCCESS, NULL, 0);
}

void on_disconnected(int sim, const void *content)
{
    const GPRSDeactInd *message = content;
    int i = message ? message->cid - FIRST_NUMBER : -1;
    bool changed = false;

    if (i < 0 || i >= CONNECTIONS_MAX)
        return;
    pthread_mutex_lock(&lock);
    if (connections[i].active) {
        sim = connections[i].sim;
        changed = forget(&connections[i]);
    } else if (connections[i].used) {
        connections[i].ended = true;
    }
    pthread_mutex_unlock(&lock);
    ALOGI("sim %d: connection %d ended, cause %d", sim, message->cid, message->cause);
    if (changed)
        send_list(sim);
}

/* When the radio goes off, or the other SIM gets the data */
void forget_connections(int sim)
{
    bool changed = false;
    pthread_mutex_lock(&lock);
    for (int i = 0; i < CONNECTIONS_MAX; i++) {
        if (connections[i].active && connections[i].sim == sim)
            changed |= forget(&connections[i]);
    }
    pthread_mutex_unlock(&lock);
    if (changed)
        send_list(sim);
}

/* The network wants to start one, which Android does not know */
static void refuse_connection(const struct request *request)
{
    enum { NOT_SUPPORTED = 31 };
    const PDP_ActivateNWI_Ind *wanted = request->data;
    TELL(request->sim, 0x44e7, PdpApi_RejectNWIPDPActivation, &wanted->pchpdpAddress,
         NOT_SUPPORTED, &wanted->pchapn);
}

void on_connection_wanted(int sim, const void *content)
{
    if (content)
        run_later(sim, MAIN, refuse_connection, content, sizeof(PDP_ActivateNWI_Ind));
}
