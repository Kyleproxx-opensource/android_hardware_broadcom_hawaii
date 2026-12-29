/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * The structs of formats.def.
 */
#ifndef HAWAII_CAPI2_FORMATS_H
#define HAWAII_CAPI2_FORMATS_H

#include <stdint.h>

#define STRUCT(type) typedef struct type type; struct type {
#define END(type, size) }; _Static_assert(sizeof(type) == size, #type);

#define FIELD(type, name) type name;
#define FIELD_ARRAY(type, name, count) type name[count];
#define RESERVED(offset, size) uint8_t reserved_##offset[size];
#define OVERLAY(type1, name1, type2, name2, size) \
    union { type1 name1; type2 name2; uint8_t data[size]; };

#define U8(name) uint8_t name;
#define S8(name) int8_t name;
#define U16(name) uint16_t name;
#define S16(name) int16_t name;
#define U32(name) uint32_t name;
#define S32(name) int32_t name;
#define SUB(type, name) type name;
#define VECTOR(type, name, count) type name[count];
#define OPAQUE(name, size) uint8_t name[size];
#define POINTER(type, name) type *name;
#define STRING(name) char *name;
#define BYTE_STRING(name) uint8_t *name;
#define BYTES(name, size, max) uint8_t *name;
#define BYTES_AND_SIZE(name, size) uint8_t *name;
#define ARRAY(type, name, count) type *name;
#define SELECT(type, name, field) type name;

#define PACK(expression)
#define PACK_U8(name)
#define PACK_U16(name)
#define PACK_U32(name)
#define PACK_S32(name)
#define PACK_SUB(type, name)
#define PACK_VECTOR(type, name, count)
#define PACK_OPAQUE(name, size)
#define PACK_BYTES(name, size, max)
#define PACK_BYTES_AND_SIZE(name, size)
#define PACK_SELECT(type, name, field)

#define UNION(type) typedef union type type; union type {
#define CASE(value, type) type value_##value;
#define CASE_NOTHING(value)
#define END_UNION(type, size) END(type, size)

#include "formats.def"

#include "undefine.h"

#endif
