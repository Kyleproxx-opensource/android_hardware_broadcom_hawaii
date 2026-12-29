/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Calls all functions of libcapi2 with made-up arguments and prints what it
 * sends. Then unpacks and packs made-up messages of all types that messages.def
 * lists, and prints the memory with the unpacked structs. Nothing reaches the
 * modem. SsApi_DataReq (0x3b32) needs more memory here, the vendor's table has a too
 * small size for it; it is only sent. Run it once with each of two libraries, and compare:
 *   LD_LIBRARY_PATH=<directory> capi2_difftest [rounds] [first round]
 */
#include <ctype.h>
#include <dlfcn.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../capi2.h"

#define EXPORT __attribute__((visibility("default")))
#define ARENA 0x60000000
#define ARENA_SIZE 0x1000000
#define SLACK 1024 /* contradicting sizes make the library read too much */

static struct rpc_client client;
static uint8_t *arena;
static size_t used;
static bool use_arena;
#define message (*(struct capi2_message *)(ARENA + ARENA_SIZE)) /* the same in both runs */

EXPORT void *malloc(size_t size)
{
    static void *(*real)(size_t);
    if (use_arena) {
        if (size > 0x100000 || used + size + SLACK > ARENA_SIZE)
            return NULL;
        void *p = arena + used;
        used = (used + size + SLACK + 15) & ~15;
        return p;
    }
    if (!real)
        real = dlsym(RTLD_NEXT, "malloc");
    return real(size);
}

EXPORT void *calloc(size_t count, size_t size)
{
    if (size && count > UINT32_MAX / size)
        return NULL;
    void *p = malloc(count * size);
    if (p)
        memset(p, 0, count * size);
    return p;
}

EXPORT void free(void *p)
{
    static void (*real)(void *);
    if ((uint8_t *)p >= arena && (uint8_t *)p < arena + ARENA_SIZE)
        return;
    if (!real)
        real = dlsym(RTLD_NEXT, "free");
    real(p);
}

static void out(const char *format, ...)
{
    char text[256];
    va_list args;
    va_start(args, format);
    int length = vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    fwrite(text, 1, length, stdout);
}

static void out_words(const char *what, const void *data, size_t size)
{
    const uint8_t *p = data;
    out("%s %zu:", what, size);
    for (size_t i = 0; i < size; i += 4) {
        uint32_t word = 0;
        memcpy(&word, p + i, size - i < 4 ? size - i : 4);
        size_t same = i + 4;
        while (!word && same + 4 <= size && !memcmp(p + same, &word, 4))
            same += 4;
        if (same > i + 8) {
            out(" 0*%zu", (same - i) / 4);
            i = same - 4;
        } else {
            out(" %x", word);
        }
    }
    out("\n");
}

static const struct rpc_message_type *find_type(int id)
{
    /* librpc takes the last one, too */
    for (int i = client.type_count - 1; i >= 0; i--) {
        if (client.types[i].id == id)
            return &client.types[i];
    }
    return NULL;
}

static uint8_t packed[70000], short_text[128];

static void start(struct xdr *xdr, enum xdr_op op, unsigned size)
{
    brcm_xdrmem_create(xdr, packed, size, NULL, 0, op);
    if (!xdr->short_log)
        xdr->short_log = (char *)short_text;
}

static void pack(const char *what, void *data, int id)
{
    const struct rpc_message_type *type = find_type(id);
    struct xdr xdr;
    memset(packed, 0, sizeof(packed));
    start(&xdr, XDR_ENCODE, sizeof(packed));
    int ok = type && client.header_proc(&xdr, data, type->proc);
    out("%s ok %d ", what, !!ok);
    if (ok)
        out_words("packed", packed, sizeof(packed) - xdr.left);
    else
        out("\n");
}

/* Instead of librpc's */

EXPORT uint8_t RPC_SYS_RegisterClient(const struct rpc_client *c)
{
    if (c->type_count)
        client = *c;
    return 7;
}

EXPORT uint8_t RPC_SYS_GetClientID(uint8_t handle)
{
    return handle + 35;
}

EXPORT uint32_t RPC_GetMsgPayloadSize(int id)
{
    const struct rpc_message_type *type = find_type(id);
    return type ? type->data_size : 0;
}

EXPORT int RPC_SerializeReq(const struct rpc_message *m)
{
    out(" request %x transaction %x client %d size %d ", m->id, m->transaction, m->client_id,
        m->data_size);
    pack("", m->data, m->id);
    return 0;
}

static uint32_t some_word(void)
{
    switch (rand() % 10) {
    case 0:
        return rand();
    case 1:
        return rand() % 0x130;
    case 2:
    case 3:
        return rand() % 8;
    case 4:
        return 0;
    default:
        return rand() % 2;
    }
}

/* What the arguments after the client are: b, h, i: numbers of 1, 2 and 4 bytes, l: the size of
   a buffer, p: a pointer, e: a number of an element, m: a pointer to such, c: their count, s: a whole struct */
struct function {
    const char *name;
    const char *args;
};

static const struct function functions[] = {
#include "functions.inc"
};

static const int ms_elements[] = {
#define STRUCT(type)
#define END(type, size)
#define FIELD(type, name)
#define FIELD_ARRAY(type, name, count)
#define RESERVED(offset, size)
#define OVERLAY(type1, name1, type2, name2, size)
#define U8(name)
#define S8(name)
#define U16(name)
#define S16(name)
#define U32(name)
#define S32(name)
#define SUB(type, name)
#define VECTOR(type, name, count)
#define OPAQUE(name, size)
#define POINTER(type, name)
#define STRING(name)
#define BYTE_STRING(name)
#define BYTES(name, size, max)
#define BYTES_AND_SIZE(name, size)
#define ARRAY(type, name, count)
#define SELECT(type, name, field)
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
#define UNION(type)
#define CASE(value, type) value,
#define CASE_NOTHING(value) value,
#define END_UNION(type, size)
#include "../formats.def"
#include "../undefine.h"
};

static uint32_t some_element(void)
{
    uint32_t e = ms_elements[rand() % (sizeof(ms_elements) / sizeof(ms_elements[0]))];
    return e == 0x201 ? 0x202 : e; /* 0x201 has a pointer */
}

static void call(const struct function *f, int seed)
{
    static uint32_t buffers[8][1024], a[80];
    void (*function)() = dlsym(RTLD_DEFAULT, f->name);
    out("== %s %d\n", f->name, seed);
    if (!function) {
        out("missing\n");
        return;
    }
    srand(seed);
    memset(a, 0, sizeof(a));
    for (int i = 0; i < 8; i++) {
        for (int j = 0; j < 1024; j++)
            buffers[i][j] = some_word();
    }
    static struct capi2_client c;
    c.id = rand();
    c.sim = rand() % 3;
    c.number = rand();
    c.dialog = rand() % 2 ? 0x80000001 : 0;
    c.transaction = rand();
    int n = 0, next = 0;
    bool plain = f->args[0] == '-'; /* transaction, client id */
    for (const char *p = f->args; *p; p++) {
        switch (*p) {
        case '-': a[n++] = rand(); a[n++] = rand() & 255; break;
        case 'b': a[n++] = some_word() & 255; break;
        case 'h': a[n++] = some_word() & 65535; break;
        case 'i': a[n++] = some_word(); break;
        case 'c': a[n++] = rand() % 3; break;
        case 'l': a[n++] = rand() % 100; break;
        case 'e': a[n++] = rand() % 10; break;
        case 'p': a[n++] = (uint32_t)buffers[next++]; break;
        case 'm': buffers[next][0] = some_element(); buffers[next][256] = some_element();
                  a[n++] = (uint32_t)buffers[next++]; break;
        case 's': memcpy(a + n, buffers[7], sizeof(VoiceCallParam));
                  n += sizeof(VoiceCallParam) / 4; break;
        }
    }
#define A8(i) a[i], a[i + 1], a[i + 2], a[i + 3], a[i + 4], a[i + 5], a[i + 6], a[i + 7]
#define ALL A8(0), A8(8), A8(16), A8(24), A8(32), A8(40), A8(48), A8(56), A8(64), A8(72)
    if (plain)
        function(ALL);
    else
        function(&c, ALL);
    out_words(" client", &c, sizeof(c));
}

static void receive(int id, int seed)
{
    static uint32_t body[17000];
    void (*get_info)(void *, int, void **, uint32_t *) = dlsym(RTLD_DEFAULT,
                                                               "CAPI2_GetPayloadInfo");
    const struct rpc_message_type *type = find_type(id);

    out("== message %x %d\n", id, seed);
    if (!type) {
        out("missing\n");
        return;
    }
    srand(seed * 7919 + id);
    int count = seed % 8 == 0 ? rand() % 30 : id == 0x505 ? 17000 : 1000 + rand() % 4000;
    out(" size %d max %d\n", type->data_size, type->max_size);

    body[0] = 42;
    body[1] = id;
    body[2] = id;
    body[3] = 0;
    for (int i = 4; i < count; i++)
        body[i] = some_word();
    if (id == 0x413b || id == 0x46a7)
        body[9] = id == 0x413b ? some_element() : (uint32_t)rand() % 10;
    if (seed % 4 && id < 0x3000)
        body[9] = 1; /* the content is there */
    for (int i = 0; i < 17000; i++)
        ((uint32_t *)packed)[i] = i < count ? __builtin_bswap32(body[i]) : 0;

    struct xdr xdr;
    use_arena = true;
    memset(&message, 0, sizeof(message));
    start(&xdr, XDR_DECODE, count * 4);
    int ok = client.header_proc(&xdr, &message, type->proc);
    use_arena = false;
    out(" unpacked %d, %u left\n", !!ok, xdr.left);
    out_words(" message", &message, sizeof(message));
    out_words(" memory", arena, used);
    if (ok) {
        void *content = NULL;
        uint32_t size = 0;
        get_info(&message, id, &content, &size);
        out(" content %p size %u\n", content, size);
    }
    fflush(stdout);
    if (ok)
        pack(" again", &message, id);
}

static void apart(void (*run)(int, int), int what, int seed)
{
    int status = 0;
    fflush(stdout);
    pid_t pid = fork();
    if (!pid) {
        signal(SIGSEGV, SIG_DFL);
        signal(SIGBUS, SIG_DFL);
        signal(SIGABRT, SIG_DFL);
        alarm(20);
        run(what, seed);
        fflush(stdout);
        _exit(0);
    }
    waitpid(pid, &status, 0);
    if (status)
        out("\ncrash\n");
}

static void run_call(int what, int seed)
{
    call(&functions[what], seed);
}

int main(int argc, char **argv)
{
    static const uint16_t ids[] = {
#define MESSAGE_EMPTY(id, name) id,
#define MESSAGE_INLINE(id, name, type, max) id,
#define MESSAGE_REQUEST(id, name, type, max) id,
#define MESSAGE_STRING(id, name) id,
#define MESSAGE_POINTER(id, name, type, max) id,
#define MESSAGE_REQUEST_POINTER(id, name, type, max) id,
#include "../messages.def"
    };
    int rounds = argc > 1 ? atoi(argv[1]) : 10, first = argc > 2 ? atoi(argv[2]) : 0;
    uint8_t (*register_client)(uint32_t, void *, void *, void *, void *) =
            dlsym(RTLD_DEFAULT, "CAPI2_SYS_RegisterClient");

    arena = mmap((void *)ARENA, ARENA_SIZE + 4096, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    out("client %d\n", register_client(0, main, main, main, main));
    out("client %d\n", register_client(0, main, main, main, main));
    for (int seed = first; seed < first + rounds; seed++) {
        for (size_t i = 0; i < sizeof(functions) / sizeof(functions[0]); i++)
            apart(run_call, i, seed);
        for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); i++)
            apart(receive, ids[i], seed);
    }
    out("end\n");
    return 0;
}
