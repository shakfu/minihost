// sysex_ringbuffer.h
// Lock-free single-producer single-consumer ring of variable-length SysEx
// messages, each stored contiguously with its arrival time.
//
// Thread Safety:
//   - push(): producer thread only
//   - peek()/pop(): consumer thread only
//   - create()/free(): not thread-safe, call before/after use
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MH_SysExRing MH_SysExRing;

// capacity_bytes bounds the bytes queued at once, headers included. A
// message larger than about capacity_bytes / 2 may never fit. Returns NULL
// on failure.
MH_SysExRing* mh_sysex_ring_create(int capacity_bytes);
void mh_sysex_ring_free(MH_SysExRing* ring);

// Copy a message in. Returns 1, or 0 if it does not fit now.
int mh_sysex_ring_push(MH_SysExRing* ring, const unsigned char* data, int len,
                       uint64_t time_ns);

// Borrow the oldest message without removing it. The pointer is valid until
// pop. Returns 1, or 0 if the ring is empty.
int mh_sysex_ring_peek(MH_SysExRing* ring, const unsigned char** data,
                       int* len, uint64_t* time_ns);

// Remove the message the last successful peek returned.
void mh_sysex_ring_pop(MH_SysExRing* ring);

#ifdef __cplusplus
}
#endif
