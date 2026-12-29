/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Device memory comes from ion in blocks of at least 512 KB, which are cut up best fit. Small
 * allocations get blocks of their own so that they do not fragment the large ones.
 */
#define LOG_TAG "libuip-pool"

#include <pthread.h>

#include <map>
#include <set>
#include <utility>

#include <cutils/atomic.h>
#include <cutils/log.h>

#include "bcm_ion.h"
#include "pool.h"

#define SMALL_MAX        512u
#define SMALL_BLOCK      0x8000u
#define SMALL_BLOCKS_MAX 32
#define LARGE_BLOCK      0x80000u
#define MIN_ALIGN        5u          /* cache line */
#define MAX_ALIGN        12u

/* flags that do not matter for sharing a block */
#define DONT_CARE        (POOL_FAST | 0x008)

/* Guards all blocks and chunks. Recursive: a chunk's cache operations may run under it. */
static pthread_mutex_t gLock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;

class AutoLock {
public:
    AutoLock() { pthread_mutex_lock(&gLock); }
    ~AutoLock() { pthread_mutex_unlock(&gLock); }
};

class Chunk;

struct Block {
    ion_buffer *ion;
    uint32_t phys;
    uint8_t *virt;
    uint32_t size;
    uint32_t flags;
    bool small;
    uint32_t used;
    std::map<uint32_t, Chunk *> chunks;                 /* in use, by offset */
    std::map<uint32_t, uint32_t> holes;                 /* offset -> size */
    std::set<std::pair<uint32_t, uint32_t> > bySize;    /* size, offset of the holes */

    void addHole(uint32_t offset, uint32_t len) {
        holes[offset] = len;
        bySize.insert(std::make_pair(len, offset));
    }
    void dropHole(uint32_t offset, uint32_t len) {
        holes.erase(offset);
        bySize.erase(std::make_pair(len, offset));
    }
    Chunk *cut(uint32_t want, uint32_t align);
    void giveBack(Chunk *c);
};

static std::set<Block *> gBlocks;
static int gSmallBlocks;

class Chunk : public HwMemHandle {
public:
    Chunk(Block *block, uint32_t offset, uint32_t size, uint32_t room)
        : mBlock(block), mOffset(offset), mSize(size), mRoom(room), mRef(1), mLocked(0) {}

    int acquire() { AutoLock l; mRef++; return 0; }
    int release() { AutoLock l; if (--mRef == 0) destroy(); return 0; }
    int lock(uint32_t *phys, void **virt, uint32_t *size) {
        android_atomic_inc(&mLocked);
        doLock(phys, virt, size);
        return 0;
    }
    int unlock() { android_atomic_dec(&mLocked); doUnlock(); return 0; }
    int refCount() { return mRef; }
    void slot7() { slot15(); }
    void slot8() { slot14(); }
    int slot9() { return 0; }
    int slot10() { return 0; }
    void destroy() {
        mBlock->giveBack(this);
        delete this;
    }
    void doLock(uint32_t *phys, void **virt, uint32_t *size) {
        *phys = mBlock->phys + mOffset;
        *virt = mBlock->virt + mOffset;
        *size = mSize;
    }
    void doUnlock() {}
    /* invalidate and clean the CPU's cache */
    void slot14() { cache(ION_IOC_CUSTOM_CACHE_INVALIDATE); }
    void slot15() { cache(ION_IOC_CUSTOM_CACHE_CLEAN); }

    void setSize(uint32_t size) { mSize = size; }
    uint32_t offset() const { return mOffset; }
    uint32_t room() const { return mRoom; }

private:
    void cache(int op) {
        if ((mBlock->flags & 3) == POOL_UNCACHED)
            return;
        if (op == ION_IOC_CUSTOM_CACHE_CLEAN)
            ion_clean_cache(mBlock->ion->handle, mOffset, mSize);
        else
            ion_invalidate_cache(mBlock->ion->handle, mOffset, mSize);
    }

    Block *mBlock;
    uint32_t mOffset, mSize, mRoom;
    int32_t mRef;
    volatile int32_t mLocked;
};

/* want is a multiple of the minimum alignment, and so are all offsets */
Chunk *Block::cut(uint32_t want, uint32_t align)
{
    const uint32_t mask = (1u << align) - 1;
    for (auto it = bySize.lower_bound(std::make_pair(want, 0u)); it != bySize.end(); ++it) {
        uint32_t len = it->first, start = it->second;
        uint32_t pad = -start & mask;
        if (pad > len || len - pad < want)
            continue;
        dropHole(start, len);
        if (pad)
            addHole(start, pad);
        if (len - pad > want)
            addHole(start + pad + want, len - pad - want);
        used += want;
        return new Chunk(this, start + pad, want, want);
    }
    return NULL;
}

void Block::giveBack(Chunk *c)
{
    uint32_t start = c->offset(), len = c->room();
    chunks.erase(start);
    used -= len;
    auto next = holes.lower_bound(start);
    if (next != holes.end() && next->first == start + len) {
        uint32_t n = next->second;
        dropHole(start + len, n);
        len += n;
    }
    auto prev = holes.lower_bound(start);
    if (prev != holes.begin()) {
        --prev;
        if (prev->first + prev->second == start) {
            uint32_t s = prev->first, n = prev->second;
            dropHole(s, n);
            start = s;
            len += n;
        }
    }
    addHole(start, len);
}

static Block *newBlock(uint32_t size, uint32_t flags, bool small)
{
    static const uint32_t cache[] = {
        ION_FLAG_WRITETHROUGH, ION_FLAG_WRITEBACK, ION_FLAG_WRITECOMBINE, ION_FLAG_ACP
    };
    uint32_t f = ION_FLAG_HEAP_SELECT | cache[flags & 3];
    if (flags & POOL_HWWR) f |= ION_FLAG_HWWR;
    if (flags & POOL_USER_MAP) f |= ION_FLAG_USER_MAP;
    if (flags & POOL_256M) f |= ION_FLAG_256M;
    if (flags & POOL_FAST) f |= ION_FLAG_FAST_ALLOC;
    if (flags & POOL_SECURE) f |= ION_FLAG_SECURE;
    ion_buffer *ion = ion_alloc_buffer(size, 0, 0, f);
    if (!ion)
        return NULL;
    Block *b = new Block;
    b->ion = ion;
    b->phys = ion->phys;
    b->virt = ion->virt ? ion->virt : (uint8_t *)ion->phys;
    b->size = size;
    b->flags = flags;
    b->small = small;
    b->used = 0;
    b->addHole(0, size);
    gBlocks.insert(b);
    gSmallBlocks += small;
    return b;
}

static void freeBlock(Block *b)
{
    gBlocks.erase(b);
    gSmallBlocks -= b->small;
    ion_free_buffer(b->ion);
    delete b;
}

static Chunk *cutFrom(bool small, uint32_t want, uint32_t align, uint32_t flags)
{
    for (Block *b : gBlocks) {
        if (b->small != small || (b->flags | DONT_CARE) != (flags | DONT_CARE))
            continue;
        if (Chunk *c = b->cut(want, align))
            return b->chunks[c->offset()] = c;
    }
    return NULL;
}

HwMemHandle *poolAlloc(uint32_t size, uint32_t align, uint32_t flags)
{
    if (size == 0 || size > 0x7fffffffu - LARGE_BLOCK || align > MAX_ALIGN)
        return NULL;
    if (align < MIN_ALIGN)
        align = MIN_ALIGN;
    uint32_t want = (size + (1u << MIN_ALIGN) - 1) & ~((1u << MIN_ALIGN) - 1);

    AutoLock l;
    Chunk *c = NULL;
    if (want <= SMALL_MAX) {
        c = cutFrom(true, want, align, flags);
        if (!c && gSmallBlocks < SMALL_BLOCKS_MAX && newBlock(SMALL_BLOCK, flags, true))
            c = cutFrom(true, want, align, flags);
    }
    if (!c)
        c = cutFrom(false, want, align, flags);
    if (!c) {
        uint32_t len = (want + LARGE_BLOCK - 1) & ~(LARGE_BLOCK - 1);
        if (want > LARGE_BLOCK / 2 && want <= LARGE_BLOCK)
            len = 2 * LARGE_BLOCK;      /* room for a second one */
        if (newBlock(len, flags, false))
            c = cutFrom(false, want, align, flags);
    }
    if (!c) {
        ALOGE("out of memory: %u bytes, flags 0x%x", size, flags);
        poolDump();
        return NULL;
    }
    c->setSize(size);
    return c;
}

void poolShrink()
{
    AutoLock l;
    for (auto it = gBlocks.begin(); it != gBlocks.end();) {
        Block *b = *it++;
        if (b->chunks.empty())
            freeBlock(b);
    }
}

void poolDump()
{
    AutoLock l;
    for (Block *b : gBlocks)
        ALOGD("block 0x%08x %p: %u of %u bytes used in %zu pieces, largest hole %u, flags 0x%x",
              b->phys, b->virt, b->used, b->size, b->chunks.size(),
              b->bySize.empty() ? 0 : b->bySize.rbegin()->first, b->flags);
}

bool poolPhys(const void *virt, uint32_t *phys)
{
    AutoLock l;
    for (Block *b : gBlocks) {
        uint32_t off = (const uint8_t *)virt - b->virt;
        if (off < b->size) {
            *phys = b->phys + off;
            return true;
        }
    }
    return false;
}

bool poolVirt(uint32_t phys, void **virt)
{
    AutoLock l;
    for (Block *b : gBlocks) {
        uint32_t off = phys - b->phys;
        if (off < b->size) {
            *virt = b->virt + off;
            return true;
        }
    }
    return false;
}

HwMemHandle *poolFind(const void *virt)
{
    AutoLock l;
    for (Block *b : gBlocks) {
        uint32_t off = (const uint8_t *)virt - b->virt;
        if (off >= b->size)
            continue;
        auto it = b->chunks.find(off);
        if (it == b->chunks.end())
            return NULL;
        it->second->acquire();
        return it->second;
    }
    return NULL;
}
