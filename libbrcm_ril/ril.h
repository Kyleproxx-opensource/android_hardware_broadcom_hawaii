/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 */
#ifndef HAWAII_RIL_H
#define HAWAII_RIL_H

#include <stdbool.h>
#include <telephony/ril.h>

struct request {
    int number;
    const void *data; /* a copy; its type is in the table of ril.c */
    size_t size;
    RIL_Token token;
    int sim; /* 0 or 1 */
};

/* Every request gets exactly one answer */
void answer(const struct request *request, RIL_Errno error, const void *data, size_t size);
void answer_number(const struct request *request, int number);
void answer_text(const struct request *request, const char *text);
void send_event(int number, const void *data, size_t size, int sim);

typedef void (*request_handler)(const struct request *request);

/* device.c */
void get_baseband_version(const struct request *request);
void get_imei(const struct request *request);
void get_imeisv(const struct request *request);

/* pin.c */
RIL_Errno verify_pin2(int sim, const char *pin2);
void enter_pin(const struct request *request);
void enter_puk(const struct request *request);
void change_pin(const struct request *request);
void get_lock(const struct request *request);
void set_lock(const struct request *request);

/* radio.c */
void start_radio(void);
RIL_RadioState get_radio_state(int sim);
void set_radio_power(const struct request *request);

/* imei.c */
bool start_imei(int sim); /* false: the radio must stay off */

/* network.c */
void get_signal_strength(const struct request *request);
void get_registration(const struct request *request);
void get_selection_mode(const struct request *request);
void get_operator(const struct request *request);
void on_signal(int sim, const void *content);
void on_time(int sim, const void *content);
void on_registration(int sim, bool data, const void *content);
void on_3g_state(int sim, const void *content);

/* sim.c */
void get_sim_status(const struct request *request);
void get_imsi(const struct request *request);
void on_sim_detected(int sim, const void *content);
bool is_usim(int sim);
extern int isim_sockets[]; /* of each SIM, -1: none */

/* sim_files.c */
void sim_io(const struct request *request);

#endif
