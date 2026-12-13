// sysex_ringbuffer.cpp
// Lock-free SPSC ring of length-prefixed SysEx records.

#include "sysex_ringbuffer.h"

#include <atomic>
#include <cstring>
#include <new>
#include <vector>

namespace {

struct Header {
    uint32_t len;    // kWrap marks the unused tail before a wrap
    uint32_t pad;
    uint64_t time_ns;
};

constexpr uint32_t kWrap = 0xFFFFFFFFu;
constexpr uint64_t kAlign = 8;

uint64_t record_size(int len) {
    return (sizeof(Header) + (uint64_t) len + kAlign - 1) & ~(kAlign - 1);
}

}  // namespace

// Positions are byte counts since creation; the offset is position % cap.
// A record never wraps: when it does not fit before the end, the producer
// skips the tail, marking it with kWrap when a header fits there.
struct MH_SysExRing {
    std::vector<unsigned char> buf;
    uint64_t cap = 0;
    std::atomic<uint64_t> write{0};
    std::atomic<uint64_t> read{0};
    uint64_t peeked = 0;  // consumer only: size of the record peek returned
};

extern "C" {

MH_SysExRing* mh_sysex_ring_create(int capacity_bytes) {
    if (capacity_bytes < (int) (2 * sizeof(Header))) return nullptr;
    auto* ring = new (std::nothrow) MH_SysExRing();
    if (!ring) return nullptr;
    ring->cap = (uint64_t) capacity_bytes & ~(kAlign - 1);
    try {
        ring->buf.resize((size_t) ring->cap);
    } catch (...) {
        delete ring;
        return nullptr;
    }
    return ring;
}

void mh_sysex_ring_free(MH_SysExRing* ring) {
    delete ring;
}

int mh_sysex_ring_push(MH_SysExRing* ring, const unsigned char* data, int len,
                       uint64_t time_ns) {
    if (!ring || !data || len <= 0) return 0;
    const uint64_t need = record_size(len);
    uint64_t w = ring->write.load(std::memory_order_relaxed);
    const uint64_t r = ring->read.load(std::memory_order_acquire);
    uint64_t off = w % ring->cap;
    const uint64_t tail = ring->cap - off;
    const uint64_t skip = tail < need ? tail : 0;
    if (need > ring->cap || w + skip + need - r > ring->cap) return 0;

    if (skip) {
        if (tail >= sizeof(Header)) {
            Header h{kWrap, 0, 0};
            std::memcpy(ring->buf.data() + off, &h, sizeof h);
        }
        w += skip;
        off = 0;
    }
    Header h{(uint32_t) len, 0, time_ns};
    std::memcpy(ring->buf.data() + off, &h, sizeof h);
    std::memcpy(ring->buf.data() + off + sizeof h, data, (size_t) len);
    ring->write.store(w + need, std::memory_order_release);
    return 1;
}

int mh_sysex_ring_peek(MH_SysExRing* ring, const unsigned char** data,
                       int* len, uint64_t* time_ns) {
    if (!ring) return 0;
    uint64_t r = ring->read.load(std::memory_order_relaxed);
    const uint64_t w = ring->write.load(std::memory_order_acquire);
    for (;;) {
        if (r == w) {
            ring->read.store(r, std::memory_order_release);
            return 0;
        }
        const uint64_t off = r % ring->cap;
        const uint64_t tail = ring->cap - off;
        Header h{};
        if (tail >= sizeof h)
            std::memcpy(&h, ring->buf.data() + off, sizeof h);
        if (tail < sizeof h || h.len == kWrap) {
            r += tail;
            continue;
        }
        // Skipped tails are released to the producer now.
        ring->read.store(r, std::memory_order_release);
        ring->peeked = record_size((int) h.len);
        if (data) *data = ring->buf.data() + off + sizeof h;
        if (len) *len = (int) h.len;
        if (time_ns) *time_ns = h.time_ns;
        return 1;
    }
}

void mh_sysex_ring_pop(MH_SysExRing* ring) {
    if (!ring || ring->peeked == 0) return;
    const uint64_t r = ring->read.load(std::memory_order_relaxed);
    ring->read.store(r + ring->peeked, std::memory_order_release);
    ring->peeked = 0;
}

}  // extern "C"
