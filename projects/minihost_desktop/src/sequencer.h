// sequencer.h
//
// Desktop names and adapters for SequencerParams. Note generation lives in
// libminihost (minihost_sequencer.h), shared with the Python renderer.

#pragma once

#include "project.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <utility>

namespace minihost_desktop::project {

// Project-file names, indexed by MH_SequencerScale, MH_SequencerRhythm and
// MH_SequencerPitch.
inline const juce::StringArray& scaleNames()
{
    static const juce::StringArray names{ "major", "minor", "dorian",
        "major_pentatonic", "minor_pentatonic", "chromatic" };
    return names;
}
inline const juce::StringArray& rhythmNames()
{
    static const juce::StringArray names{ "random", "euclidean", "steps" };
    return names;
}
inline const juce::StringArray& pitchNames()
{
    static const juce::StringArray names{ "scale", "fixed", "steps" };
    return names;
}

inline void clampSequencerParams(SequencerParams& p) { mh_sequencer_clamp(&p); }

// Step lengths offered in the dialog, in beats.
inline const std::array<std::pair<const char*, double>, 6>& sequencerRates()
{
    static const std::array<std::pair<const char*, double>, 6> rates{ {
        { "1/4", 1.0 }, { "1/8", 0.5 }, { "1/8T", 1.0 / 3.0 },
        { "1/16", 0.25 }, { "1/16T", 1.0 / 6.0 }, { "1/32", 0.125 } } };
    return rates;
}

inline MH_SequencerStep sequencerStep(const SequencerParams& p, long long step)
{
    return mh_sequencer_step(&p, (int64_t) step);
}

// Calls emit(sample_position, event) for every event
// mh_sequencer_lanes_events gives in [s0, s1). Allocation-free: a range
// with more events than the stack buffer holds is split in two, which
// gives the same events.
template <class Emit>
void sequencerLanesEvents(const SequencerParams* lanes, int num_lanes,
                          double sample_rate, double bpm,
                          long long s0, long long s1, Emit&& emit)
{
    MH_MidiEvent buf[256];
    const int n = mh_sequencer_lanes_events(lanes, num_lanes, sample_rate, bpm,
                                            s0, s1, buf, 256);
    if (n > 256 && s1 - s0 > 1)
    {
        const long long mid = s0 + (s1 - s0) / 2;
        sequencerLanesEvents(lanes, num_lanes, sample_rate, bpm, s0, mid, emit);
        sequencerLanesEvents(lanes, num_lanes, sample_rate, bpm, mid, s1, emit);
        return;
    }
    for (int k = 0; k < std::min(n, 256); ++k)
    {
        MH_MidiEvent e = buf[k];
        const long long at = s0 + e.sample_offset;
        e.sample_offset = 0;
        emit(at, e);
    }
}

template <class Emit>
void sequencerEvents(const SequencerParams& p, double sample_rate, double bpm,
                     long long s0, long long s1, Emit&& emit)
{
    sequencerLanesEvents(&p, 1, sample_rate, bpm, s0, s1, emit);
}

} // namespace minihost_desktop::project
