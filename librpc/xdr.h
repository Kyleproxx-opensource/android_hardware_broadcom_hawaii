/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * External Data Representation (RFC 4506) as libcapi2 and libat expect it.
 * The layout of the structs is part of their binary interface.
 */
#ifndef HAWAII_XDR_H
#define HAWAII_XDR_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum xdr_op { XDR_ENCODE, XDR_DECODE, XDR_FREE };

struct xdr;

struct xdr_ops {
    int (*get_long)(struct xdr *, long *);
    int (*put_long)(struct xdr *, const long *);
    int (*get_bytes)(struct xdr *, char *, unsigned);
    int (*put_bytes)(struct xdr *, const char *, unsigned);
    unsigned (*get_position)(struct xdr *);
    int (*set_position)(struct xdr *, unsigned);
    int32_t *(*get_inline)(struct xdr *, unsigned);
    void (*destroy)(struct xdr *);
    int (*control)(struct xdr *, int, void *);
    void *(*alloc)(struct xdr *, int);
    void (*free)(struct xdr *, void *, int);
};

struct xdr {
    enum xdr_op op;
    const struct xdr_ops *ops;
    char *user;
    char *next;
    char *base;
    unsigned left;
    char *log;
    unsigned log_size;
    char *short_log; /* 128 bytes, the clients may write to it */
    char *decode_buffer;
    unsigned decode_size;
    char *decode_next;
    unsigned decode_left;
};

typedef int (*xdr_proc)(struct xdr *, void *, ...);

struct xdr_choice {
    int value;
    const char *name;
    xdr_proc proc; /* xdr_pointer: a pointer to pointee_size bytes, by pointee_proc */
    unsigned pointee_size;
    void *capi2_proc;
    xdr_proc pointee_proc;
    uint32_t max_size;
};

void brcm_xdrmem_create(struct xdr *xdr, void *data, unsigned size, char *log, unsigned log_size,
                        enum xdr_op op);

int brcm_xdr_void(void);
int xdr_default_proc(void);
int brcm_xdr_int(struct xdr *xdr, int *p);
int brcm_xdr_u_int(struct xdr *xdr, unsigned *p);
int brcm_xdr_long(struct xdr *xdr, long *p);
int brcm_xdr_u_long(struct xdr *xdr, unsigned long *p);
int brcm_xdr_u_int32_t(struct xdr *xdr, uint32_t *p);
int brcm_xdr_short(struct xdr *xdr, short *p);
int brcm_xdr_int16_t(struct xdr *xdr, int16_t *p);
int brcm_xdr_u_int16_t(struct xdr *xdr, uint16_t *p);
int brcm_xdr_char(struct xdr *xdr, char *p);
int brcm_xdr_u_char(struct xdr *xdr, uint8_t *p);
int brcm_xdr_bool(struct xdr *xdr, int *p);
int brcm_xdr_enum(struct xdr *xdr, int *p);
int xdr_double(struct xdr *xdr, double *p);
int brcm_xdr_opaque(struct xdr *xdr, void *p, unsigned size);
int brcm_xdr_bytes(struct xdr *xdr, char **p, unsigned *size, unsigned max);
int brcm_xdr_string(struct xdr *xdr, char **p, unsigned max);
int brcm_xdr_array(struct xdr *xdr, char **p, unsigned *count, unsigned max, unsigned size,
                   xdr_proc proc);
int brcm_xdr_vector(struct xdr *xdr, char *p, unsigned count, unsigned size, xdr_proc proc);
int brcm_xdr_union(struct xdr *xdr, int *value, char **p, struct xdr_choice *choices,
                   xdr_proc other, struct xdr_choice **chosen,
                   struct xdr_choice *(*lookup)(int));
int xdr_pointer(struct xdr *xdr, void **p, unsigned size, xdr_proc proc);
/* extra: a third argument for proc */
int xdr_pointer_extra(struct xdr *xdr, void **p, unsigned size, xdr_proc proc, void *extra);

int xdr_MsgType_t(struct xdr *xdr, int *p);
int xdr_Result_t(struct xdr *xdr, int *p);
int xdr_char_ptr_t(struct xdr *xdr, char **p);
int xdr_uchar_ptr_t(struct xdr *xdr, uint8_t **p);
int xdr_u_char_dbg(struct xdr *xdr, uint8_t *p, const char *name);
int xdr_u_int16_dbg(struct xdr *xdr, uint16_t *p, const char *name);
int xdr_u_long_dbg(struct xdr *xdr, unsigned long *p, const char *name);
struct xdr_string {
    unsigned size;
    char *value;
};
int xdr_xdr_string_t(struct xdr *xdr, struct xdr_string *p);
void xdrmem_log(struct xdr *xdr, const char *text);

#ifdef __cplusplus
}
#endif

#endif
