/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Packs and unpacks the messages.
 */
#include <stddef.h>

#include "capi2.h"

#define pack_uint8_t brcm_xdr_u_char
#define pack_uint16_t brcm_xdr_u_int16_t
#define pack_uint32_t brcm_xdr_u_int32_t
#define pack_int8_t brcm_xdr_char
#define pack_int32_t brcm_xdr_int

static int pack_bytes(struct xdr *xdr, void *p, unsigned size, unsigned max)
{
    return brcm_xdr_bytes(xdr, p, &size, max);
}

static int pack_array(struct xdr *xdr, void *p, unsigned count, unsigned size, xdr_proc proc)
{
    return brcm_xdr_array(xdr, p, &count, UINT32_MAX, size, proc);
}

static int pack_union(struct xdr *xdr, int value, void *p, const struct xdr_choice *choices,
                      xdr_proc other)
{
    struct xdr_choice *chosen = NULL;
    return brcm_xdr_union(xdr, &value, p, (struct xdr_choice *)choices, other, &chosen, NULL);
}

/* A pointer to a member of a union */
static int pack_union_pointer(struct xdr *xdr, int value, void *p,
                              const struct xdr_choice *choices)
{
    unsigned size = 0;
    for (const struct xdr_choice *c = choices; c->proc; c++) {
        if (c->value == value) {
            size = c->pointee_size;
            break;
        }
    }
    if (!xdr_pointer(xdr, p, size, (xdr_proc)brcm_xdr_void))
        return 0;
    return !*(void **)p || pack_union(xdr, value, *(void **)p, choices, NULL);
}

/* A pointer into the same struct is sent as the distance from base */
static int pack_offset(struct xdr *xdr, uint8_t **p, uint8_t *base)
{
    long offset = *p - base;
    int ok = brcm_xdr_long(xdr, &offset);
    if (xdr->op == XDR_DECODE)
        *p = base + offset;
    return ok;
}

#define pack_CcApi_CompareObject_pointer(xdr, value, p) \
    pack_union_pointer(xdr, value, p, CcApi_CompareObject_choices)
#define pack_CcApi_ElementValue_pointer(xdr, value, p) \
    pack_union_pointer(xdr, value, p, CcApi_ElementValue_choices)

/* What supplementary services requests carry depends on what is done with the service */
#define pack_SrvReqParam(xdr, p) \
    pack_union(xdr, has_feature(p) ? (p)->ss_Code : (p)->ss_Operation, (p)->param, \
               has_feature(p) ? SS_SrvReqFeature_choices : SS_SrvReqData_choices, \
               (xdr_proc)brcm_xdr_void)

/* These types of services have no parameters */
#define pack_SrvRelParam(xdr, p) \
    ((p)->ss_SrvType == 0 || (p)->ss_SrvType == 16 || \
     pack_union(xdr, (p)->ss_SrvType, &(p)->u, SS_SrvRelParam_choices, NULL))

static int has_feature(const SS_SrvReq *p)
{
    enum { REGISTER = 10, ACTIVATE = 12, DEACTIVATE = 13, INTERROGATE = 14 };
    switch (p->ss_Operation) {
    case REGISTER:
    case ACTIVATE:
        return 1;
    case DEACTIVATE:
    case INTERROGATE:
        return p->ss_Code >= 0x90 && p->ss_Code < 0x9c; /* call barring */
    }
    return 0;
}

#define STRUCT(type) static int pack_##type(struct xdr *xdr, type *p) { return 1
#define END(type, size) ; }

#define FIELD(type, name)
#define FIELD_ARRAY(type, name, count)
#define RESERVED(offset, size)
/* The modem's software packs all the members, one after the other */
#define OVERLAY(type1, name1, type2, name2, size) \
    && pack_##type1(xdr, &p->name1) && pack_##type2(xdr, &p->name2) \
    && brcm_xdr_opaque(xdr, p->data, size)

#define PACK(expression) && expression
#define PACK_U8(name) && brcm_xdr_u_char(xdr, &p->name)
#define PACK_U16(name) && brcm_xdr_u_int16_t(xdr, &p->name)
#define PACK_U32(name) && brcm_xdr_u_int32_t(xdr, &p->name)
#define PACK_S32(name) && brcm_xdr_int(xdr, &p->name)
#define PACK_SUB(type, name) && pack_##type(xdr, &p->name)
#define PACK_VECTOR(type, name, count) \
    && brcm_xdr_vector(xdr, (char *)p->name, count, sizeof(type), (xdr_proc)pack_##type)
#define PACK_OPAQUE(name, size) && brcm_xdr_opaque(xdr, p->name, size)
#define PACK_BYTES(name, size, max) && pack_bytes(xdr, &p->name, p->size, max)
#define PACK_BYTES_AND_SIZE(name, size) \
    && brcm_xdr_bytes(xdr, (char **)&p->name, (unsigned *)&p->size, UINT32_MAX)
#define PACK_SELECT(type, name, field) \
    && pack_union(xdr, p->field, &p->name, type##_choices, NULL)

#define U8(name) PACK_U8(name)
#define S8(name) && brcm_xdr_char(xdr, (char *)&p->name)
#define U16(name) PACK_U16(name)
#define S16(name) && brcm_xdr_int16_t(xdr, &p->name)
#define U32(name) PACK_U32(name)
#define S32(name) PACK_S32(name)
#define SUB(type, name) PACK_SUB(type, name)
#define VECTOR(type, name, count) PACK_VECTOR(type, name, count)
#define OPAQUE(name, size) PACK_OPAQUE(name, size)
#define POINTER(type, name) \
    && xdr_pointer(xdr, (void **)&p->name, sizeof(type), (xdr_proc)pack_##type)
#define STRING(name) && xdr_char_ptr_t(xdr, &p->name)
#define BYTE_STRING(name) && xdr_uchar_ptr_t(xdr, &p->name)
#define BYTES(name, size, max) PACK_BYTES(name, size, max)
#define BYTES_AND_SIZE(name, size) PACK_BYTES_AND_SIZE(name, size)
#define ARRAY(type, name, count) \
    && pack_array(xdr, &p->name, p->count, sizeof(type), (xdr_proc)pack_##type)
#define SELECT(type, name, field) PACK_SELECT(type, name, field)

#define UNION(type) static const struct xdr_choice type##_choices[] = {
#define CASE(value, type) { value, NULL, (xdr_proc)pack_##type, sizeof(type), NULL, NULL, 0 },
#define CASE_NOTHING(value) { value, NULL, (xdr_proc)brcm_xdr_void, 0, NULL, NULL, 0 },
#define END_UNION(type, size) { -1, NULL, NULL, 0, NULL, NULL, 0 } };

#include "formats.def"

#include "undefine.h"

int capi2_pack_message(struct xdr *xdr, struct capi2_message *message, xdr_proc pack_body)
{
    return brcm_xdr_u_char(xdr, &message->client_id) && xdr_MsgType_t(xdr, &message->id) &&
           xdr_MsgType_t(xdr, &message->answer) && xdr_Result_t(xdr, &message->result) &&
           pack_ClientInfo(xdr, (ClientInfo *)&message->client) && pack_body(xdr, message->body);
}

/* Messages with a pointer to their content */
#define MESSAGE_EMPTY(id, name)
#define MESSAGE_INLINE(id, name, type, max)
#define MESSAGE_REQUEST(id, name, type, max)
#define MESSAGE_STRING(id, name)
#define MESSAGE_POINTER(id, name, type, max) \
    static int pack_message_##id(struct xdr *xdr, void **p) \
    { \
        return xdr_pointer(xdr, p, sizeof(type), (xdr_proc)pack_##type); \
    }
#define MESSAGE_REQUEST_POINTER(id, name, type, max) MESSAGE_POINTER(id, name, type, max)
#include "messages.def"
#undef MESSAGE_EMPTY
#undef MESSAGE_INLINE
#undef MESSAGE_REQUEST
#undef MESSAGE_STRING
#undef MESSAGE_POINTER
#undef MESSAGE_REQUEST_POINTER

const struct rpc_message_type capi2_types[] = {
#define MESSAGE_EMPTY(id, name) { id, #name, (xdr_proc)brcm_xdr_void, 0, 0 },
#define MESSAGE_INLINE(id, name, type, max) \
    { id, #name, (xdr_proc)pack_##type, sizeof(type), max },
#define MESSAGE_REQUEST(id, name, type, max) { id, #name, (xdr_proc)pack_##type, 0, max },
#define MESSAGE_STRING(id, name) \
    { id, #name, (xdr_proc)xdr_uchar_ptr_t, sizeof(uint8_t *), 0 },
#define MESSAGE_POINTER(id, name, type, max) \
    { id, #name, (xdr_proc)pack_message_##id, sizeof(type), max },
#define MESSAGE_REQUEST_POINTER(id, name, type, max) \
    { id, #name, (xdr_proc)pack_message_##id, 0, max },
#include "messages.def"
#undef MESSAGE_EMPTY
#undef MESSAGE_INLINE
#undef MESSAGE_REQUEST
#undef MESSAGE_STRING
#undef MESSAGE_POINTER
#undef MESSAGE_REQUEST_POINTER
};

const unsigned capi2_type_count = sizeof(capi2_types) / sizeof(capi2_types[0]);

void *capi2_content(int id, uint8_t *body)
{
    switch (id) {
#define MESSAGE_EMPTY(id, name)
#define MESSAGE_REQUEST(id, name, type, max)
#define MESSAGE_REQUEST_POINTER(id, name, type, max)
#define MESSAGE_INLINE(id, name, type, max) case id: return body;
#define MESSAGE_STRING(id, name) case id: return *(void **)body;
#define MESSAGE_POINTER(id, name, type, max) case id: return *(void **)body;
#include "messages.def"
    }
    return NULL;
}
