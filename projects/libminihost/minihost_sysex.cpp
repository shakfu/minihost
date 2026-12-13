// minihost_sysex.cpp
// MH_SysExPool: a fixed-capacity arena of SysEx messages for one block.
// No JUCE, so the native tests can build it alone.

#include "minihost.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <new>
#include <vector>

struct MH_SysExPool
{
    std::vector<unsigned char> bytes;   // capacity fixed at create
    std::vector<int> start, length;     // per message
    int used = 0;                       // bytes in use
    int count = 0;                      // messages in use
};

extern "C" MH_SysExPool* mh_sysex_pool_create(int max_messages, int max_bytes)
{
    if (max_bytes < 2) return nullptr;
    max_messages = std::clamp(max_messages, 1, MH_SYSEX_MAX_MESSAGES);
    try
    {
        auto pool = std::make_unique<MH_SysExPool>();
        pool->bytes.resize((size_t) max_bytes);
        pool->start.resize((size_t) max_messages);
        pool->length.resize((size_t) max_messages);
        return pool.release();
    }
    catch (const std::bad_alloc&)
    {
        return nullptr;
    }
}

extern "C" void mh_sysex_pool_free(MH_SysExPool* pool)
{
    delete pool;
}

extern "C" void mh_sysex_pool_clear(MH_SysExPool* pool)
{
    if (!pool) return;
    pool->used = 0;
    pool->count = 0;
}

extern "C" int mh_sysex_pool_add(MH_SysExPool* pool, const unsigned char* data, int len)
{
    if (!pool || !data || len < 2 || len > MH_SYSEX_MAX_LEN) return -1;
    if (data[0] != 0xF0 || data[len - 1] != 0xF7) return -1;
    for (int i = 1; i < len - 1; ++i)
        if (data[i] >= 0x80) return -1;
    if (pool->count >= (int) pool->start.size()
        || len > (int) pool->bytes.size() - pool->used)
        return -2;
    std::memcpy(pool->bytes.data() + pool->used, data, (size_t) len);
    pool->start[(size_t) pool->count] = pool->used;
    pool->length[(size_t) pool->count] = len;
    pool->used += len;
    return pool->count++;
}

extern "C" int mh_sysex_pool_get(const MH_SysExPool* pool, int index,
                                 const unsigned char** data, int* len)
{
    if (!pool || index < 0 || index >= pool->count) return 0;
    if (data) *data = pool->bytes.data() + pool->start[(size_t) index];
    if (len) *len = pool->length[(size_t) index];
    return 1;
}

extern "C" int mh_sysex_pool_count(const MH_SysExPool* pool)
{
    return pool ? pool->count : 0;
}

extern "C" MH_MidiEvent mh_sysex_event(int sample_offset, int index)
{
    MH_MidiEvent ev;
    ev.sample_offset = sample_offset;
    ev.status = MH_MIDI_SYSEX;
    ev.data1 = (unsigned char) (index & 0xFF);
    ev.data2 = (unsigned char) ((index >> 8) & 0xFF);
    return ev;
}

extern "C" int mh_sysex_event_index(const MH_MidiEvent* ev)
{
    if (!ev || ev->status != MH_MIDI_SYSEX) return -1;
    return ev->data1 | (ev->data2 << 8);
}
