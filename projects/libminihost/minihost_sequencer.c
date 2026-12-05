// minihost_sequencer.c
// Note generation for the `sequencer` project node; see minihost_sequencer.h.

#include "minihost_sequencer.h"

#include <math.h>
#include <string.h>

static const int SCALE_MAJOR[]  = { 0, 2, 4, 5, 7, 9, 11 };
static const int SCALE_MINOR[]  = { 0, 2, 3, 5, 7, 8, 10 };
static const int SCALE_DORIAN[] = { 0, 2, 3, 5, 7, 9, 10 };
static const int SCALE_MAJ_P[]  = { 0, 2, 4, 7, 9 };
static const int SCALE_MIN_P[]  = { 0, 3, 5, 7, 10 };
static const int SCALE_CHROM[]  = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 };

static const int* scale_degrees(int s, int* count)
{
    switch (s)
    {
    case MH_SEQ_SCALE_MAJOR:            *count = 7;  return SCALE_MAJOR;
    case MH_SEQ_SCALE_DORIAN:           *count = 7;  return SCALE_DORIAN;
    case MH_SEQ_SCALE_MAJOR_PENTATONIC: *count = 5;  return SCALE_MAJ_P;
    case MH_SEQ_SCALE_MINOR_PENTATONIC: *count = 5;  return SCALE_MIN_P;
    case MH_SEQ_SCALE_CHROMATIC:        *count = 12; return SCALE_CHROM;
    case MH_SEQ_SCALE_MINOR:
    default:                            *count = 7;  return SCALE_MINOR;
    }
}

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static double clampd(double v, double lo, double hi, double fallback)
{
    if (!isfinite(v)) return fallback;
    return v < lo ? lo : v > hi ? hi : v;
}

void mh_sequencer_params_default(MH_SequencerParams* p)
{
    memset(p, 0, sizeof *p);
    p->steps   = 16;
    p->rate    = 0.25;
    p->root    = 48;
    p->scale   = MH_SEQ_SCALE_MINOR;
    p->octaves = 2;
    p->density = 0.7;
    p->gate    = 0.5;
    p->vel_min = 70;
    p->vel_max = 110;
    p->mutate  = 0.0;
    p->seed    = 1;
    p->channel = 1;
    p->rhythm  = MH_SEQ_RHYTHM_RANDOM;
    p->hits    = 4;
    p->rotate  = 0;
    p->pitch   = MH_SEQ_PITCH_SCALE;
    p->note    = 36;
}

void mh_sequencer_clamp(MH_SequencerParams* p)
{
    p->steps   = clampi(p->steps, 1, 64);
    p->rate    = clampd(p->rate, 1.0 / 16.0, 4.0, 0.25);
    p->root    = clampi(p->root, 0, 127);
    p->octaves = clampi(p->octaves, 1, 4);
    p->density = clampd(p->density, 0.0, 1.0, 0.7);
    p->gate    = clampd(p->gate, 0.01, 1.0, 0.5);
    p->vel_min = clampi(p->vel_min, 1, 127);
    p->vel_max = clampi(p->vel_max, p->vel_min, 127);
    p->mutate  = clampd(p->mutate, 0.0, 1.0, 0.0);
    p->channel = clampi(p->channel, 1, 16);
    if (p->scale < MH_SEQ_SCALE_MAJOR || p->scale > MH_SEQ_SCALE_CHROMATIC)
        p->scale = MH_SEQ_SCALE_MINOR;
    if (p->rhythm < MH_SEQ_RHYTHM_RANDOM || p->rhythm > MH_SEQ_RHYTHM_STEPS)
        p->rhythm = MH_SEQ_RHYTHM_RANDOM;
    if (p->pitch < MH_SEQ_PITCH_SCALE || p->pitch > MH_SEQ_PITCH_STEPS)
        p->pitch = MH_SEQ_PITCH_SCALE;
    p->hits   = clampi(p->hits, 0, p->steps);
    p->rotate = ((p->rotate % p->steps) + p->steps) % p->steps;
    p->note   = clampi(p->note, 0, 127);
    p->mute   = p->mute != 0;
    p->solo   = p->solo != 0;
    if (p->steps < 64) p->cells &= (1ull << p->steps) - 1;
    for (int i = 0; i < 64; ++i)
    {
        if (p->cell_velocity[i] > 127) p->cell_velocity[i] = 127;
        if (p->cell_note[i] > 127) p->cell_note[i] = 127;
    }
}

static uint64_t splitmix(uint64_t x)
{
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

// Uniform in [0, 1).
static double unit(uint64_t seed, uint64_t key, uint64_t salt)
{
    return (double) (splitmix(splitmix(seed) ^ splitmix(key * 8 + salt)) >> 11)
           * 0x1.0p-53;
}

static MH_SequencerStep step_of(const MH_SequencerParams* p, int64_t step)
{
    const int64_t steps = p->steps;
    const int64_t pos = step % steps;
    uint64_t key = (uint64_t) pos;
    if (p->mutate > 0.0 && unit(p->seed, (uint64_t) step, 7) < p->mutate)
        key = (uint64_t) (steps + step);   // this occurrence only

    MH_SequencerStep s;
    if (p->rhythm == MH_SEQ_RHYTHM_EUCLIDEAN)
        s.on = ((pos + p->rotate) % steps) * p->hits % steps < p->hits;
    else if (p->rhythm == MH_SEQ_RHYTHM_STEPS)
        s.on = (int) ((p->cells >> pos) & 1u);
    else
        s.on = unit(p->seed, key, 1) < p->density;

    if (p->pitch == MH_SEQ_PITCH_FIXED)
        s.note = p->note;
    else if (p->pitch == MH_SEQ_PITCH_STEPS)
        s.note = p->cell_note[pos];
    else
    {
        int count = 0;
        const int* degrees = scale_degrees(p->scale, &count);
        const int range = count * p->octaves;
        int d = (int) (unit(p->seed, key, 2) * range);
        if (d > range - 1) d = range - 1;
        s.note = clampi(p->root + 12 * (d / count) + degrees[d % count], 0, 127);
    }
    const int lo = p->vel_min, hi = p->vel_max;
    const int v = lo + (int) (unit(p->seed, key, 3) * (hi - lo + 1));
    s.velocity = p->cell_velocity[pos] ? p->cell_velocity[pos] : (v < hi ? v : hi);
    return s;
}

MH_SequencerStep mh_sequencer_step(const MH_SequencerParams* p, int64_t step)
{
    MH_SequencerParams c = *p;
    mh_sequencer_clamp(&c);
    return step_of(&c, step < 0 ? 0 : step);
}

static void put(MH_MidiEvent* out, int capacity, int* n, int64_t at, int64_t s0,
                unsigned char status, int d1, int d2)
{
    if (*n < capacity)
    {
        out[*n].sample_offset = (int) (at - s0);
        out[*n].status = status;
        out[*n].data1  = (unsigned char) d1;
        out[*n].data2  = (unsigned char) d2;
    }
    ++*n;
}

int mh_sequencer_events(const MH_SequencerParams* p, double sample_rate,
                        double bpm, int64_t s0, int64_t s1,
                        MH_MidiEvent* out, int capacity)
{
    if (!(bpm > 0.0) || !(sample_rate > 0.0) || s1 <= s0) return 0;
    MH_SequencerParams c = *p;
    mh_sequencer_clamp(&c);
    if (c.mute) return 0;
    const double step = c.rate * 60.0 * sample_rate / bpm;
    if (!(step >= 1.0) || !isfinite(step)) return 0;
    const unsigned char ch = (unsigned char) (c.channel - 1);

    int n = 0;
    // The earliest step whose note-off can still fall in [s0, s1).
    int64_t i = (int64_t) floor((double) s0 / step - c.gate) - 1;
    if (i < 0) i = 0;
    for (;; ++i)
    {
        const int64_t on = llround((double) i * step);
        if (on >= s1) break;
        const MH_SequencerStep st = step_of(&c, i);
        if (!st.on) continue;
        int64_t off = llround(((double) i + c.gate) * step);
        if (off <= on) off = on + 1;   // a note lasts at least one sample
        if (on >= s0)
            put(out, capacity, &n, on, s0, (unsigned char) (0x90 | ch),
                st.note, st.velocity);
        if (off >= s0 && off < s1)
            put(out, capacity, &n, off, s0, (unsigned char) (0x80 | ch), st.note, 0);
    }
    return n;
}

// Insertion sort by (sample, note-off first). Stable, so each lane keeps
// its order; blocks hold few events, and it needs no allocation.
static int is_on(const MH_MidiEvent* e) { return (e->status & 0xF0) == 0x90; }

int mh_sequencer_lanes_events(const MH_SequencerParams* lanes, int num_lanes,
                              double sample_rate, double bpm,
                              int64_t s0, int64_t s1,
                              MH_MidiEvent* out, int capacity)
{
    int any_solo = 0;
    for (int k = 0; k < num_lanes; ++k) any_solo |= lanes[k].solo != 0;
    int total = 0;
    for (int k = 0; k < num_lanes; ++k)
    {
        if (any_solo && !lanes[k].solo) continue;
        const int room = capacity > total ? capacity - total : 0;
        total += mh_sequencer_events(&lanes[k], sample_rate, bpm, s0, s1,
                                     room ? out + total : out, room);
    }
    if (total > capacity) return total;
    for (int i = 1; i < total; ++i)
    {
        const MH_MidiEvent e = out[i];
        int j = i;
        while (j > 0 && (out[j - 1].sample_offset > e.sample_offset
                         || (out[j - 1].sample_offset == e.sample_offset
                             && is_on(&out[j - 1]) && !is_on(&e))))
        {
            out[j] = out[j - 1];
            --j;
        }
        out[j] = e;
    }
    return total;
}
