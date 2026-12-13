// MH_SysExPool and MH_SysExRing: framing checks, capacity, index encoding,
// ring wrap-around, and a two-thread run of the ring. Built with ASan and
// UBSan, so a read or write past either buffer aborts.
// Built and run by `make native-tests`.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#include "minihost.h"
#include "sysex_ringbuffer.h"

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

// A valid message of `len` bytes whose body encodes `seed`.
std::vector<unsigned char> message(int len, int seed) {
    std::vector<unsigned char> m((size_t) len);
    m[0] = 0xF0;
    for (int i = 1; i < len - 1; ++i) m[(size_t) i] = (unsigned char) ((seed + i) & 0x7F);
    m[(size_t) len - 1] = 0xF7;
    return m;
}

void pool_framing() {
    MH_SysExPool* pool = mh_sysex_pool_create(8, 64);
    const unsigned char no_end[] = {0xF0, 0x01, 0x02};
    const unsigned char no_start[] = {0x01, 0x02, 0xF7};
    const unsigned char high_byte[] = {0xF0, 0x90, 0xF7};
    const unsigned char shortest[] = {0xF0, 0xF7};
    check(mh_sysex_pool_add(pool, no_end, 3) == -1, "missing 0xF7 is malformed");
    check(mh_sysex_pool_add(pool, no_start, 3) == -1, "missing 0xF0 is malformed");
    check(mh_sysex_pool_add(pool, high_byte, 3) == -1, "data byte >= 0x80 is malformed");
    check(mh_sysex_pool_add(pool, shortest, 1) == -1, "length 1 is malformed");
    check(mh_sysex_pool_add(pool, shortest, 2) == 0, "F0 F7 is the shortest message");
    check(mh_sysex_pool_count(pool) == 1, "malformed messages are not stored");
    mh_sysex_pool_free(pool);
}

void pool_capacity() {
    MH_SysExPool* pool = mh_sysex_pool_create(3, 20);
    const auto a = message(8, 1), b = message(8, 2), c = message(5, 3);
    check(mh_sysex_pool_add(pool, a.data(), 8) == 0, "first index is 0");
    check(mh_sysex_pool_add(pool, b.data(), 8) == 1, "second index is 1");
    check(mh_sysex_pool_add(pool, c.data(), 5) == -2, "bytes full: 21 > 20");
    const auto d = message(4, 4);
    check(mh_sysex_pool_add(pool, d.data(), 4) == 2, "exactly fills the bytes");
    const unsigned char two[] = {0xF0, 0xF7};
    check(mh_sysex_pool_add(pool, two, 2) == -2, "messages full");

    const unsigned char* data = nullptr;
    int len = 0;
    check(mh_sysex_pool_get(pool, 1, &data, &len) == 1 && len == 8
              && std::memcmp(data, b.data(), 8) == 0,
          "get returns the bytes added");
    check(mh_sysex_pool_get(pool, 3, &data, &len) == 0, "index past count fails");
    check(mh_sysex_pool_get(pool, -1, &data, &len) == 0, "negative index fails");

    mh_sysex_pool_clear(pool);
    check(mh_sysex_pool_count(pool) == 0, "clear empties the pool");
    check(mh_sysex_pool_get(pool, 0, &data, &len) == 0, "clear invalidates indices");
    check(mh_sysex_pool_add(pool, a.data(), 8) == 0, "clear frees the room");
    mh_sysex_pool_free(pool);
}

void event_index() {
    for (int index : {0, 1, 255, 256, 4097, MH_SYSEX_MAX_MESSAGES - 1}) {
        const MH_MidiEvent ev = mh_sysex_event(17, index);
        check(ev.status == MH_MIDI_SYSEX && ev.sample_offset == 17,
              "sysex event carries status and offset");
        check(mh_sysex_event_index(&ev) == index, "index survives the 16-bit encoding");
    }
    MH_MidiEvent note{0, 0x90, 60, 100};
    check(mh_sysex_event_index(&note) == -1, "a note is not a sysex event");
    check(mh_sysex_pool_create(1, 1) == nullptr, "max_bytes < 2 is refused");
}

void ring_wrap() {
    // 256 bytes: records of 16 + 100 rounded to 120 bytes force a wrap
    // on the third push after two pops.
    MH_SysExRing* ring = mh_sysex_ring_create(256);
    const unsigned char* data;
    int len;
    uint64_t t;
    check(mh_sysex_ring_peek(ring, &data, &len, &t) == 0, "new ring is empty");
    for (int round = 0; round < 50; ++round) {
        const auto m = message(100, round);
        check(mh_sysex_ring_push(ring, m.data(), 100, (uint64_t) round) == 1, "push fits");
        check(mh_sysex_ring_peek(ring, &data, &len, &t) == 1 && len == 100
                  && t == (uint64_t) round && std::memcmp(data, m.data(), 100) == 0,
              "peek returns the message pushed, across wraps");
        mh_sysex_ring_pop(ring);
    }
    const auto big = message(300, 0);
    check(mh_sysex_ring_push(ring, big.data(), 300, 0) == 0, "larger than the ring");
    const auto m = message(100, 0);
    check(mh_sysex_ring_push(ring, m.data(), 100, 0) == 1, "first of two fits");
    check(mh_sysex_ring_push(ring, m.data(), 100, 0) == 1, "second of two fits");
    check(mh_sysex_ring_push(ring, m.data(), 100, 0) == 0, "third does not");
    mh_sysex_ring_free(ring);
}

void ring_threads() {
    MH_SysExRing* ring = mh_sysex_ring_create(4096);
    constexpr int kCount = 200000;
    std::thread producer([ring] {
        for (int i = 0; i < kCount; ++i) {
            const int len = 2 + (i * 37) % 600;
            const auto m = message(len, i);
            while (!mh_sysex_ring_push(ring, m.data(), len, (uint64_t) i))
                std::this_thread::yield();
        }
    });
    int bad = 0;
    for (int i = 0; i < kCount; ++i) {
        const unsigned char* data;
        int len;
        uint64_t t;
        while (!mh_sysex_ring_peek(ring, &data, &len, &t))
            std::this_thread::yield();
        const int want_len = 2 + (i * 37) % 600;
        const auto want = message(want_len, i);
        if (t != (uint64_t) i || len != want_len
            || std::memcmp(data, want.data(), (size_t) len) != 0)
            ++bad;
        mh_sysex_ring_pop(ring);
    }
    producer.join();
    check(bad == 0, "every message arrives intact and in order across threads");
    mh_sysex_ring_free(ring);
}

}  // namespace

int main() {
    pool_framing();
    pool_capacity();
    event_index();
    ring_wrap();
    ring_threads();
    if (failures) {
        std::printf("sysex: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("sysex: ok\n");
    return 0;
}
