/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Voice calls. Android asks for the list of calls whenever something changes.
 */
#define LOG_TAG "RIL"

#include <errno.h>
#include <log/log.h>
#include <pthread.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "modem.h"
#include "ril.h"

enum { CALLS_MAX = 16 };
enum { NO_CALL = 101 };
enum { BUSY_CALL_INDEX = 100 }; /* the list is just changing */

/* 2 to 7: data and video, the odd ones received */
enum { TYPE_MADE = 0, TYPE_RECEIVED = 1, TYPE_NONE = 8 };

enum {
    STATE_NEW = 0,
    STATE_DIALING = 1,
    STATE_ALERTING = 2,
    STATE_ACTIVE = 3,
    STATE_HELD = 4,
    STATE_WAITING = 5,
    STATE_CONNECTING = 6,
    STATE_ENDED = 8,
};

/* Results of actions, all others are errors */
enum {
    HOLD_GOOD = 363,
    RESUME_GOOD = 365,
    SWAP_GOOD = 367,
    SPLIT_GOOD = 369,
    JOIN_GOOD = 371,
    TRANSFER_GOOD = 373,
};

/* Beside those of the network, 3GPP TS 24.008 annex H */
enum { CAUSE_RADIO_FAILURE = 0x103 };

enum { ACTION_TIMEOUT = 30 };

/* A call that we make. When the radio connection fails, it is made again for a while. */
struct attempt {
    bool active; /* until it is connected or has ended */
    bool started; /* the modem has it in its list */
    bool failed; /* before that */
    bool waiting; /* for the next try */
    bool for_sim; /* until on_sim_call() is told */
    int call; /* NO_CALL: not known */
    time_t end; /* of trying again */
    char number[NUMBER_MAX];
    VoiceCallParam param;
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;

static struct state {
    struct attempt attempt;
    int last_cause;
    bool own_ringback; /* Android plays the tone */
    bool network_tone;
    int presentation[CALLS_MAX]; /* of the number of a received call */
} states[SIM_COUNT_MAX]; /* with the lock */

/* Only for the queue of the calls */
static int joined[SIM_COUNT_MAX] = { NO_CALL, NO_CALL }; /* one of the calls in the conference */
static bool ringing[SIM_COUNT_MAX];
static uint8_t last_tone;

static time_t now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec;
}

static void send_changed(int sim)
{
    send_event(RIL_UNSOL_RESPONSE_CALL_STATE_CHANGED, NULL, 0, sim);
}

/*
 * The list of calls
 */

struct call {
    int index; /* of the modem, from 0 */
    int type;
    RIL_CallState state;
};

static RIL_CallState convert_state(int state, bool received)
{
    switch (state) {
    case STATE_NEW:
        return received ? RIL_CALL_INCOMING : RIL_CALL_DIALING;
    case STATE_DIALING:
        return RIL_CALL_DIALING;
    case STATE_ACTIVE:
        return RIL_CALL_ACTIVE;
    case STATE_HELD:
        return RIL_CALL_HOLDING;
    case STATE_WAITING:
        return RIL_CALL_WAITING;
    }
    return received ? RIL_CALL_INCOMING : RIL_CALL_ALERTING;
}

/* Returns their number, -1: error */
static int get_indexes(int sim, uint8_t *indexes)
{
    for (int tries = 0; tries < 20; tries++) {
        struct modem_question q;
        const CcApi_GetAllCallIndex_Rsp *list;
        int count = -1;
        if (MODEM_ASK(&q, sim, 0x4229, CcApi_GetAllCallIndex) && (list = q.data) &&
            list->listSz <= CALLS_MAX) {
            count = list->listSz;
            memcpy(indexes, list->cCallIndexList.data, count);
        }
        modem_end(&q);
        if (count <= 0 || !memchr(indexes, BUSY_CALL_INDEX, count))
            return count;
        usleep(50000);
    }
    return -1;
}

static int get_type(int sim, int call)
{
    struct modem_question q;
    int type = TYPE_NONE;
    if (MODEM_ASK(&q, sim, 0x421f, CcApi_GetCallType, call) && q.data)
        type = ((const CcApi_GetCallType_Rsp *)q.data)->cCallType;
    modem_end(&q);
    return type;
}

int get_call_type(int sim, int call)
{
    int type = call >= 0 && call < NO_CALL ? get_type(sim, call) : TYPE_NONE;
    return type == TYPE_NONE ? -1 : type;
}

static int get_calls(int sim, struct call *calls)
{
    struct modem_question q;
    uint8_t indexes[CALLS_MAX];
    int count = get_indexes(sim, indexes), found = 0;
    const CcApi_GetAllCallStates_Rsp *list;
    int32_t all[CALLS_MAX];
    int state_count = 0;

    if (count <= 0)
        return count;
    if (MODEM_ASK(&q, sim, 0x4227, CcApi_GetAllCallStates) && (list = q.data)) {
        /* in the same order, but also those that have ended */
        for (int i = 0; i < list->listSz && i < CALLS_MAX; i++) {
            if (list->cCallStateList.values[i] != STATE_ENDED)
                all[state_count++] = list->cCallStateList.values[i];
        }
    }
    modem_end(&q);
    for (int i = 0; i < count && i < state_count; i++) {
        struct call *call = &calls[found];
        call->index = indexes[i];
        call->type = get_type(sim, call->index);
        if (call->type == TYPE_NONE) /* it has just ended */
            continue;
        call->state = convert_state(all[i], call->type & 1);
        found++;
    }
    return found;
}

/* The first call in this state, *count: how many there are, or NULL */
static int find_call(const struct call *calls, int total, RIL_CallState state, int *count)
{
    int first = NO_CALL, n = 0;
    for (int i = 0; i < total; i++) {
        if (calls[i].state == state && !n++)
            first = calls[i].index;
    }
    if (count)
        *count = n;
    return first;
}

/* The modem wants that call of a conference that was used to make it */
static int find_group(int sim, const struct call *calls, int total, RIL_CallState state)
{
    int count, first = find_call(calls, total, state, &count);
    for (int i = 0; i < total && count > 1; i++) {
        if (calls[i].state == state && calls[i].index == joined[sim])
            return joined[sim];
    }
    return first;
}

static void get_number(int sim, int call, char *number)
{
    struct modem_question q;
    number[0] = 0;
    if (MODEM_ASK(&q, sim, 0x4223, CcApi_GetCallNumber, call) && q.data) {
        memcpy(number, ((const CcApi_GetCallNumber_Rsp *)q.data)->data, NUMBER_MAX);
        number[NUMBER_MAX - 1] = 0;
    }
    modem_end(&q);
}

static bool is_in_conference(int sim, int call)
{
    struct modem_question q;
    bool result = MODEM_ASK(&q, sim, 0x44bf, CcApi_IsCurrentStateMpty, call) && q.data &&
                  ((const CcApi_IsCurrentStateMpty_Rsp *)q.data)->val == 1;
    modem_end(&q);
    return result;
}

/* Android then rings, see ro.telephony.call_ring.multiple */
static void ring(int sim, bool now_ringing)
{
    static const RIL_CDMA_SignalInfoRecord none;
    if (now_ringing && !ringing[sim])
        send_event(RIL_UNSOL_CALL_RING, &none, sizeof(none), sim);
    ringing[sim] = now_ringing;
}

void get_current_calls(const struct request *request)
{
    int sim = request->sim, count, answer_count = 0;
    struct call calls[CALLS_MAX];
    RIL_Call answers[CALLS_MAX], *pointers[CALLS_MAX];
    char numbers[CALLS_MAX][NUMBER_MAX];

    count = get_calls(sim, calls);
    if (count < 0) {
        answer(request, RIL_E_GENERIC_FAILURE, NULL, 0);
        return;
    }
    memset(answers, 0, sizeof(answers));
    for (int i = 0; i < count; i++) {
        RIL_Call *a = &answers[i];
        a->state = calls[i].state;
        a->index = calls[i].index + 1;
        a->isMT = calls[i].type & 1;
        a->isVoice = calls[i].type <= TYPE_RECEIVED;
        a->isMpty = is_in_conference(sim, calls[i].index);
        if (a->isMT && calls[i].index < CALLS_MAX) {
            pthread_mutex_lock(&lock);
            a->numberPresentation = states[sim].presentation[calls[i].index];
            pthread_mutex_unlock(&lock);
        }
        numbers[i][0] = 0;
        if (!a->numberPresentation)
            get_number(sim, calls[i].index, numbers[i]);
        a->namePresentation = 2; /* not known */
        answer_count++;
    }
    if (!count) {
        joined[sim] = NO_CALL;
        pthread_mutex_lock(&lock);
        const struct attempt *attempt = &states[sim].attempt;
        if (attempt->active && attempt->waiting) { /* not in the modem at the moment */
            answers[0].state = RIL_CALL_DIALING;
            answers[0].index = 1;
            answers[0].isVoice = 1;
            answers[0].namePresentation = 2;
            strcpy(numbers[0], attempt->number);
            answer_count = 1;
        }
        pthread_mutex_unlock(&lock);
    }
    for (int i = 0; i < answer_count; i++) {
        answers[i].number = numbers[i];
        answers[i].toa = numbers[i][0] == '+' ? 0x91 : numbers[i][0] ? 0x81 : 0;
        pointers[i] = &answers[i];
    }
    answer(request, RIL_E_SUCCESS, pointers, answer_count * sizeof(pointers[0]));
    ring(sim, find_call(calls, count, RIL_CALL_INCOMING, NULL) != NO_CALL);
}

/*
 * Making calls
 */

static bool is_dial_string(const char *number)
{
    size_t length = number ? strlen(number) : 0;
    return length && length < NUMBER_MAX && strspn(number, "0123456789*#+,;pPwW") == length;
}

static void make_call(int sim)
{
    pthread_mutex_lock(&lock);
    struct attempt attempt = states[sim].attempt;
    states[sim].attempt.waiting = false;
    states[sim].attempt.call = NO_CALL;
    pthread_mutex_unlock(&lock);
    if (attempt.active)
        MODEM_START(sim, CcApi_MakeVoiceCall, (const uint8_t *)attempt.number, attempt.param);
}

/* Returns whether the modem has the call */
static bool start_call(int sim, const char *number, int clir, bool for_sim)
{
    struct attempt attempt;
    bool emergency = is_emergency_number(sim, number);

    memset(&attempt, 0, sizeof(attempt));
    attempt.active = true;
    attempt.for_sim = for_sim;
    attempt.call = NO_CALL;
    attempt.end = now() + (emergency ? 60 : 30);
    strcpy(attempt.number, number);
    attempt.param.isEmergency = emergency;
    attempt.param.isFdnChkSkipped = emergency;
    attempt.param.clirMode = clir;
    attempt.param.cugInfo.cug_index = 0xffff; /* none */
    ALOGI("sim %d: dial%s", sim, emergency ? ", emergency" : "");

    struct timespec end;
    clock_gettime(CLOCK_REALTIME, &end);
    end.tv_sec += 15;
    pthread_mutex_lock(&lock);
    struct state *state = &states[sim];
    state->attempt = attempt;
    state->last_cause = 0;
    state->own_ringback = state->network_tone = false;
    pthread_mutex_unlock(&lock);
    make_call(sim);

    int error = 0;
    pthread_mutex_lock(&lock);
    while (!state->attempt.started && !state->attempt.failed && error != ETIMEDOUT)
        error = pthread_cond_timedwait(&changed, &lock, &end);
    bool failed = state->attempt.failed;
    pthread_mutex_unlock(&lock);
    if (error)
        ALOGE("sim %d: the modem does not say whether it dials", sim);
    return !failed;
}

void dial(const struct request *request)
{
    const RIL_Dial *call = request->data;
    int sim = request->sim;

    if (!is_dial_string(call->address)) {
        pthread_mutex_lock(&lock);
        states[sim].last_cause = CALL_FAIL_INVALID_NUMBER_FORMAT;
        pthread_mutex_unlock(&lock);
        answer(request, RIL_E_INVALID_ARGUMENTS, NULL, 0);
        return;
    }
    /* When the answer is good, Android wants the call to be in the list */
    bool ok = start_call(sim, call->address, call->clir, false);
    answer(request, ok ? RIL_E_SUCCESS : RIL_E_GENERIC_FAILURE, NULL, 0);
}

/* For a program on the SIM card. on_sim_call() gets the result. */
void make_sim_call(int sim, const char *number)
{
    if (is_dial_string(number))
        start_call(sim, number, 0, true);
    else
        on_sim_call(sim, false, -1);
}

/* With the lock. Whether that call was the one of the SIM. */
static bool end_sim_call(struct state *state)
{
    bool for_sim = state->attempt.for_sim;
    state->attempt.for_sim = false;
    return for_sim;
}

/* The job for the next try */
static void dial_again(const struct request *request)
{
    sleep(1);
    ALOGI("sim %d: dial again", request->sim);
    make_call(request->sim);
}

/* Between two tries there is only this to end */
static bool stop_dialing(int sim)
{
    pthread_mutex_lock(&lock);
    struct state *state = &states[sim];
    bool waiting = state->attempt.active && state->attempt.waiting;
    state->attempt.active = false; /* and no other try when it ends now */
    if (waiting) {
        state->attempt.waiting = false;
        state->last_cause = CALL_FAIL_NORMAL;
    }
    bool for_sim = waiting && end_sim_call(state);
    pthread_mutex_unlock(&lock);
    if (for_sim)
        on_sim_call(sim, false, -1);
    if (waiting)
        send_changed(sim);
    return waiting;
}

void get_last_call_cause(const struct request *request)
{
    pthread_mutex_lock(&lock);
    int cause = states[request->sim].last_cause;
    pthread_mutex_unlock(&lock);
    answer_number(request, cause ? cause : CALL_FAIL_ERROR_UNSPECIFIED);
}

/*
 * What to do with calls
 */

/* An action whose first answer, whatever it is, tells that it is done */
#define DO_CALL(sim, function, ...) ({ \
    struct modem_question q_; \
    modem_begin(&q_, sim, MODEM_ANY); \
    q_.timeout = ACTION_TIMEOUT; \
    CAPI2_##function(&q_.client, ##__VA_ARGS__); \
    bool ok_ = modem_wait(&q_); \
    if (q_.done) /* others need to know this too */ \
        on_modem_notification(sim, q_.answer, q_.result, q_.data); \
    modem_end(&q_); \
    ok_; \
})

/* One that has a result */
#define CHANGE_CALL(sim, good, function, ...) ({ \
    struct modem_question q_; \
    const VoiceCallActionMsg *m_; \
    modem_begin(&q_, sim, 0x303); \
    q_.timeout = ACTION_TIMEOUT; \
    CAPI2_##function(&q_.client, ##__VA_ARGS__); \
    bool ok_ = modem_wait(&q_) && (m_ = q_.data) && (!m_->result || m_->result == good); \
    modem_end(&q_); \
    if (!ok_) \
        ALOGE("sim %d: %s failed", sim, #function); \
    ok_; \
})

static void answer_done(const struct request *request, bool ok)
{
    answer(request, ok ? RIL_E_SUCCESS : RIL_E_GENERIC_FAILURE, NULL, 0);
    send_changed(request->sim);
}

void answer_call(const struct request *request)
{
    struct call calls[CALLS_MAX];
    int count = get_calls(request->sim, calls);
    int call = find_call(calls, count, RIL_CALL_INCOMING, NULL);
    answer_done(request, call != NO_CALL && DO_CALL(request->sim, CcApi_AcceptVoiceCall, call));
}

void hang_up(const struct request *request)
{
    int call = *(const int *)request->data - 1;
    answer_done(request, stop_dialing(request->sim) ||
                         (call >= 0 && call < NO_CALL &&
                          DO_CALL(request->sim, CcApi_EndCall, call)));
}

static bool end_calls(int sim, const struct call *calls, int total, RIL_CallState state)
{
    int count, call = find_call(calls, total, state, &count);
    return call != NO_CALL && (count > 1 ? DO_CALL(sim, CcApi_EndMPTYCalls) :
                                           DO_CALL(sim, CcApi_EndCall, call));
}

void hang_up_waiting_or_held(const struct request *request)
{
    static const RIL_CallState order[] = { RIL_CALL_WAITING, RIL_CALL_INCOMING, RIL_CALL_HOLDING };
    struct call calls[CALLS_MAX];
    int count = get_calls(request->sim, calls);
    bool ok = false;

    for (int i = 0; i < 3 && !ok; i++) {
        if (find_call(calls, count, order[i], NULL) != NO_CALL) {
            ok = end_calls(request->sim, calls, count, order[i]);
            break;
        }
    }
    answer_done(request, ok);
}

void hang_up_active_and_resume(const struct request *request)
{
    static const RIL_CallState order[] = { RIL_CALL_ACTIVE, RIL_CALL_ALERTING, RIL_CALL_DIALING };
    struct call calls[CALLS_MAX];
    int sim = request->sim;
    stop_dialing(sim);
    int count = get_calls(sim, calls);
    bool ok = true;

    for (int i = 0; i < 3; i++) {
        if (find_call(calls, count, order[i], NULL) != NO_CALL) {
            ok = end_calls(sim, calls, count, order[i]);
            break;
        }
    }
    int waiting = find_call(calls, count, RIL_CALL_WAITING, NULL);
    int held = find_group(sim, calls, count, RIL_CALL_HOLDING);
    if (ok && waiting != NO_CALL)
        ok = DO_CALL(sim, CcApi_AcceptVoiceCall, waiting);
    else if (ok && held != NO_CALL)
        ok = CHANGE_CALL(sim, RESUME_GOOD, CcApi_RetrieveCall, held);
    answer_done(request, ok);
}

void switch_calls(const struct request *request)
{
    struct call calls[CALLS_MAX];
    int sim = request->sim, count = get_calls(sim, calls);
    int active = find_group(sim, calls, count, RIL_CALL_ACTIVE);
    int held = find_group(sim, calls, count, RIL_CALL_HOLDING);
    bool waiting = find_call(calls, count, RIL_CALL_WAITING, NULL) != NO_CALL;
    bool ok = false;

    if (active != NO_CALL && held != NO_CALL)
        ok = CHANGE_CALL(sim, SWAP_GOOD, CcApi_SwapCall, held);
    else if (active != NO_CALL)
        ok = CHANGE_CALL(sim, HOLD_GOOD, CcApi_HoldCall, active) &&
             (!waiting || DO_CALL(sim, CcApi_AcceptWaitingCall));
    else if (waiting)
        ok = DO_CALL(sim, CcApi_AcceptWaitingCall);
    else if (held != NO_CALL)
        ok = CHANGE_CALL(sim, RESUME_GOOD, CcApi_RetrieveCall, held);
    answer_done(request, ok);
}

/* Before a new call: holds or ends the others. Returns false if there are some
 * and neither is wanted, or it is not possible. */
bool make_room(int sim, bool hold, bool end)
{
    struct call calls[CALLS_MAX];
    int count = get_calls(sim, calls);
    bool ok = count >= 0;

    if (count <= 0)
        return ok;
    if (end) {
        for (int i = 0; i < count; i++)
            ok &= DO_CALL(sim, CcApi_EndCall, calls[i].index);
        return ok;
    }
    int active = find_group(sim, calls, count, RIL_CALL_ACTIVE), active_count, held_count;
    find_call(calls, count, RIL_CALL_ACTIVE, &active_count);
    find_call(calls, count, RIL_CALL_HOLDING, &held_count);
    if (!hold || active_count + held_count != count || (active_count && held_count))
        return false; /* also when one is not connected yet */
    return !active_count || CHANGE_CALL(sim, HOLD_GOOD, CcApi_HoldCall, active);
}

void join_calls(const struct request *request)
{
    struct call calls[CALLS_MAX];
    int sim = request->sim, count = get_calls(sim, calls);
    int active = find_group(sim, calls, count, RIL_CALL_ACTIVE);
    bool ok = active != NO_CALL && CHANGE_CALL(sim, JOIN_GOOD, CcApi_JoinCall, active);
    if (ok)
        joined[sim] = active;
    answer_done(request, ok);
}

void split_call(const struct request *request)
{
    int call = *(const int *)request->data - 1;
    answer_done(request, call >= 0 && call < NO_CALL &&
                         CHANGE_CALL(request->sim, SPLIT_GOOD, CcApi_SplitCall, call));
}

/* The other two then talk without us */
void transfer_calls(const struct request *request)
{
    struct call calls[CALLS_MAX];
    int sim = request->sim, count = get_calls(sim, calls);
    int call = find_group(sim, calls, count, RIL_CALL_ACTIVE);
    if (call == NO_CALL)
        call = find_group(sim, calls, count, RIL_CALL_HOLDING);
    answer_done(request, call != NO_CALL &&
                         CHANGE_CALL(sim, TRANSFER_GOOD, CcApi_TransferCall, call));
}

void reject_call(const struct request *request)
{
    struct call calls[CALLS_MAX];
    int sim = request->sim, count = get_calls(sim, calls);
    int call = find_call(calls, count, RIL_CALL_INCOMING, NULL);
    if (call == NO_CALL)
        call = find_call(calls, count, RIL_CALL_WAITING, NULL);
    answer_done(request, call != NO_CALL && DO_CALL(sim, CcApi_EndCall, call));
}

/*
 * Keys during a call
 */

/* The active call, or one that is not answered yet but may play a message */
static int get_tone_call(int sim)
{
    struct call calls[CALLS_MAX];
    int count = get_calls(sim, calls);
    int call = find_group(sim, calls, count, RIL_CALL_ACTIVE);
    return call != NO_CALL ? call : find_call(calls, count, RIL_CALL_ALERTING, NULL);
}

static bool set_tone(const struct request *request, ApiDtmf *tone)
{
    const char *key = request->data;
    int call = get_tone_call(request->sim);

    memset(tone, 0, sizeof(*tone));
    if (call == NO_CALL)
        return false;
    tone->callIndex = call;
    if (key) {
        if (!*key || !strchr("0123456789*#ABCDabcd", *key))
            return false;
        last_tone = *key;
    }
    tone->dtmfTone = last_tone;
    return true;
}

static void answer_ok(const struct request *request, bool ok)
{
    answer(request, ok ? RIL_E_SUCCESS : RIL_E_GENERIC_FAILURE, NULL, 0);
}

void send_tone(const struct request *request)
{
    ApiDtmf tone;
    bool ok = set_tone(request, &tone);
    tone.value = 100; /* ms */
    answer_ok(request, ok && TELL(request->sim, 0x426f, CcApi_SetDtmfToneTimer, tone.callIndex, 0,
                                  300) &&
                       TELL(request->sim, 0x4269, CcApi_SendDtmfTone, &tone));
}

void start_tone(const struct request *request)
{
    ApiDtmf tone;
    answer_ok(request, set_tone(request, &tone) &&
                       TELL(request->sim, 0x4271, CcApi_ResetDtmfToneTimer, tone.callIndex, 0) &&
                       TELL(request->sim, 0x4269, CcApi_SendDtmfTone, &tone));
}

void stop_tone(const struct request *request)
{
    struct request r = *request;
    ApiDtmf tone;
    r.data = NULL;
    answer_ok(request, set_tone(&r, &tone) &&
                       TELL(request->sim, 0x426b, CcApi_StopDtmfTone, &tone));
}

/* The audio driver does it; here is only what Android asked for */
static int mute;

void set_mute(const struct request *request)
{
    mute = *(const int *)request->data != 0;
    answer_ok(request, true);
}

void get_mute(const struct request *request)
{
    answer_number(request, mute);
}

/*
 * What the modem tells
 */

/* With the lock. Returns whether Android needs to know. */
static bool set_ringback(struct state *state, bool on)
{
    bool is_new = state->own_ringback != on;
    state->own_ringback = on;
    return is_new;
}

static void send_ringback(int sim, int on)
{
    send_event(RIL_UNSOL_RINGBACK_TONE, &on, sizeof(on), sim);
}

/* CallReceiveMsg and VoiceCallWaitingMsg start with the same fields */
void on_incoming_call(int sim, const void *content)
{
    const VoiceCallWaitingMsg *call = content;
    if (call && call->callIndex < CALLS_MAX) {
        const CallingParty *caller = &call->callingParty;
        pthread_mutex_lock(&lock);
        states[sim].presentation[call->callIndex] =
            caller->c_num ? 0 : caller->presentationInd == 1 ? 1 : 2;
        pthread_mutex_unlock(&lock);
    }
    send_changed(sim);
}

void on_call_connected(int sim, const void *content)
{
    const VoiceCallConnectMsg *call = content;
    pthread_mutex_lock(&lock);
    struct state *state = &states[sim];
    bool for_sim = false;
    if (call && (state->attempt.call == NO_CALL || state->attempt.call == call->callIndex)) {
        for_sim = end_sim_call(state);
        state->attempt.active = false;
        state->attempt.started = true;
        pthread_cond_signal(&changed);
    }
    bool stop = set_ringback(state, false);
    pthread_mutex_unlock(&lock);
    if (stop)
        send_ringback(sim, 0);
    if (for_sim)
        on_sim_call(sim, true, -1);
    send_changed(sim);
}

/* 3GPP TS 24.008 10.5.4.21: the network plays tones or messages itself */
static bool has_network_tone(int progress)
{
    return (progress >= 1 && progress <= 3) || (progress >= 6 && progress <= 20) ||
           progress == 32;
}

void on_call_progress(int sim, const void *content)
{
    const VoiceCallPreConnectMsg *call = content;
    bool stop = false;
    if (call && has_network_tone(call->progressInd)) {
        pthread_mutex_lock(&lock);
        states[sim].network_tone = true;
        stop = set_ringback(&states[sim], false);
        pthread_mutex_unlock(&lock);
    }
    if (stop)
        send_ringback(sim, 0);
    send_changed(sim);
}

void on_call_status(int sim, const void *content)
{
    const CallStatusMsg *call = content;
    bool start = false;

    if (!call)
        return;
    if (call->cCallType == TYPE_MADE && call->cCallState != STATE_ENDED) {
        pthread_mutex_lock(&lock);
        struct state *state = &states[sim];
        bool is_new = call->cCallState <= STATE_ALERTING || call->cCallState == STATE_CONNECTING;
        if (state->attempt.active && !state->attempt.waiting && is_new) {
            state->attempt.started = true;
            state->attempt.call = call->callIndex;
            pthread_cond_signal(&changed);
        }
        if (call->cCallState == STATE_CONNECTING && !state->network_tone &&
            !has_network_tone(call->progressInd))
            start = set_ringback(state, true);
        pthread_mutex_unlock(&lock);
    }
    if (start)
        send_ringback(sim, 1);
    if (call->cCallState != STATE_ENDED) /* that comes in on_call_end() too */
        send_changed(sim);
}

static int convert_cause(int cause)
{
    if (cause == 8)
        return CALL_FAIL_CALL_BARRED;
    if (cause == 42)
        return CALL_FAIL_CONGESTION;
    return cause > 0 && cause <= 127 ? cause : CALL_FAIL_ERROR_UNSPECIFIED;
}

/* Why the modem did not even start */
static int convert_result(int result)
{
    switch (result) {
    case 0:
    case 353:
        return CALL_FAIL_NORMAL;
    case 352:
        return CALL_FAIL_FDN_BLOCKED;
    case 380:
        return CALL_FAIL_UNOBTAINABLE_NUMBER;
    }
    return CALL_FAIL_ERROR_UNSPECIFIED;
}

void on_call_end(int sim, int result, const void *content)
{
    const VoiceCallReleaseMsg *call = content;
    bool again = false;

    pthread_mutex_lock(&lock);
    struct state *state = &states[sim];
    struct attempt *attempt = &state->attempt;
    bool was_attempt = attempt->active, for_sim = false;
    if (attempt->active &&
        (!call || attempt->call == NO_CALL || attempt->call == call->callIndex)) {
        again = call && call->cause == CAUSE_RADIO_FAILURE && now() < attempt->end;
        attempt->waiting = again;
        attempt->active = again;
        attempt->started |= again; /* get_current_calls() shows it */
        attempt->failed = !attempt->started;
        pthread_cond_signal(&changed);
    }
    if (!again && (call ? attempt->call == NO_CALL || attempt->call == call->callIndex :
                          was_attempt))
        for_sim = end_sim_call(state);
    if (!again && (call || was_attempt)) /* else only an action has failed */
        state->last_cause = call ? convert_cause(call->cause) : convert_result(result);
    int cause = state->last_cause;
    bool stop = set_ringback(state, false);
    pthread_mutex_unlock(&lock);

    ALOGI("sim %d: call ended, result %d, cause %d (%d)", sim, result, call ? call->cause : -1,
          cause);
    if (stop)
        send_ringback(sim, 0);
    if (for_sim)
        on_sim_call(sim, false, call ? call->cause : -1);
    if (again)
        run_later(sim, CALLS, dial_again, NULL, 0);
    send_changed(sim);
}

/* The SIM card does not allow the call */
void on_call_refused(int sim)
{
    pthread_mutex_lock(&lock);
    struct state *state = &states[sim];
    if (state->attempt.active) {
        state->attempt.active = false;
        state->attempt.failed = !state->attempt.started;
        state->last_cause = CALL_FAIL_ERROR_UNSPECIFIED;
        pthread_cond_signal(&changed);
    }
    bool for_sim = end_sim_call(state);
    pthread_mutex_unlock(&lock);
    if (for_sim)
        on_sim_call(sim, false, -1);
    send_changed(sim);
}

/*
 * Text telephones for deaf people. The modem has Android's numbers.
 */

enum { CALL_ELEMENT_TTY = 8, TTY_MODE_MAX = 3 };

void set_tty_mode(const struct request *request)
{
    int mode = *(const int *)request->data;
    if (mode < 0 || mode > TTY_MODE_MAX) {
        answer(request, RIL_E_INVALID_ARGUMENTS, NULL, 0);
        return;
    }
    CcApi_ElementValue value = { .value_0x8 = mode };
    bool ok = TELL(request->sim, 0x46a5, CcApi_SetElement, CALL_ELEMENT_TTY, NULL, &value);
    answer(request, ok ? RIL_E_SUCCESS : RIL_E_GENERIC_FAILURE, NULL, 0);
}

void get_tty_mode(const struct request *request)
{
    struct modem_question q;
    const CcApi_GetElement_Rsp *element;
    if (MODEM_ASK(&q, request->sim, 0x46a7, CcApi_GetElement, CALL_ELEMENT_TTY, NULL) &&
        (element = q.data))
        answer_number(request, element->u.value_0x8);
    else
        answer(request, RIL_E_GENERIC_FAILURE, NULL, 0);
    modem_end(&q);
}
