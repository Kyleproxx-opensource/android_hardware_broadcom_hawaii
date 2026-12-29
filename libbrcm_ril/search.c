/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Search for networks and cells, and the choice of a network.
 */
#define LOG_TAG "RIL"

#include <log/log.h>
#include <stdio.h>
#include <string.h>

#include "modem.h"
#include "ril.h"

enum { SEARCH_TIMEOUT = 300, CELLS_TIMEOUT = 20 };

/* A search ends with the message 0x202 */
enum { NETWORKS_MAX = 30, NETWORK_FIELDS = 4, STATE_FIELD = 3 };

static const char *get_state(int type)
{
    static const char *const names[] = { "current", "available", "forbidden", "available" };
    return type >= 0 && type < 4 ? names[type] : "unknown";
}

struct found_network {
    char number[PLMN_TEXT_SIZE], long_name[NAME_TEXT_SIZE], short_name[NAME_TEXT_SIZE];
};

/* Long name, short name, number, state of every network. Returns how many. */
static int list_networks(const SEARCHED_PLMN_LIST *list, struct found_network *found,
                         const char *(*fields)[NETWORK_FIELDS])
{
    int count = 0, size = list->num_of_plmn > NETWORKS_MAX ? NETWORKS_MAX : list->num_of_plmn;
    for (int i = 0; i < size; i++) {
        const SEARCHED_PLMNId *network = &list->searched_PLMNId[i];
        const char *state = get_state(network->msNwType);
        struct found_network *f = &found[count];
        int same = 0;

        write_plmn(f->number, network->mcc, network->mnc);
        /* the same network with 2G and 3G comes twice */
        while (same < count && strcmp(found[same].number, f->number))
            same++;
        if (same < count) {
            if (!strcmp(state, "current"))
                fields[same][STATE_FIELD] = state;
            continue;
        }
        bool has_long = read_name(f->long_name, &network->msPlmnName_c.plmn_NAME_4);
        bool has_short = read_name(f->short_name, &network->msPlmnName_c.plmn_NAME_50);
        fields[count][0] = has_long ? f->long_name : f->number;
        fields[count][1] = has_short ? f->short_name : fields[count][0];
        fields[count][2] = f->number;
        fields[count][STATE_FIELD] = state;
        count++;
    }
    return count;
}

void search_networks(const struct request *request)
{
    struct found_network found[NETWORKS_MAX];
    const char *fields[NETWORKS_MAX][NETWORK_FIELDS];
    const SEARCHED_PLMN_LIST *list;
    struct modem_question q;

    modem_begin(&q, request->sim, 0x202);
    q.notification = true;
    q.timeout = SEARCH_TIMEOUT;
    CAPI2_NetRegApi_SearchAvailablePLMN(&q.client);
    if (modem_wait(&q) && (list = q.data) && !list->plmnCause) {
        int count = list_networks(list, found, fields);
        answer(request, RIL_E_SUCCESS, fields, count * sizeof(fields[0]));
    } else {
        if (q.done && q.data)
            ALOGE("sim %d: no search, cause %d", request->sim,
                  ((const SEARCHED_PLMN_LIST *)q.data)->plmnCause);
        answer(request, RIL_E_GENERIC_FAILURE, NULL, 0);
    }
    modem_end(&q);
}

/*
 * The choice
 */

enum { SELECT_AUTOMATICALLY = 0, SELECT_MANUALLY = 1 };
enum { FORMAT_NONE = 0, FORMAT_NUMBER = 2 };
enum { SELECTED_MAX = 1 }; /* the results up to it are good */

/* After a refused choice the modem must first forget it. Only for the NETWORK queue. */
static bool was_refused[SIM_COUNT_MAX];

static bool select_network(int sim, int mode, int format, const char *number)
{
    struct modem_question q, end;
    const uint8_t *is_sent;
    bool ok;

    /* the end can come before this one's answer is read */
    modem_begin(&end, sim, 0x205);
    end.notification = true;
    end.timeout = SEARCH_TIMEOUT;
    ok = MODEM_ASK(&q, sim, 0x402f, NetRegApi_PlmnSelect, 0, mode, format, number) &&
         (is_sent = q.data);
    bool wait = ok && *is_sent; /* else the network is already the wanted one */
    modem_end(&q);
    if (wait) {
        ok = modem_wait(&end) && end.data && *(const uint16_t *)end.data <= SELECTED_MAX;
        if (!ok && end.data)
            ALOGE("sim %d: network not selected, %d", sim, *(const uint16_t *)end.data);
    } else {
        modem_forget(&end);
    }
    modem_end(&end);
    return ok;
}

void select_automatically(const struct request *request)
{
    if (was_refused[request->sim]) {
        TELL_AND_WAIT(request->sim, 0x21a, NetRegApi_AbortPlmnSelect);
        was_refused[request->sim] = false;
    }
    bool ok = select_network(request->sim, SELECT_AUTOMATICALLY, FORMAT_NONE, "");
    answer(request, ok ? RIL_E_SUCCESS : RIL_E_GENERIC_FAILURE, NULL, 0);
}

/* The number of the network */
void select_manually(const struct request *request)
{
    const char *number = request->data;
    size_t length = number ? strlen(number) : 0;

    if ((length != 5 && length != 6) || strspn(number, "0123456789") != length) {
        answer(request, RIL_E_INVALID_ARGUMENTS, NULL, 0);
        return;
    }
    bool ok = select_network(request->sim, SELECT_MANUALLY, FORMAT_NUMBER, number);
    was_refused[request->sim] = !ok;
    answer(request, ok ? RIL_E_SUCCESS : RIL_E_ILLEGAL_SIM_OR_ME, NULL, 0);
}

/*
 * The cells near this one
 */

enum { CELLS_2G = 1, CELLS_3G = 2 }; /* what the phone uses */
enum { CELLS_MAX = 32, FREQUENCIES_MAX = 3, CELLS_LISTED = FREQUENCIES_MAX * CELLS_MAX };

struct cells {
    int count;
    RIL_NeighboringCell cells[CELLS_LISTED], *list[CELLS_LISTED];
    char numbers[CELLS_LISTED][9];
};

static void add_cell(struct cells *c, uint32_t number, int signal)
{
    if (c->count == CELLS_LISTED)
        return;
    snprintf(c->numbers[c->count], sizeof(c->numbers[0]), "%x", number);
    c->cells[c->count].cid = c->numbers[c->count];
    c->cells[c->count].rssi = signal;
    c->list[c->count] = &c->cells[c->count];
    c->count++;
}

static void read_cells(struct cells *c, const ServingCellInfo *info)
{
    const T_UE_LBS_PARAMS *p = &info->t_UE_LBS_PARAMS;
    c->count = 0;
    if (info->mRAT == CELLS_2G) {
        const T_LBS_GSM_Params *gsm = &p->t_LBS_GSM_Params;
        for (int i = 0; i < gsm->num_gsm_ncells && i < CELLS_MAX; i++) {
            const T_LBS_GSM_Cell *cell = &gsm->t_LBS_GSM_Cell_4a2[i];
            /* dBm + 110, TS 45.008 8.1.4; Android has (dBm + 113) / 2 */
            if (cell->cell_id && cell->rxlev <= 63)
                add_cell(c, (uint32_t)p->t_LBS_MM_Params.lac << 16 | cell->cell_id,
                         (cell->rxlev + 3) / 2);
        }
    } else if (info->mRAT == CELLS_3G) {
        const T_LBS_UMTS_Params *umts = &p->t_LBS_UMTS_Params;
        for (int i = 0; i < umts->num_umts_freq && i < FREQUENCIES_MAX; i++) {
            const T_LBS_UMTS_MeasFreq *frequency = &umts->t_LBS_UMTS_MeasFreq_18c[i];
            for (int j = 0; j < frequency->num_cell && j < CELLS_MAX; j++) {
                const T_LBS_UMTS_MeasCell *cell = &frequency->t_LBS_UMTS_MeasCell[j];
                /* the signal code power in dBm, TS 25.133 */
                if (cell->psc && cell->value_6 > -122 && cell->value_6 < -24)
                    add_cell(c, cell->psc, cell->value_6);
            }
        }
    }
}

void get_cells(const struct request *request)
{
    struct cells cells;
    struct modem_question q;

    if (!has_data_network(request->sim)) {
        answer(request, RIL_E_OP_NOT_ALLOWED_BEFORE_REG_TO_NW, NULL, 0);
        return;
    }
    modem_begin(&q, request->sim, 0x211);
    q.notification = true;
    q.timeout = CELLS_TIMEOUT;
    CAPI2_MsDbApi_SYS_EnableCellInfoMsg(&q.client, 1);
    bool ok = modem_wait(&q) && q.data;
    if (ok)
        read_cells(&cells, q.data);
    modem_end(&q);
    TELL(request->sim, 0x41cd, MsDbApi_SYS_EnableCellInfoMsg, 0);
    if (ok)
        answer(request, RIL_E_SUCCESS, cells.list, cells.count * sizeof(cells.list[0]));
    else
        answer(request, RIL_E_GENERIC_FAILURE, NULL, 0);
}
