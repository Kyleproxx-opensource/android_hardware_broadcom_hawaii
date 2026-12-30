/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 */
#ifndef HAWAII_RIL_H
#define HAWAII_RIL_H

#include <stdbool.h>
#include <stdint.h>
#include <telephony/ril.h>

#include "../libcapi2/capi2.h"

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

/* What waits long for the network has its own queue */
enum queue_type { MAIN, SEND_SMS, CALLS, SERVICES, DATA, NETWORK, QUEUE_COUNT };

/* Calls the handler with a copy of the data, after the requests that are waiting.
 * The request has no number and wants no answer. */
void run_later(int sim, enum queue_type queue, request_handler handler, const void *data,
               size_t size);

/* hex.c */
int read_hex(const char *text, uint8_t *data, int size); /* -1: not good, or too long */
void write_hex(char *text, const uint8_t *data, int size);

/* text.c */
enum alphabet { ALPHABET_7BIT, ALPHABET_8BIT, ALPHABET_UCS2 };
enum alphabet get_alphabet(int coding); /* 3GPP TS 23.038 5 */
int write_7bit(uint8_t *out, int size, const char *text); /* one in each byte; -1: not possible */
void read_text(char *text, int text_size, int coding, const uint8_t *data, int size);

/* services.c */
void get_call_waiting(const struct request *request);
void set_call_waiting(const struct request *request);
void get_clip(const struct request *request);
void get_clir(const struct request *request);
void set_clir(const struct request *request);
void get_forwarding(const struct request *request);
void set_forwarding(const struct request *request);
bool is_barring(const struct request *request);
void get_barring(const struct request *request);
void set_barring(const struct request *request);
void change_barring_password(const struct request *request);
void set_service_notices(const struct request *request);
void on_service_answer(int sim, const void *content);
void on_service_refused(int sim);
void on_service_notice(int sim, const void *content);
void on_call_notice(int sim, const void *content);

/* ussd.c */
void send_ussd(const struct request *request);
void cancel_ussd(const struct request *request);
void on_ussd_answer(int sim, const void *content);
void on_ussd_started(int sim, const void *content);
bool on_ussd_end(int sim, const void *content);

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

bool has_data_network(int sim);

enum { PLMN_TEXT_SIZE = 7 };
void write_plmn(char out[PLMN_TEXT_SIZE], uint16_t mcc, uint8_t mnc);
enum { NAME_MAX_BYTES = 60, NAME_TEXT_SIZE = NAME_MAX_BYTES / 2 * 3 + 1 };
bool read_name(char out[NAME_TEXT_SIZE], const PLMN_NAME *name);
void set_screen_state(const struct request *request);
void set_location_updates(const struct request *request);

/* search.c */
void search_networks(const struct request *request);
void select_automatically(const struct request *request);
void select_manually(const struct request *request);
void get_cells(const struct request *request);

/* mode.c */
void start_networks(bool is_restart);
void allow_data(const struct request *request);
void set_network_type(const struct request *request);
void get_network_type(const struct request *request);

/* data.c */
void connect_data(const struct request *request);
void disconnect_data(const struct request *request);
void get_connections(const struct request *request);
void forget_connections(int sim);
void on_disconnected(int sim, const void *content);
void on_connection_wanted(int sim, const void *content);

/* sim.c */
void get_sim_status(const struct request *request);
void get_imsi(const struct request *request);
void on_sim_detected(int sim, const void *content);
bool is_usim(int sim);
extern int isim_sockets[]; /* of each SIM, -1: none */

/* sim_files.c */
void sim_io(const struct request *request);

/* 3GPP TS 51.011 9.2 */
enum {
    COMMAND_READ_BINARY = 0xb0,
    COMMAND_READ_RECORD = 0xb2,
    COMMAND_GET_RESPONSE = 0xc0,
    COMMAND_UPDATE_BINARY = 0xd6,
    COMMAND_UPDATE_RECORD = 0xdc,
};
enum { DIRECTORY_TELECOM = 0x7f10, DIRECTORY_GSM = 0x7f20 };

/* p3 bytes. The directory is that on a 2G SIM. Returns the number of bytes read, -1: error */
int access_sim_file(int sim, int command, int file, int directory, int p1, int p2, int p3,
                    uint8_t *data);
/* The size of a record, 0: error */
int get_sim_record_size(int sim, int file, int directory, int *count);

/* emergency.c */
void read_emergency_numbers(const struct request *request);
bool is_emergency_number(int sim, const char *number);

/* calls.c */
enum { NUMBER_MAX = 82 };
void get_current_calls(const struct request *request);
void dial(const struct request *request);
void answer_call(const struct request *request);
void hang_up(const struct request *request);
void hang_up_waiting_or_held(const struct request *request);
void hang_up_active_and_resume(const struct request *request);
void switch_calls(const struct request *request);
void join_calls(const struct request *request);
void split_call(const struct request *request);
void transfer_calls(const struct request *request);
void reject_call(const struct request *request);
void get_last_call_cause(const struct request *request);
void send_tone(const struct request *request);
void start_tone(const struct request *request);
void stop_tone(const struct request *request);
void set_mute(const struct request *request);
void get_mute(const struct request *request);
void set_tty_mode(const struct request *request);
void get_tty_mode(const struct request *request);
void on_incoming_call(int sim, const void *content);
void on_call_connected(int sim, const void *content);
void on_call_progress(int sim, const void *content);
void on_call_status(int sim, const void *content);
void on_call_end(int sim, int result, const void *content);
void on_call_refused(int sim);
bool make_room(int sim, bool hold, bool end);
void make_sim_call(int sim, const char *number);
int get_call_type(int sim, int call); /* odd: received, -1: there is none */

/* gps.c */
void start_gps(const char *directory);

/* toolkit.c */
void on_toolkit_ready(const struct request *request);
void send_terminal_response(const struct request *request);
void send_envelope(const struct request *request);
void allow_sim_call(const struct request *request);
void on_sim_command(int sim, const void *content);
void on_sim_call(int sim, bool connected, int cause);

/* sms.c */
void send_sms(const struct request *request);
void acknowledge_sms(const struct request *request);
void acknowledge_sms_with_pdu(const struct request *request);
void report_sms_memory(const struct request *request);
void write_sms_to_sim(const struct request *request);
void delete_sms_on_sim(const struct request *request);
void get_smsc(const struct request *request);
void set_smsc(const struct request *request);
void set_cell_message_types(const struct request *request);
void get_cell_message_types(const struct request *request);
void activate_cell_messages(const struct request *request);
void on_sms(int sim, const void *content);
void on_sms_report(int sim, const void *content);
void on_sms_stored(int sim, const void *content);
void on_sms_ready(int sim);
void on_cell_message(int sim, const void *content);

#endif
