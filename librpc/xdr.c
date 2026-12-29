/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#include "xdr.h"

#include <arpa/inet.h>
#include <stdlib.h>
#include <string.h>

#define EXPORT __attribute__((visibility("default")))

/* The stream: a block of memory. It does not have to be aligned. */

static bool take(struct xdr *xdr, unsigned size, char **p)
{
    if (xdr->left < size)
        return false;
    *p = xdr->next;
    xdr->next += size;
    xdr->left -= size;
    return true;
}

static int get_long(struct xdr *xdr, long *value)
{
    char *p;
    uint32_t v;
    if (!take(xdr, sizeof(v), &p))
        return 0;
    memcpy(&v, p, sizeof(v));
    *value = (int32_t)ntohl(v);
    return 1;
}

static int put_long(struct xdr *xdr, const long *value)
{
    char *p;
    uint32_t v = htonl((uint32_t)*value);
    if (!take(xdr, sizeof(v), &p))
        return 0;
    memcpy(p, &v, sizeof(v));
    return 1;
}

static int get_bytes(struct xdr *xdr, char *bytes, unsigned size)
{
    char *p;
    if (!take(xdr, size, &p))
        return 0;
    memcpy(bytes, p, size);
    return 1;
}

static int put_bytes(struct xdr *xdr, const char *bytes, unsigned size)
{
    char *p;
    if (!take(xdr, size, &p))
        return 0;
    memcpy(p, bytes, size);
    return 1;
}

static unsigned get_position(struct xdr *xdr)
{
    return xdr->next - xdr->base;
}

static int set_position(struct xdr *xdr, unsigned position)
{
    unsigned size = get_position(xdr) + xdr->left;
    if (position > size)
        return 0;
    xdr->next = xdr->base + position;
    xdr->left = size - position;
    return 1;
}

static int32_t *get_inline(struct xdr *xdr, unsigned size)
{
    char *p;
    if (((uintptr_t)xdr->next & 3) || !take(xdr, size, &p))
        return NULL;
    return (int32_t *)(void *)p;
}

static void destroy(struct xdr *xdr)
{
}

static const struct xdr_ops memory_ops = {
    .get_long = get_long,
    .put_long = put_long,
    .get_bytes = get_bytes,
    .put_bytes = put_bytes,
    .get_position = get_position,
    .set_position = set_position,
    .get_inline = get_inline,
    .destroy = destroy,
};

EXPORT void brcm_xdrmem_create(struct xdr *xdr, void *data, unsigned size, char *log,
                               unsigned log_size, enum xdr_op op)
{
    *xdr = (struct xdr) {
        .op = op, .ops = &memory_ops, .next = data, .base = data, .left = size,
        .log = log, .log_size = log_size,
    };
}

/* Numbers: each takes four bytes, whatever its size in memory */

EXPORT int brcm_xdr_long(struct xdr *xdr, long *p)
{
    switch (xdr->op) {
    case XDR_ENCODE:
        return xdr->ops->put_long(xdr, p);
    case XDR_DECODE:
        return xdr->ops->get_long(xdr, p);
    case XDR_FREE:
        return 1;
    }
    return 0;
}

#define XDR_NUMBER(name, type)                      \
    EXPORT int name(struct xdr *xdr, type *p)       \
    {                                               \
        long v = xdr->op == XDR_ENCODE ? *p : 0;    \
        if (!brcm_xdr_long(xdr, &v))                \
            return 0;                               \
        if (xdr->op == XDR_DECODE)                  \
            *p = (type)v;                           \
        return 1;                                   \
    }

XDR_NUMBER(brcm_xdr_int, int)
XDR_NUMBER(brcm_xdr_u_int, unsigned)
XDR_NUMBER(brcm_xdr_u_long, unsigned long)
XDR_NUMBER(brcm_xdr_u_int32_t, uint32_t)
XDR_NUMBER(brcm_xdr_short, short)
XDR_NUMBER(brcm_xdr_int16_t, int16_t)
XDR_NUMBER(brcm_xdr_u_int16_t, uint16_t)
XDR_NUMBER(brcm_xdr_char, char)
XDR_NUMBER(brcm_xdr_u_char, uint8_t)
XDR_NUMBER(brcm_xdr_enum, int)
XDR_NUMBER(xdr_MsgType_t, int)
XDR_NUMBER(xdr_Result_t, int)

EXPORT int brcm_xdr_bool(struct xdr *xdr, int *p)
{
    long v = xdr->op == XDR_ENCODE ? *p != 0 : 0;
    if (!brcm_xdr_long(xdr, &v))
        return 0;
    if (xdr->op == XDR_DECODE)
        *p = v != 0;
    return 1;
}

/* the higher half comes first */
EXPORT int xdr_double(struct xdr *xdr, double *p)
{
    uint32_t half[2];
    memcpy(half, p, sizeof(half));
    if (!brcm_xdr_u_int32_t(xdr, &half[1]) || !brcm_xdr_u_int32_t(xdr, &half[0]))
        return 0;
    if (xdr->op == XDR_DECODE)
        memcpy(p, half, sizeof(half));
    return 1;
}

EXPORT int brcm_xdr_void(void)
{
    return 1;
}

EXPORT int xdr_default_proc(void)
{
    return 1;
}

/* Several bytes, filled up to a multiple of four */

EXPORT int brcm_xdr_opaque(struct xdr *xdr, void *p, unsigned size)
{
    char fill[4] = { 0 };
    unsigned missing = -size & 3;
    if (!size)
        return 1;
    switch (xdr->op) {
    case XDR_ENCODE:
        return xdr->ops->put_bytes(xdr, p, size) &&
               (!missing || xdr->ops->put_bytes(xdr, fill, missing));
    case XDR_DECODE:
        return xdr->ops->get_bytes(xdr, p, size) &&
               (!missing || xdr->ops->get_bytes(xdr, fill, missing));
    case XDR_FREE:
        return 1;
    }
    return 0;
}

EXPORT int brcm_xdr_bytes(struct xdr *xdr, char **p, unsigned *size, unsigned max)
{
    if (xdr->op == XDR_FREE) {
        free(*p);
        *p = NULL;
        return 1;
    }
    if (xdr->op == XDR_ENCODE && !*p)
        *size = 0;
    if (!brcm_xdr_u_int(xdr, size) || *size > max)
        return 0;
    if (xdr->op == XDR_DECODE) {
        if (!*size) {
            *p = NULL;
            return 1;
        }
        if (!*p)
            *p = malloc(*size);
        if (!*p)
            return 0;
    }
    return brcm_xdr_opaque(xdr, *p, *size);
}

EXPORT int brcm_xdr_string(struct xdr *xdr, char **p, unsigned max)
{
    unsigned size = 0;
    if (xdr->op == XDR_FREE) {
        free(*p);
        *p = NULL;
        return 1;
    }
    if (xdr->op == XDR_ENCODE) {
        if (!*p)
            return 0;
        size = strlen(*p);
    }
    if (!brcm_xdr_u_int(xdr, &size) || size > max)
        return 0;
    if (xdr->op == XDR_DECODE) {
        if (size == UINT32_MAX)
            return 0;
        if (!*p)
            *p = malloc(size + 1);
        if (!*p)
            return 0;
        (*p)[size] = '\0';
    }
    return brcm_xdr_opaque(xdr, *p, size);
}

static int string_with_end(struct xdr *xdr, char **p)
{
    unsigned size = xdr->op == XDR_ENCODE && *p ? strlen(*p) + 1 : 0;
    return brcm_xdr_bytes(xdr, p, &size, 512);
}

EXPORT int xdr_char_ptr_t(struct xdr *xdr, char **p)
{
    return string_with_end(xdr, p);
}

EXPORT int xdr_uchar_ptr_t(struct xdr *xdr, uint8_t **p)
{
    return string_with_end(xdr, (char **)p);
}

EXPORT int xdr_xdr_string_t(struct xdr *xdr, struct xdr_string *p)
{
    return brcm_xdr_bytes(xdr, &p->value, &p->size, 1024);
}

/* Things made of others */

EXPORT int brcm_xdr_vector(struct xdr *xdr, char *p, unsigned count, unsigned size, xdr_proc proc)
{
    for (unsigned i = 0; i < count; i++) {
        if (!proc(xdr, p + i * size))
            return 0;
    }
    return 1;
}

EXPORT int brcm_xdr_array(struct xdr *xdr, char **p, unsigned *count, unsigned max, unsigned size,
                          xdr_proc proc)
{
    if (!brcm_xdr_u_int(xdr, count))
        return 0;
    if (xdr->op != XDR_FREE && (*count > max || (size && *count > UINT32_MAX / size)))
        return 0;
    if (!*p) {
        if (xdr->op == XDR_FREE || !*count)
            return 1;
        if (xdr->op == XDR_ENCODE)
            return 0;
        *p = calloc(*count, size);
        if (!*p)
            return 0;
    }
    int ret = brcm_xdr_vector(xdr, *p, *count, size, proc);
    if (xdr->op == XDR_FREE) {
        free(*p);
        *p = NULL;
    }
    return ret;
}

int xdr_pointer_extra(struct xdr *xdr, void **p, unsigned size, xdr_proc proc, void *extra)
{
    int present = *p != NULL;
    if (!brcm_xdr_bool(xdr, &present))
        return 0;
    if (!present) {
        *p = NULL;
        return 1;
    }
    if (!*p && xdr->op == XDR_DECODE)
        *p = calloc(1, size);
    if (!*p)
        return 0;
    int ret = proc(xdr, *p, extra);
    if (xdr->op == XDR_FREE) {
        free(*p);
        *p = NULL;
    }
    return ret;
}

EXPORT int xdr_pointer(struct xdr *xdr, void **p, unsigned size, xdr_proc proc)
{
    return xdr_pointer_extra(xdr, p, size, proc, NULL);
}

EXPORT int brcm_xdr_union(struct xdr *xdr, int *value, char **p, struct xdr_choice *choices,
                          xdr_proc other, struct xdr_choice **chosen,
                          struct xdr_choice *(*lookup)(int))
{
    struct xdr_choice *choice = NULL;
    *chosen = NULL;
    if (!brcm_xdr_enum(xdr, value))
        return 0;
    if (lookup) {
        choice = lookup(*value);
    } else {
        for (struct xdr_choice *c = choices; c->proc && !choice; c++) {
            if (c->value == *value)
                choice = c;
        }
    }
    if (!choice)
        return other ? other(xdr, p) : 0;
    *chosen = choice;
    if (choice->proc != (xdr_proc)xdr_pointer)
        return choice->proc(xdr, p);
    if (!choice->pointee_size || !choice->pointee_proc)
        return 0;
    return xdr_pointer(xdr, (void **)p, choice->pointee_size, choice->pointee_proc);
}

/* With a name for the log, which this library does not write */

EXPORT int xdr_u_char_dbg(struct xdr *xdr, uint8_t *p, const char *name)
{
    return brcm_xdr_u_char(xdr, p);
}

EXPORT int xdr_u_int16_dbg(struct xdr *xdr, uint16_t *p, const char *name)
{
    return brcm_xdr_u_int16_t(xdr, p);
}

EXPORT int xdr_u_long_dbg(struct xdr *xdr, unsigned long *p, const char *name)
{
    return brcm_xdr_u_long(xdr, p);
}

EXPORT void xdrmem_log(struct xdr *xdr, const char *text)
{
}
