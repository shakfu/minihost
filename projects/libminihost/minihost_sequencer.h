// minihost_sequencer.h
// Note generation for the `sequencer` and `step_sequencer` project nodes,
// shared by the desktop app and the Python renderer so both produce the
// same notes.
//
// Each step's on/off decision, note and velocity is hashed from
// (seed, step), so any sample range can be generated on its own: live
// chunks, loop wraps and offline blocks agree. No function allocates or
// locks; all are safe on the audio thread.

#pragma once
#include <stdint.h>

#include "minihost.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum MH_SequencerScale {
    MH_SEQ_SCALE_MAJOR = 0,
    MH_SEQ_SCALE_MINOR,
    MH_SEQ_SCALE_DORIAN,
    MH_SEQ_SCALE_MAJOR_PENTATONIC,
    MH_SEQ_SCALE_MINOR_PENTATONIC,
    MH_SEQ_SCALE_CHROMATIC
} MH_SequencerScale;

typedef enum MH_SequencerRhythm {
    MH_SEQ_RHYTHM_RANDOM = 0,    // a step plays with probability `density`
    MH_SEQ_RHYTHM_EUCLIDEAN,     // `hits` spread evenly over `steps`
    MH_SEQ_RHYTHM_STEPS          // step i plays if bit i of `cells` is set
} MH_SequencerRhythm;

typedef enum MH_SequencerPitch {
    MH_SEQ_PITCH_SCALE = 0,      // a degree of `scale` above `root`
    MH_SEQ_PITCH_FIXED,          // `note` on every hit
    MH_SEQ_PITCH_STEPS           // step i plays cell_note[i]
} MH_SequencerPitch;

typedef struct MH_SequencerParams {
    int      steps;     // pattern length, 1-64; it repeats unless mutated
    double   rate;      // step length in beats, 1/16-4 (0.25 = 1/16 note)
    int      root;      // MIDI note of scale degree 0
    int      scale;     // MH_SequencerScale
    int      octaves;   // pitch range above root, 1-4
    double   density;   // random rhythm: probability a step plays, 0-1
    double   gate;      // note length as a fraction of a step, 0.01-1
    int      vel_min;   // 1-127
    int      vel_max;   // vel_min-127
    double   mutate;    // probability one occurrence of a step varies, 0-1
    uint32_t seed;
    int      channel;   // 1-16
    int      rhythm;    // MH_SequencerRhythm
    int      hits;      // euclidean rhythm: 0-steps
    int      rotate;    // euclidean rhythm: 0-(steps-1) after clamping
    int      pitch;     // MH_SequencerPitch
    int      note;      // fixed pitch: 0-127
    uint64_t cells;     // steps rhythm: bit i = step i plays
    unsigned char cell_velocity[64];  // nonzero replaces the generated velocity
    unsigned char cell_note[64];      // steps pitch: 0-127
    int      mute;      // nonzero: the lane plays nothing
    int      solo;      // nonzero: in mh_sequencer_lanes_events, only soloed lanes play
} MH_SequencerParams;

#define MH_SEQUENCER_MAX_STEPS 64

typedef struct MH_SequencerStep {
    int on;        // nonzero if the step plays
    int note;      // 0-127
    int velocity;  // 1-127
} MH_SequencerStep;

// Fills *p with the defaults: 16 steps of 1/16, C3 minor over 2 octaves,
// density 0.7, gate 0.5, velocity 70-110, seed 1, channel 1, random
// rhythm (4 hits, no rotation, if switched to euclidean), scale pitch
// (note 36 if switched to fixed).
void mh_sequencer_params_default(MH_SequencerParams* p);

// Clamps every field to its range. A non-finite double takes its default;
// an unknown enum value takes the default mode (minor scale). `rotate` is
// reduced modulo `steps`; cells past `steps` are cleared.
void mh_sequencer_clamp(MH_SequencerParams* p);

// The step at absolute index `step` (>= 0), ignoring `mute`. Fields of
// *p are clamped on a copy first.
MH_SequencerStep mh_sequencer_step(const MH_SequencerParams* p, int64_t step);

// Note-ons and note-offs at absolute transport samples [s0, s1), none if
// `mute` is set (`solo` is ignored), in time order, a note-off before a
// note-on at one sample, so a repeated note retriggers. Every note lasts at least one sample.
// sample_offset is relative to s0. Writes at most `capacity` events and
// returns the total; if it exceeds `capacity`, split the range and call
// again. Fields of *p are clamped on a copy first.
int mh_sequencer_events(const MH_SequencerParams* p, double sample_rate,
                        double bpm, int64_t s0, int64_t s1,
                        MH_MidiEvent* out, int capacity);

// The events of several lanes, merged: as mh_sequencer_events gives for
// each, in time order with note-offs first at one sample. Same capacity
// rule. Each lane uses its own channel. If any lane has `solo`, lanes
// without it play nothing; a muted lane plays nothing even if soloed.
int mh_sequencer_lanes_events(const MH_SequencerParams* lanes, int num_lanes,
                              double sample_rate, double bpm,
                              int64_t s0, int64_t s1,
                              MH_MidiEvent* out, int capacity);

#ifdef __cplusplus
}
#endif
