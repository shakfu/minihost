#include <nanobind/nanobind.h>
#include <nanobind/stl/string.h>
#include <nanobind/stl/vector.h>
#include <nanobind/stl/optional.h>
#include <nanobind/ndarray.h>
#include <string>
#include <unordered_map>
#include <vector>
#include <stdexcept>
#include <cstring>
#include <mutex>
#include <functional>
#include <cstdint>
#include <climits>
#include <fstream>
#include <algorithm>
#include <cmath>
#include <memory>

#include <juce_core/juce_core.h>
#include <juce_audio_basics/juce_audio_basics.h>

#include "minihost.h"
#include "minihost_chain.h"
#include "minihost_graph.h"
#include "minihost_graph_v2.h"
#include "minihost_audio.h"
#include "minihost_audiofile.h"
#include "minihost_midi.h"
#include "minihost_osc.h"
#include "minihost_vstpreset.h"
#include "minihost_sequencer.h"
#include "MidiFile.h"

namespace nb = nanobind;
using namespace nb::literals;

// -- live-object registry --------------------------------------------------
//
// Python's atexit handler stops the native plugin thread and deletes the
// JUCE MessageManager. Anything still open at that point is destroyed
// afterwards, during interpreter finalization, with neither of those alive
// -- which hangs on Linux. Every wrapper that owns a native handle
// registers a closer here and the atexit handler runs them first.
//
// Newest first. A device is always created after the chain it drives and a
// chain after the plugins it points into, so reverse creation order tears
// down owners before the things they borrow, with no per-type ordering
// table to keep in step.
namespace {

std::mutex g_live_mutex;
std::vector<std::pair<std::uint64_t, std::function<void()>>> g_live;
std::uint64_t g_live_next_id = 1;

std::uint64_t live_register(std::function<void()> closer)
{
    std::lock_guard<std::mutex> lock(g_live_mutex);
    const std::uint64_t id = g_live_next_id++;
    g_live.emplace_back(id, std::move(closer));
    return id;
}

void live_unregister(std::uint64_t id)
{
    std::lock_guard<std::mutex> lock(g_live_mutex);
    for (auto it = g_live.begin(); it != g_live.end(); ++it) {
        if (it->first == id) { g_live.erase(it); return; }
    }
}

void live_close_all()
{
    std::vector<std::pair<std::uint64_t, std::function<void()>>> snapshot;
    {
        std::lock_guard<std::mutex> lock(g_live_mutex);
        snapshot.swap(g_live);
    }
    // Outside the lock: a closer may destroy something that unregisters.
    for (auto it = snapshot.rbegin(); it != snapshot.rend(); ++it) {
        try { it->second(); } catch (...) {}
    }
}

// Declared last in an owning wrapper, so it is constructed after everything
// its closer touches and destroyed first. Construction-order alone gives the
// exception safety: a constructor body that throws still unwinds this member,
// which unregisters.
class LiveEntry {
public:
    LiveEntry() = default;
    explicit LiveEntry(std::function<void()> closer)
        : id_(live_register(std::move(closer))) {}
    ~LiveEntry() { if (id_ != 0) live_unregister(id_); }

    LiveEntry(const LiveEntry&) = delete;
    LiveEntry& operator=(const LiveEntry&) = delete;

private:
    std::uint64_t id_ = 0;
};

} // namespace

// Thin wrapper around juce::AudioBuffer<float> exposed to Python as
// minihost.AudioBuffer. The wrapper enforces the contiguous-memory
// invariant by only ever calling the (channels, frames) constructor of
// juce::AudioBuffer (never setDataToReferTo). This guarantees the data
// pointer is one big block of channels*frames floats laid out planar
// (row-major: ch0..., ch1..., ...), which is what nb::ndarray<float,
// nb::shape<-1, -1>, nb::c_contig> expects.
// Planar audio buffer backed by juce::AudioBuffer<T>. Instantiated for
// float (exposed as Python `AudioBuffer`) and double (`AudioBufferD`); the
// double instantiation completes the numpy-optional story for float64
// (e.g. feeding Plugin.process_double without numpy).
template <typename T>
class MhAudioBufferT {
public:
    using Sample = T;

    MhAudioBufferT(int channels, int frames)
        : buf_(juce::jmax(1, checked_size(channels, "channels")),
               checked_size(frames, "frames"))
    {
        // juce::AudioBuffer leaves memory uninitialized; explicit clear so
        // freshly constructed buffers are deterministic (zero-filled).
        buf_.clear();
    }

    // Non-owning view constructor: alias an existing, externally-owned
    // contiguous channel block (JUCE's setDataToReferTo neither copies nor
    // frees the referenced data). Because the parent's channels are laid out
    // planar and contiguous, a contiguous channel range is itself a valid
    // contiguous planar block, so the c_contig invariant carries over. The
    // caller MUST keep the backing memory alive for the view's lifetime
    // (the Python binding does this via nanobind keep_alive).
    struct AliasTag {};
    MhAudioBufferT(AliasTag, T* const* channelPtrs, int numChannels, int numFrames)
    {
        buf_.setDataToReferTo(const_cast<T**>(channelPtrs), numChannels, numFrames);
    }

    int channels() const { return buf_.getNumChannels(); }
    int frames()   const { return buf_.getNumSamples(); }
    T*       data()       { return buf_.getWritePointer(0); }
    const T* data() const { return buf_.getReadPointer(0); }

    // JUCE's isClear flag lets clear() make later ops (magnitude, applyGain,
    // addFrom, reverse, ...) skip the data, and only JUCE's own write
    // accessors reset it. Writes through as_ndarray, DLPack or a channel view
    // bypass those, so after b.clear() the ops ignored data written that
    // way. The flag is dropped on every access instead.
    juce::AudioBuffer<T>&       juce()       { buf_.setNotClear(); return buf_; }
    const juce::AudioBuffer<T>& juce() const { buf_.setNotClear(); return buf_; }

private:
    // Negative sizes used to be clamped: AudioBuffer(-3, 5) was (1, 5).
    static int checked_size(int n, const char* what) {
        if (n < 0)
            throw nb::value_error((std::string(what) + " must be >= 0, got " +
                                   std::to_string(n)).c_str());
        return n;
    }

    mutable juce::AudioBuffer<T> buf_;  // mutable only for setNotClear
};

// Back-compat alias: existing float code paths refer to MhAudioBuffer.
using MhAudioBuffer  = MhAudioBufferT<float>;
using MhAudioBufferD = MhAudioBufferT<double>;

// Normalize a (possibly negative) index to [0, size). Throws on out-of-range.
static int normalize_index(int idx, int size, const char* axis) {
    int result = idx;
    if (result < 0) result += size;
    if (result < 0 || result >= size) {
        throw nb::index_error(
            (std::string(axis) + " index " + std::to_string(idx) +
             " out of range for axis of length " + std::to_string(size)).c_str());
    }
    return result;
}

// Resolve a slice or int key on one axis. Returns (start, count). For an int
// key the count is 1. Throws TypeError on stride != 1, fancy indexing,
// Ellipsis, or other unsupported forms.
static std::pair<int, int> resolve_axis_key(nb::handle key, int size,
                                            const char* axis) {
    PyObject* p = key.ptr();
    if (PyLong_Check(p)) {
        int idx = nb::cast<int>(key);
        return {normalize_index(idx, size, axis), 1};
    }
    if (PySlice_Check(p)) {
        Py_ssize_t start, stop, step, length;
        if (PySlice_GetIndicesEx(p, size, &start, &stop, &step, &length) != 0) {
            throw nb::python_error();
        }
        if (step != 1) {
            throw nb::type_error(
                "AudioBuffer does not support strided slicing "
                "(step != 1). Use .as_ndarray() for that.");
        }
        return {(int)start, (int)length};
    }
    if (p == Py_Ellipsis) {
        throw nb::type_error(
            "AudioBuffer does not support Ellipsis indexing. Use .as_ndarray() for that.");
    }
    if (PyList_Check(p) || PyTuple_Check(p)
        || (PyType_GetSlot(Py_TYPE(p), Py_tp_iter) != nullptr && !PyUnicode_Check(p))) {
        throw nb::type_error(
            "AudioBuffer does not support fancy / boolean indexing. "
            "Use .as_ndarray() for that.");
    }
    throw nb::type_error(
        (std::string(axis) + " key must be an int or slice").c_str());
}

// Validate a 2-tuple key for AudioBuffer.__getitem__ / __setitem__.
// Returns the two key elements; throws TypeError on shape mismatch.
static std::pair<nb::object, nb::object> require_2tuple(nb::object key) {
    if (!PyTuple_Check(key.ptr())) {
        throw nb::type_error(
            "AudioBuffer requires 2-axis indexing: buf[ch, fr]. "
            "Single-axis access (buf[ch]) is ambiguous; use buf[ch, :] instead.");
    }
    auto t = nb::cast<nb::tuple>(key);
    if (t.size() != 2) {
        throw nb::type_error(
            "AudioBuffer requires exactly 2 indices (channel, frame).");
    }
    return {t[0], t[1]};
}

// Helper to convert numpy arrays to raw pointers
using AudioArray = nb::ndarray<float, nb::shape<-1, -1>, nb::c_contig, nb::device::cpu>;
using DoubleAudioArray = nb::ndarray<double, nb::shape<-1, -1>, nb::c_contig, nb::device::cpu>;

// Default capacity for the MIDI-output buffer of a process call. Callers
// can raise this per call via the `midi_out_capacity` argument; events
// beyond the chosen capacity are dropped by the C layer (a returned count
// equal to the capacity means output may have been truncated).
static constexpr int MIDI_OUT_CAPACITY = 256;

// Array dimensions arrive as size_t; every buffer here is int-indexed. An
// unchecked cast wraps: a (1, 2**32+10) array became (1, 10), and a frame
// count past INT_MAX went negative and sized a later memcpy near 2**64.
static int checked_dim(size_t n) {
    if (n > (size_t) INT_MAX)
        throw nb::value_error(("array dimension " + std::to_string(n)
                               + " exceeds " + std::to_string(INT_MAX)).c_str());
    return (int) n;
}

// Largest midi_out_capacity accepted. Each call allocates that many events
// up front, so an unbounded value is an unbounded allocation.
static constexpr int MAX_MIDI_OUT_CAPACITY = 65536;

static int check_midi_capacity(int cap) {
    if (cap < 1 || cap > MAX_MIDI_OUT_CAPACITY) {
        throw nb::value_error(
            ("midi_out_capacity must be in [1, "
             + std::to_string(MAX_MIDI_OUT_CAPACITY) + "]").c_str());
    }
    return cap;
}

// Checks for the event and automation tuples callers pass in. nb::cast alone
// rejects only values outside the C type, with a bare std::bad_cast, and
// indexing a short nb::tuple reads past its end.

[[noreturn]] static void field_error(const std::string& where,
                                     const char* name, int lo, int hi) {
    throw nb::value_error((where + ": " + name + " must be an integer in ["
                           + std::to_string(lo) + ", " + std::to_string(hi)
                           + "]").c_str());
}

static std::string describe(const char* what, nb::handle t) {
    return std::string(what) + " " + nb::repr(t).c_str();
}

static nb::tuple require_tuple(nb::handle item, size_t n, const char* what,
                               const char* shape) {
    if (!PyTuple_Check(item.ptr()) || (size_t) PyTuple_Size(item.ptr()) != n)
        throw nb::value_error(
            (std::string(what) + " must be a tuple " + shape).c_str());
    return nb::borrow<nb::tuple>(item);
}

static int tuple_int(const nb::tuple& t, size_t i, const char* what,
                     const char* name, int lo, int hi) {
    int v = 0;
    if (!nb::try_cast<int>(t[i], v) || v < lo || v > hi)
        field_error(describe(what, t), name, lo, hi);
    return v;
}

static float tuple_finite_float(const nb::tuple& t, size_t i,
                                const char* what, const char* name) {
    float v = 0.0f;
    if (!nb::try_cast<float>(t[i], v) || !std::isfinite(v))
        throw nb::value_error(
            (describe(what, t) + ": " + name + " must be a finite number").c_str());
    return v;
}

// The C setters reject NaN too, but only with a bare 0.
// C paths stop at the first NUL, so "a\0b" would silently open "a".
static void check_path(const std::string& path) {
    if (path.find('\0') != std::string::npos)
        throw nb::value_error("path contains an embedded null byte");
}

static float require_finite(float v, const char* name) {
    if (!std::isfinite(v))
        throw nb::value_error((std::string(name) + " must be a finite number").c_str());
    return v;
}

static unsigned char midi_byte(int v, const char* name, int lo, int hi) {
    if (v < lo || v > hi) field_error("MIDI message", name, lo, hi);
    return (unsigned char) v;
}

// Owner of an MH_SysExPool for one wrapper, used on the Python thread only.
// Input messages always fit: the pool grows, keeping indices, before a
// process call. A plugin's output cannot grow it, so each call starts with
// room for the input again, and at least kOutMessages / kOutBytes.
class SysExBuffer {
public:
    static constexpr int kOutMessages = 256;
    static constexpr int kOutBytes = 64 * 1024;

    SysExBuffer() { pool_ = make(kOutMessages, kOutBytes); }
    ~SysExBuffer() { mh_sysex_pool_free(pool_); }
    SysExBuffer(const SysExBuffer&) = delete;
    SysExBuffer& operator=(const SysExBuffer&) = delete;

    MH_SysExPool* get() const { return pool_; }

    void clear() {
        mh_sysex_pool_clear(pool_);
        used_ = 0;
    }

    // Add a message from Python; returns its index.
    int add(nb::handle obj) {
        if (nb::isinstance<nb::int_>(obj) || nb::isinstance<nb::str>(obj))
            throw nb::type_error("SysEx data must be bytes-like");
        nb::bytes b = nb::borrow<nb::bytes>(
            nb::module_::import_("builtins").attr("bytes")(obj));
        const auto* d = reinterpret_cast<const unsigned char*>(b.c_str());
        const int len = (int) std::min<size_t>(b.size(), (size_t) INT_MAX);
        if (len < 2 || d[0] != 0xF0 || d[len - 1] != 0xF7)
            throw nb::value_error(
                "SysEx data must start with 0xF0 and end with 0xF7");
        if (len > MH_SYSEX_MAX_LEN)
            throw nb::value_error("SysEx message longer than 65535 bytes");
        ensure(1, len);
        const int index = mh_sysex_pool_add(pool_, d, len);
        if (index == -1)
            throw nb::value_error("SysEx data bytes must be below 0x80");
        if (index < 0)
            throw std::runtime_error("more SysEx messages than a pool holds");
        used_ += len;
        return index;
    }

    // Room for the output of one process call: as much again as the input,
    // so a plugin that echoes its SysEx fits, and never less than the
    // default.
    void reserve_output() {
        ensure(std::max(kOutMessages, mh_sysex_pool_count(pool_)),
               std::max(kOutBytes, used_));
    }

    // (sample_offset, bytes) for a SysEx event in this pool, else the
    // 4-tuple. An index the pool does not hold cannot come from a plugin.
    nb::tuple to_py(const MH_MidiEvent& e) const {
        const unsigned char* d = nullptr;
        int len = 0;
        if (e.status == MH_MIDI_SYSEX
            && mh_sysex_pool_get(pool_, mh_sysex_event_index(&e), &d, &len))
            return nb::make_tuple(e.sample_offset,
                                  nb::bytes(reinterpret_cast<const char*>(d), (size_t) len));
        return nb::make_tuple(e.sample_offset, (int) e.status,
                              (int) e.data1, (int) e.data2);
    }

private:
    MH_SysExPool* pool_ = nullptr;
    int messages_ = kOutMessages;
    int bytes_ = kOutBytes;
    int used_ = 0;  // bytes added since the last clear

    static MH_SysExPool* make(int messages, int bytes) {
        MH_SysExPool* p = mh_sysex_pool_create(messages, bytes);
        if (!p) throw std::bad_alloc();
        return p;
    }

    // Grow, copying messages in order so indices stay valid.
    void ensure(int messages, int bytes) {
        const int count = mh_sysex_pool_count(pool_);
        if (count + messages <= messages_ && used_ + bytes <= bytes_) return;
        const int new_messages = std::min(MH_SYSEX_MAX_MESSAGES,
                                          std::max(messages_ * 2, count + messages));
        const long long want = std::max<long long>(2LL * bytes_, (long long) used_ + bytes);
        const int new_bytes = (int) std::min<long long>(want, INT_MAX);
        MH_SysExPool* grown = make(new_messages, new_bytes);
        for (int i = 0; i < count; ++i) {
            const unsigned char* d = nullptr;
            int len = 0;
            mh_sysex_pool_get(pool_, i, &d, &len);
            mh_sysex_pool_add(grown, d, len);
        }
        mh_sysex_pool_free(pool_);
        pool_ = grown;
        messages_ = new_messages;
        bytes_ = new_bytes;
    }
};

// Parse a Python MIDI event: (sample_offset, status, data1, data2), or
// (sample_offset, bytes) for SysEx when sysex is given.
static MH_MidiEvent parse_midi_event(nb::handle item, SysExBuffer* sysex = nullptr) {
    const char* what = "MIDI event";
    if (sysex && nb::isinstance<nb::tuple>(item) && nb::len(item) == 2) {
        nb::tuple ev = nb::borrow<nb::tuple>(item);
        const int offset = tuple_int(ev, 0, what, "sample_offset", 0, INT_MAX);
        return mh_sysex_event(offset, sysex->add(ev[1]));
    }
    nb::tuple ev = require_tuple(item, 4, what,
                                 sysex ? "(sample_offset, status, data1, data2) "
                                         "or (sample_offset, bytes)"
                                       : "(sample_offset, status, data1, data2)");
    MH_MidiEvent e;
    e.sample_offset = tuple_int(ev, 0, what, "sample_offset", 0, INT_MAX);
    e.status = (unsigned char) tuple_int(ev, 1, what, "status", 0x80, 0xFF);
    if (e.status == MH_MIDI_SYSEX)
        throw nb::value_error(
            "MIDI event: a SysEx event is (sample_offset, bytes), "
            "not a status of 0xF0");
    e.data1 = (unsigned char) tuple_int(ev, 2, what, "data1", 0, 0x7F);
    e.data2 = (unsigned char) tuple_int(ev, 3, what, "data2", 0, 0x7F);
    return e;
}

// Parse a whole input list into a cleared pool, leaving room for output.
static std::vector<MH_MidiEvent> parse_midi_block(nb::handle events, SysExBuffer& sysex) {
    sysex.clear();
    std::vector<MH_MidiEvent> out;
    for (auto item : events) out.push_back(parse_midi_event(item, &sysex));
    sysex.reserve_output();
    return out;
}

// Parse (sample_offset, param_index, value) for a plugin with num_params
// parameters. mh_set_param_rt ignores a bad index, so it is caught here.
// max_offset: the last sample of the block when the caller knows it. A change
// past it was never applied; the graph stages before it knows the block, so
// it passes INT_MAX and the C layer applies such changes after the block.
static MH_ParamChange parse_param_change(nb::handle item, int num_params,
                                         int max_offset = INT_MAX) {
    const char* what = "automation entry";
    nb::tuple t = require_tuple(item, 3, what,
                                "(sample_offset, param_index, value)");
    MH_ParamChange c;
    c.sample_offset = tuple_int(t, 0, what, "sample_offset", 0, max_offset);
    c.param_index = tuple_int(t, 1, what, "param_index", 0, num_params - 1);
    c.value = tuple_finite_float(t, 2, what, "value");
    return c;
}

// mh_process_auto walks automation and MIDI in one pass by sample offset, so
// out-of-order input is applied late or dropped. Stable: equal offsets keep
// the caller's order.
template <typename T>
static void sort_by_offset(std::vector<T>& v) {
    std::stable_sort(v.begin(), v.end(), [](const T& a, const T& b) {
        return a.sample_offset < b.sample_offset;
    });
}

// Convert planar float audio [ch0_s0,ch0_s1,...,ch1_s0,ch1_s1,...] to interleaved
// [s0_ch0,s0_ch1,...,s1_ch0,s1_ch1,...].
static void planar_to_interleaved(const float* planar, float* interleaved,
                                  size_t channels, size_t frames) {
    for (size_t f = 0; f < frames; f++)
        for (size_t ch = 0; ch < channels; ch++)
            interleaved[f * channels + ch] = planar[ch * frames + f];
}

// Convert interleaved float audio to planar layout.
static void interleaved_to_planar(const float* interleaved, float* planar,
                                  size_t channels, size_t frames) {
    for (size_t ch = 0; ch < channels; ch++)
        for (size_t f = 0; f < frames; f++)
            planar[ch * frames + f] = interleaved[f * channels + ch];
}

// Validate audio buffer shape for a process call. Throws on mismatch.
// User arrays must have >= the plugin's required channel count; extra
// channels are harmless (the C layer only references the first N).
static void validate_process_shape(int in_channels, int out_channels,
                                   int in_frames, int out_frames,
                                   int required_in, int required_out,
                                   int max_block_size) {
    if (in_frames != out_frames) {
        throw std::runtime_error(
            "Input and output frame counts must match (input=" +
            std::to_string(in_frames) + ", output=" + std::to_string(out_frames) + ")");
    }
    if (in_frames > max_block_size) {
        throw std::runtime_error(
            "Frame count " + std::to_string(in_frames) +
            " exceeds max block size " + std::to_string(max_block_size));
    }
    if (in_channels < required_in) {
        throw std::runtime_error(
            "Input has " + std::to_string(in_channels) +
            " channel(s) but plugin requires at least " +
            std::to_string(required_in));
    }
    if (out_channels < required_out) {
        throw std::runtime_error(
            "Output has " + std::to_string(out_channels) +
            " channel(s) but plugin requires at least " +
            std::to_string(required_out));
    }
}

// The native call writes only the first `written` outputs. Clear the rest, or
// a caller's extra rows keep whatever they held before.
template <typename T>
static void zero_unwritten(const std::vector<T*>& outs, int written, int nframes) {
    for (size_t ch = (size_t) std::max(written, 0); ch < outs.size(); ++ch)
        std::memset(outs[ch], 0, sizeof(T) * (size_t) nframes);
}

// Build a Python dict from MH_PluginDesc fields.
static nb::dict plugin_desc_to_dict(const MH_PluginDesc& desc) {
    nb::dict d;
    d["name"] = std::string(desc.name);
    d["vendor"] = std::string(desc.vendor);
    d["version"] = std::string(desc.version);
    d["format"] = std::string(desc.format);
    d["unique_id"] = std::string(desc.unique_id);
    d["path"] = std::string(desc.path);
    d["accepts_midi"] = desc.accepts_midi != 0;
    d["produces_midi"] = desc.produces_midi != 0;
    d["num_inputs"] = desc.num_inputs;
    d["num_outputs"] = desc.num_outputs;
    return d;
}

// Deferred callback event -- pushed from any thread (including the audio thread)
// without acquiring the GIL, drained from Python via poll_callbacks().
struct CallbackEvent {
    enum Type : uint8_t { Change, ParamValue, GestureBegin, GestureEnd };
    Type type;
    int int_val;     // flags (Change) or param_index (ParamValue, Gesture*)
    float float_val; // new_value (ParamValue only)
};

// A native plugin, shared by its Plugin wrapper and every chain, graph and
// device built on it. Plugin.close() drops only the wrapper's reference, so
// a container still processing through the plugin keeps it alive; the last
// user to let go frees it. Containers used to hold a raw MH_Plugin* that
// close() freed underneath them.
struct PluginHandle {
    MH_Plugin* const p;
    explicit PluginHandle(MH_Plugin* plugin) : p(plugin) {}
    ~PluginHandle() { mh_close(p); }
    PluginHandle(const PluginHandle&) = delete;
    PluginHandle& operator=(const PluginHandle&) = delete;
};
using PluginRef = std::shared_ptr<PluginHandle>;

// The same for a native chain. It holds its plugins' handles, which are
// released after mh_chain_close in the destructor body.
struct ChainHandle {
    MH_PluginChain* const c;
    const std::vector<PluginRef> plugins;
    ChainHandle(MH_PluginChain* chain, std::vector<PluginRef> members)
        : c(chain), plugins(std::move(members)) {}
    ~ChainHandle() { mh_chain_close(c); }
    ChainHandle(const ChainHandle&) = delete;
    ChainHandle& operator=(const ChainHandle&) = delete;
};
using ChainRef = std::shared_ptr<ChainHandle>;

// Python wrapper class for MH_Plugin
class Plugin {
public:
    Plugin(const std::string& path, double sample_rate, int max_block_size,
           int in_channels = 2, int out_channels = 2, int sidechain_channels = 0)
        : sample_rate_(sample_rate), max_block_size_(max_block_size)
    {
        check_path(path);
        char err[1024] = {0};
        if (sidechain_channels > 0) {
            // Use extended open with sidechain support
            plugin_ = mh_open_ex(path.c_str(), sample_rate, max_block_size,
                                 in_channels, out_channels, sidechain_channels,
                                 err, sizeof(err));
        } else {
            plugin_ = mh_open(path.c_str(), sample_rate, max_block_size,
                              in_channels, out_channels, err, sizeof(err));
        }
        if (!plugin_) {
            throw std::runtime_error(std::string("Failed to open plugin: ") + err);
        }
        adopt_native();
    }

    // Session-bound constructor: load via the session's shared
    // AudioPluginFormatManager. Not exposed directly to Python; used
    // by Session::open below.
    Plugin(MH_Session* session, const std::string& path,
           double sample_rate, int max_block_size,
           int in_channels, int out_channels, int sidechain_channels)
        : sample_rate_(sample_rate), max_block_size_(max_block_size)
    {
        check_path(path);
        char err[1024] = {0};
        plugin_ = mh_session_open(session, path.c_str(),
                                   sample_rate, max_block_size,
                                   in_channels, out_channels,
                                   sidechain_channels,
                                   err, sizeof(err));
        if (!plugin_) {
            throw std::runtime_error(
                std::string("Failed to open plugin via session: ") + err);
        }
        adopt_native();
    }

    // Descriptor-based construction: open a plugin from a serialized
    // juce::PluginDescription (its createXml() form). This is the only way
    // to load AudioUnits, which are identified by an AU id rather than a
    // file path. Built through a private tag constructor; use the
    // from_descriptor factory (exposed to Python as Plugin.from_descriptor).
    struct DescriptorTag {};
    Plugin(DescriptorTag, const std::string& pd_xml, double sample_rate,
           int max_block_size, int in_channels, int out_channels)
        : sample_rate_(sample_rate), max_block_size_(max_block_size)
    {
        char err[1024] = {0};
        plugin_ = mh_open_desc(pd_xml.c_str(), sample_rate, max_block_size,
                               in_channels, out_channels, err, sizeof(err));
        if (!plugin_) {
            throw std::runtime_error(
                std::string("Failed to open plugin from descriptor: ") + err);
        }
        adopt_native();
    }

    // Session + descriptor: the AudioUnit path through a shared format
    // manager. Loading several AUs one after another otherwise pays the
    // format-registration cost per plugin, which is the whole point of a
    // session.
    struct SessionDescriptorTag {};
    Plugin(SessionDescriptorTag, MH_Session* session, const std::string& pd_xml,
           double sample_rate, int max_block_size,
           int in_channels, int out_channels)
        : sample_rate_(sample_rate), max_block_size_(max_block_size)
    {
        char err[1024] = {0};
        plugin_ = mh_session_open_desc(session, pd_xml.c_str(), sample_rate,
                                       max_block_size, in_channels,
                                       out_channels, err, sizeof(err));
        if (!plugin_) {
            throw std::runtime_error(
                std::string("Failed to open plugin from descriptor via session: ")
                + err);
        }
        adopt_native();
    }

    static Plugin* from_descriptor(const std::string& pd_xml,
                                   double sample_rate, int max_block_size,
                                   int in_channels, int out_channels) {
        return new Plugin(DescriptorTag{}, pd_xml, sample_rate, max_block_size,
                          in_channels, out_channels);
    }

    ~Plugin() {
        close();
    }

    // Explicit close. Idempotent. Releases this wrapper's reference; the
    // native plugin is freed once no chain, graph or device still uses it.
    // Waits for a native call running without the GIL on another thread.
    void close() {
        std::lock_guard<std::mutex> busy(busy_);
        if (plugin_) {
            // The trampolines point at this wrapper, which may now die
            // before the native plugin does.
            mh_set_change_callback(plugin_, nullptr, nullptr);
            mh_set_param_value_callback(plugin_, nullptr, nullptr);
            mh_set_param_gesture_callback(plugin_, nullptr, nullptr);
            plugin_ = nullptr;
            handle_.reset();
        }
    }

    // The native plugin, or a RuntimeError once closed. The C calls return
    // defaults on a null pointer, so a closed plugin used to answer 0.0,
    // b'' or garbage instead of raising.
    MH_Plugin* live() const {
        if (!plugin_) throw std::runtime_error("Plugin is closed");
        return plugin_;
    }

    MH_Info info_checked() const {
        MH_Info info{};
        if (!mh_get_info(live(), &info))
            throw std::runtime_error("mh_get_info failed");
        return info;
    }

    // This plugin's native handle, for a container that will process
    // through it. Raises if the plugin is closed.
    PluginRef share(const char* what) const {
        if (!handle_)
            throw std::runtime_error(std::string(what) + ": plugin is closed");
        return handle_;
    }

    Plugin& enter() { return *this; }
    void exit(nb::object, nb::object, nb::object) { close(); }

    // Not copyable or movable: the C-layer callback trampolines hold `this`.
    Plugin(const Plugin&) = delete;
    Plugin& operator=(const Plugin&) = delete;
    Plugin(Plugin&&) = delete;
    Plugin& operator=(Plugin&&) = delete;

    // Properties
    std::string path() const {
        const char* p = mh_get_path(live());
        return p ? std::string(p) : std::string();
    }

    int num_params() const {
        return mh_get_num_params(live());
    }

    int num_input_channels() const {
        MH_Info info;
        if (mh_get_info(live(), &info))
            return info.num_input_ch;
        return 0;
    }

    int num_output_channels() const {
        MH_Info info;
        if (mh_get_info(live(), &info))
            return info.num_output_ch;
        return 0;
    }

    int latency_samples() const {
        return mh_get_latency_samples(live());
    }

    int midi_out_dropped() const {
        return mh_get_midi_out_dropped(live());
    }

    double tail_seconds() const {
        return mh_get_tail_seconds(live());
    }

    int sidechain_channels() const {
        return mh_get_sidechain_channels(live());
    }

    int max_block_size() const {
        return mh_get_max_block_size(live());
    }

    bool accepts_midi() const {
        MH_Info info;
        if (mh_get_info(live(), &info))
            return info.accepts_midi != 0;
        return false;
    }

    bool produces_midi() const {
        MH_Info info;
        if (mh_get_info(live(), &info))
            return info.produces_midi != 0;
        return false;
    }

    bool is_midi_effect() const {
        MH_Info info;
        if (mh_get_info(live(), &info))
            return info.is_midi_effect != 0;
        return false;
    }

    bool supports_mpe() const {
        MH_Info info;
        if (mh_get_info(live(), &info))
            return info.supports_mpe != 0;
        return false;
    }

    // Sample rate
    double get_sample_rate() const {
        return mh_get_sample_rate(live());
    }

    void set_sample_rate(double new_rate) {
        // A chain, graph or device checked the rate when it took the plugin
        // and caches it; changing it underneath desynchronised them (a chain
        // of 48k and 44.1k plugins processed without error).
        if (handle_ && handle_.use_count() > 1)
            throw std::runtime_error(
                "Cannot change the sample rate of a plugin in use by a chain, "
                "graph or audio device; close those first");
        if (!mh_set_sample_rate(live(), new_rate)) {
            throw std::runtime_error("Failed to set sample rate");
        }
        sample_rate_ = new_rate;
    }

    // Bus layout queries
    int num_input_buses() const {
        return mh_get_num_buses(live(), 1);
    }

    int num_output_buses() const {
        return mh_get_num_buses(live(), 0);
    }

    nb::dict get_bus_info(bool is_input, int bus_index) const {
        MH_BusInfo info;
        if (!mh_get_bus_info(live(), is_input ? 1 : 0, bus_index, &info)) {
            throw std::runtime_error("Failed to get bus info");
        }

        nb::dict d;
        d["name"] = std::string(info.name);
        d["num_channels"] = info.num_channels;
        d["is_main"] = info.is_main != 0;
        d["is_enabled"] = info.is_enabled != 0;
        return d;
    }

    // Parameter access
    float get_param(int index) const {
        return mh_get_param(live(), index);
    }

    void set_param(int index, float value) {
        warn_on_callback_overflow();
        if (!mh_set_param(live(), index, require_finite(value, "value"))) {
            throw std::runtime_error("Failed to set parameter");
        }
    }

    nb::dict get_param_info(int index) const {
        MH_ParamInfo info;
        if (!mh_get_param_info(live(), index, &info)) {
            throw std::runtime_error("Failed to get parameter info");
        }

        nb::dict d;
        d["name"] = std::string(info.name);
        d["id"] = std::string(info.id);
        d["label"] = std::string(info.label);
        d["current_value_str"] = std::string(info.current_value_str);
        d["min_value"] = info.min_value;
        d["max_value"] = info.max_value;
        d["default_value"] = info.default_value;
        d["num_steps"] = info.num_steps;
        d["is_automatable"] = info.is_automatable != 0;
        d["is_boolean"] = info.is_boolean != 0;
        d["category"] = info.category;
        return d;
    }

    // Find parameter index by name (case-insensitive)
    int find_param(const std::string& name) const {
        int n = mh_get_num_params(live());
        // Convert search name to lowercase
        std::string name_lower = name;
        for (auto& c : name_lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

        for (int i = 0; i < n; ++i) {
            MH_ParamInfo info;
            if (mh_get_param_info(live(), i, &info)) {
                std::string pname(info.name);
                for (auto& c : pname) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                if (pname == name_lower)
                    return i;
            }
        }
        throw std::runtime_error("Parameter not found: '" + name + "'");
    }

    // Get parameter value by name
    float get_param_by_name(const std::string& name) const {
        return mh_get_param(live(), find_param(name));
    }

    // Set parameter value by name
    void set_param_by_name(const std::string& name, float value) {
        int idx = find_param(name);
        if (!mh_set_param(live(), idx, require_finite(value, "value"))) {
            throw std::runtime_error("Failed to set parameter");
        }
    }

    // Parameter morphing (A/B interpolation over normalized parameter values).
    // Native bindings over the libminihost mh_morph_* C API. A snapshot is a
    // list of one normalized value per parameter.
    std::vector<float> morph_capture() const {
        int n = mh_get_num_params(live());
        std::vector<float> out(static_cast<size_t>(n < 0 ? 0 : n));
        if (n > 0 && mh_morph_capture(live(), out.data(), n) < 0) {
            throw std::runtime_error("Failed to capture parameter snapshot");
        }
        return out;
    }

    void morph_apply(const std::vector<float>& values) {
        int n = mh_get_num_params(live());
        if (static_cast<int>(values.size()) != n) {
            throw std::invalid_argument(
                "snapshot has " + std::to_string(values.size()) +
                " values but plugin has " + std::to_string(n) + " parameters");
        }
        for (float v : values) require_finite(v, "snapshot value");
        if (n > 0 && !mh_morph_apply(live(), values.data(), n)) {
            throw std::runtime_error("Failed to apply parameter snapshot");
        }
    }

    std::vector<float> morph(const std::vector<float>& a,
                             const std::vector<float>& b, float t) {
        int n = mh_get_num_params(live());
        if (static_cast<int>(a.size()) != n || static_cast<int>(b.size()) != n) {
            throw std::invalid_argument(
                "snapshots must each have " + std::to_string(n) +
                " values (plugin parameter count)");
        }
        require_finite(t, "t");
        for (float v : a) require_finite(v, "snapshot value");
        for (float v : b) require_finite(v, "snapshot value");
        std::vector<float> out(static_cast<size_t>(n < 0 ? 0 : n));
        if (n > 0) {
            if (!mh_morph_lerp(a.data(), b.data(), out.data(), n, t)) {
                throw std::runtime_error("Failed to interpolate snapshots");
            }
            if (!mh_morph_apply(live(), out.data(), n)) {
                throw std::runtime_error("Failed to apply morphed snapshot");
            }
        }
        return out;
    }

    // Parameter text conversion
    std::string param_to_text(int index, float value) const {
        char buf[256] = {0};
        if (!mh_param_to_text(live(), index, require_finite(value, "value"),
                              buf, sizeof(buf))) {
            throw std::runtime_error("Failed to convert parameter to text");
        }
        return std::string(buf);
    }

    float param_from_text(int index, const std::string& text) const {
        float value = 0.0f;
        if (!mh_param_from_text(live(), index, text.c_str(), &value)) {
            throw std::runtime_error("Failed to convert text to parameter value");
        }
        return value;
    }

    // Factory presets (programs)
    int num_programs() const {
        return mh_get_num_programs(live());
    }

    std::string get_program_name(int index) const {
        char buf[256] = {0};
        if (!mh_get_program_name(live(), index, buf, sizeof(buf))) {
            throw std::runtime_error("Failed to get program name");
        }
        return std::string(buf);
    }

    int get_program() const {
        return mh_get_program(live());
    }

    void set_program(int index) {
        if (!mh_set_program(live(), index)) {
            throw std::runtime_error("Failed to set program");
        }
    }

    // State management
    nb::bytes get_state() const {
        // nb::bytes construction needs the GIL; the serialisation does not.
        std::vector<char> buffer;
        int size = 0;
        bool ok = true;
        {
            nb::gil_scoped_release nogil;
            std::lock_guard<std::mutex> busy(busy_);
            size = mh_get_state_size(live());
            if (size > 0) {
                buffer.resize((size_t) size);
                ok = mh_get_state(live(), buffer.data(), size) != 0;
            }
        }
        if (size <= 0) {
            return nb::bytes(nullptr, 0);
        }
        if (!ok) {
            throw std::runtime_error("Failed to get plugin state");
        }
        return nb::bytes(buffer.data(), size);
    }

    void set_state(nb::bytes data) {
        // Resolve the buffer while we still hold the GIL; `data` keeps the
        // (immutable) bytes object alive across the release.
        const char* ptr = data.c_str();
        const int size = static_cast<int>(data.size());
        bool ok;
        {
            nb::gil_scoped_release nogil;
            std::lock_guard<std::mutex> busy(busy_);
            ok = mh_set_state(live(), ptr, size) != 0;
        }
        if (!ok) {
            throw std::runtime_error("Failed to set plugin state");
        }
    }

    // Bypass
    bool get_bypass() const {
        return mh_get_bypass(live()) != 0;
    }

    bool set_bypass(bool bypass) {
        return mh_set_bypass(live(), bypass ? 1 : 0) != 0;
    }

    // Transport
    void set_transport(double bpm, int time_sig_num, int time_sig_denom,
                       long long position_samples, double position_beats,
                       bool is_playing, bool is_recording = false,
                       bool is_looping = false,
                       long long loop_start = 0, long long loop_end = 0)
    {
        MH_TransportInfo transport;
        transport.bpm = bpm;
        transport.time_sig_numerator = time_sig_num;
        transport.time_sig_denominator = time_sig_denom;
        transport.position_samples = position_samples;
        transport.position_beats = position_beats;
        transport.is_playing = is_playing ? 1 : 0;
        transport.is_recording = is_recording ? 1 : 0;
        transport.is_looping = is_looping ? 1 : 0;
        transport.loop_start_samples = loop_start;
        transport.loop_end_samples = loop_end;
        if (!mh_set_transport(live(), &transport))
            throw nb::value_error("bpm must be a finite number greater than 0, "
                                  "and position_beats finite");
    }

    void clear_transport() {
        mh_set_transport(live(), nullptr);
    }

    // Reset internal state
    void reset() {
        // Bound with the GIL released for the whole call.
        std::lock_guard<std::mutex> busy(busy_);
        if (!mh_reset(live())) {
            throw std::runtime_error("Failed to reset plugin");
        }
    }

    // Non-realtime mode
    bool get_non_realtime() const {
        // Note: JUCE doesn't provide a getter, so we track it ourselves
        live();  // raises once closed, like every other accessor
        return non_realtime_;
    }

    void set_non_realtime(bool non_realtime) {
        if (!mh_set_non_realtime(live(), non_realtime ? 1 : 0)) {
            throw std::runtime_error("Failed to set non-realtime mode");
        }
        non_realtime_ = non_realtime;
    }

    // Process audio (simple version - no MIDI)
    void process(AudioArray input, AudioArray output) {
        warn_on_callback_overflow();
        // Bound with the GIL released for the whole call.
        std::lock_guard<std::mutex> busy(busy_);
        int in_channels = checked_dim(input.shape(0));
        int out_channels = checked_dim(output.shape(0));
        int in_frames = checked_dim(input.shape(1));
        int out_frames = checked_dim(output.shape(1));

        const MH_Info info = info_checked();
        validate_process_shape(in_channels, out_channels, in_frames, out_frames,
                               info.num_input_ch, info.num_output_ch, max_block_size_);

        // Set up channel pointers
        std::vector<const float*> in_ptrs(in_channels);
        std::vector<float*> out_ptrs(out_channels);

        for (int ch = 0; ch < in_channels; ++ch) {
            in_ptrs[ch] = input.data() + ch * in_frames;
        }
        for (int ch = 0; ch < out_channels; ++ch) {
            out_ptrs[ch] = output.data() + ch * out_frames;
        }

        if (!mh_process(live(), in_ptrs.data(), out_ptrs.data(), in_frames)) {
            throw std::runtime_error("Process failed");
        }
        zero_unwritten(out_ptrs, info.num_output_ch, in_frames);
    }

    // Process with MIDI
    nb::list process_midi(AudioArray input, AudioArray output,
                          nb::list midi_in, int midi_out_capacity)
    {
        warn_on_callback_overflow();
        check_midi_capacity(midi_out_capacity);
        int in_channels = checked_dim(input.shape(0));
        int out_channels = checked_dim(output.shape(0));
        int in_frames = checked_dim(input.shape(1));
        int out_frames = checked_dim(output.shape(1));

        const MH_Info info = info_checked();
        validate_process_shape(in_channels, out_channels, in_frames, out_frames,
                               info.num_input_ch, info.num_output_ch, max_block_size_);

        std::vector<MH_MidiEvent> midi_events = parse_midi_block(midi_in, sysex_);

        // Set up channel pointers
        std::vector<const float*> in_ptrs(in_channels);
        std::vector<float*> out_ptrs(out_channels);

        for (int ch = 0; ch < in_channels; ++ch) {
            in_ptrs[ch] = input.data() + ch * in_frames;
        }
        for (int ch = 0; ch < out_channels; ++ch) {
            out_ptrs[ch] = output.data() + ch * out_frames;
        }

        // Output MIDI buffer (capped at midi_out_capacity; excess dropped)
        std::vector<MH_MidiEvent> midi_out(midi_out_capacity);
        int num_midi_out = 0;

        // Release the GIL for the native call only -- the surrounding code
        // touches Python objects (the MIDI lists), so a whole-function
        // call_guard would be unsafe. Errors are raised after the GIL is back.
        bool ok;
        {
            nb::gil_scoped_release nogil;
            std::lock_guard<std::mutex> busy(busy_);
            ok = mh_process_midi_io_pool(live(), in_ptrs.data(), out_ptrs.data(), in_frames,
                                         midi_events.data(), static_cast<int>(midi_events.size()),
                                         midi_out.data(), midi_out_capacity, &num_midi_out,
                                         sysex_.get()) != 0;
        }
        if (!ok) {
            throw std::runtime_error("Process failed");
        }
        zero_unwritten(out_ptrs, info.num_output_ch, in_frames);

        // Convert MIDI output to Python list
        nb::list result;
        for (int i = 0; i < num_midi_out; ++i) {
            result.append(sysex_.to_py(midi_out[i]));
        }
        return result;
    }

    // Process with sample-accurate automation
    nb::list process_auto(AudioArray input, AudioArray output,
                          nb::list midi_in, nb::list param_changes,
                          int midi_out_capacity)
    {
        check_midi_capacity(midi_out_capacity);
        int in_channels = checked_dim(input.shape(0));
        int out_channels = checked_dim(output.shape(0));
        int in_frames = checked_dim(input.shape(1));
        int out_frames = checked_dim(output.shape(1));

        const MH_Info info = info_checked();
        validate_process_shape(in_channels, out_channels, in_frames, out_frames,
                               info.num_input_ch, info.num_output_ch, max_block_size_);

        std::vector<MH_MidiEvent> midi_events = parse_midi_block(midi_in, sysex_);

        // Convert param changes
        const int num_params = mh_get_num_params(live());
        std::vector<MH_ParamChange> changes;
        for (size_t i = 0; i < nb::len(param_changes); ++i) {
            changes.push_back(parse_param_change(param_changes[i], num_params, in_frames - 1));
        }
        sort_by_offset(midi_events);
        sort_by_offset(changes);

        // Set up channel pointers
        std::vector<const float*> in_ptrs(in_channels);
        std::vector<float*> out_ptrs(out_channels);

        for (int ch = 0; ch < in_channels; ++ch) {
            in_ptrs[ch] = input.data() + ch * in_frames;
        }
        for (int ch = 0; ch < out_channels; ++ch) {
            out_ptrs[ch] = output.data() + ch * out_frames;
        }

        // Output MIDI buffer (capped at midi_out_capacity; excess dropped)
        std::vector<MH_MidiEvent> midi_out(midi_out_capacity);
        int num_midi_out = 0;

        // Release the GIL for the native call only -- the surrounding code
        // touches Python objects (the MIDI lists), so a whole-function
        // call_guard would be unsafe. Errors are raised after the GIL is back.
        bool ok;
        {
            nb::gil_scoped_release nogil;
            std::lock_guard<std::mutex> busy(busy_);
            ok = mh_process_auto_pool(live(), in_ptrs.data(), out_ptrs.data(), in_frames,
                                      midi_events.data(), static_cast<int>(midi_events.size()),
                                      midi_out.data(), midi_out_capacity, &num_midi_out,
                                      changes.data(), static_cast<int>(changes.size()),
                                      sysex_.get()) != 0;
        }
        if (!ok) {
            throw std::runtime_error("Process failed");
        }
        zero_unwritten(out_ptrs, info.num_output_ch, in_frames);

        // Convert MIDI output to Python list
        nb::list result;
        for (int i = 0; i < num_midi_out; ++i) {
            result.append(sysex_.to_py(midi_out[i]));
        }
        return result;
    }

    using SidechainArray = nb::ndarray<float, nb::shape<-1, -1>, nb::c_contig, nb::device::cpu>;

    // Validated channel pointers for the sidechain process paths.
    struct SidechainPtrs {
        std::vector<const float*> main_in;
        std::vector<float*> main_out;
        std::vector<const float*> sc;
        int nframes;
        int written;  // main outputs the plugin writes
    };

    SidechainPtrs sidechain_ptrs(AudioArray& main_in, AudioArray& main_out,
                                 SidechainArray& sidechain_in) const
    {
        int main_in_ch = checked_dim(main_in.shape(0));
        int main_out_ch = checked_dim(main_out.shape(0));
        int main_in_frames = checked_dim(main_in.shape(1));
        int main_out_frames = checked_dim(main_out.shape(1));
        int sc_ch = checked_dim(sidechain_in.shape(0));
        int sc_frames = checked_dim(sidechain_in.shape(1));

        if (main_in_frames != main_out_frames || main_in_frames != sc_frames) {
            throw std::runtime_error("All buffer frame counts must match");
        }
        if (main_in_frames > max_block_size_) {
            throw std::runtime_error("Frame count exceeds max block size");
        }

        const MH_Info info = info_checked();
        int required_sc = mh_get_sidechain_channels(live());
        if (main_in_ch < info.num_input_ch) {
            throw std::runtime_error(
                "Main input has " + std::to_string(main_in_ch) +
                " channel(s) but plugin requires at least " +
                std::to_string(info.num_input_ch));
        }
        if (main_out_ch < info.num_output_ch) {
            throw std::runtime_error(
                "Main output has " + std::to_string(main_out_ch) +
                " channel(s) but plugin requires at least " +
                std::to_string(info.num_output_ch));
        }
        if (sc_ch < required_sc) {
            throw std::runtime_error(
                "Sidechain input has " + std::to_string(sc_ch) +
                " channel(s) but plugin requires " +
                std::to_string(required_sc));
        }

        SidechainPtrs ptrs;
        ptrs.nframes = main_in_frames;
        ptrs.written = info.num_output_ch;
        for (int ch = 0; ch < main_in_ch; ++ch)
            ptrs.main_in.push_back(main_in.data() + ch * ptrs.nframes);
        for (int ch = 0; ch < main_out_ch; ++ch)
            ptrs.main_out.push_back(main_out.data() + ch * ptrs.nframes);
        for (int ch = 0; ch < sc_ch; ++ch)
            ptrs.sc.push_back(sidechain_in.data() + ch * ptrs.nframes);
        return ptrs;
    }

    // Process with sidechain input
    void process_sidechain(AudioArray main_in, AudioArray main_out,
                           SidechainArray sidechain_in)
    {
        warn_on_callback_overflow();
        // Bound with the GIL released for the whole call.
        std::lock_guard<std::mutex> busy(busy_);
        SidechainPtrs ptrs = sidechain_ptrs(main_in, main_out, sidechain_in);
        if (!mh_process_sidechain(live(), ptrs.main_in.data(), ptrs.main_out.data(),
                                  ptrs.sc.data(), ptrs.nframes)) {
            throw std::runtime_error("Process with sidechain failed");
        }
        zero_unwritten(ptrs.main_out, ptrs.written, ptrs.nframes);
    }

    // Process with sidechain input and MIDI
    nb::list process_sidechain_midi(AudioArray main_in, AudioArray main_out,
                                    SidechainArray sidechain_in,
                                    nb::list midi_in, int midi_out_capacity)
    {
        warn_on_callback_overflow();
        check_midi_capacity(midi_out_capacity);
        SidechainPtrs ptrs = sidechain_ptrs(main_in, main_out, sidechain_in);

        std::vector<MH_MidiEvent> midi_events = parse_midi_block(midi_in, sysex_);
        std::vector<MH_MidiEvent> midi_out(midi_out_capacity);
        int num_midi_out = 0;

        // GIL released for the native call only, as in process_midi.
        bool ok;
        {
            nb::gil_scoped_release nogil;
            std::lock_guard<std::mutex> busy(busy_);
            ok = mh_process_sidechain_midi_io_pool(
                     live(), ptrs.main_in.data(), ptrs.main_out.data(),
                     ptrs.sc.data(), ptrs.nframes,
                     midi_events.data(), static_cast<int>(midi_events.size()),
                     midi_out.data(), midi_out_capacity, &num_midi_out,
                     sysex_.get()) != 0;
        }
        if (!ok) {
            throw std::runtime_error("Process with sidechain failed");
        }
        zero_unwritten(ptrs.main_out, ptrs.written, ptrs.nframes);

        nb::list result;
        for (int i = 0; i < num_midi_out; ++i) {
            result.append(sysex_.to_py(midi_out[i]));
        }
        return result;
    }

    // Double precision support
    bool supports_double() const {
        return mh_supports_double(live()) != 0;
    }

    // Process audio with double precision
    void process_double(DoubleAudioArray input, DoubleAudioArray output) {
        warn_on_callback_overflow();
        // Bound with the GIL released for the whole call.
        std::lock_guard<std::mutex> busy(busy_);
        int in_channels = checked_dim(input.shape(0));
        int out_channels = checked_dim(output.shape(0));
        int in_frames = checked_dim(input.shape(1));
        int out_frames = checked_dim(output.shape(1));

        const MH_Info info = info_checked();
        validate_process_shape(in_channels, out_channels, in_frames, out_frames,
                               info.num_input_ch, info.num_output_ch, max_block_size_);

        // Set up channel pointers
        std::vector<const double*> in_ptrs(in_channels);
        std::vector<double*> out_ptrs(out_channels);

        for (int ch = 0; ch < in_channels; ++ch) {
            in_ptrs[ch] = input.data() + ch * in_frames;
        }
        for (int ch = 0; ch < out_channels; ++ch) {
            out_ptrs[ch] = output.data() + ch * out_frames;
        }

        if (!mh_process_double(live(), in_ptrs.data(), out_ptrs.data(), in_frames)) {
            throw std::runtime_error("Process (double) failed");
        }
        zero_unwritten(out_ptrs, info.num_output_ch, in_frames);
    }

    // Processing precision
    int get_processing_precision() const {
        return mh_get_processing_precision(live());
    }

    void set_processing_precision(int precision) {
        if (!mh_set_processing_precision(live(), precision)) {
            if (precision == MH_PRECISION_DOUBLE)
                throw std::runtime_error("Failed to set double precision (plugin may not support it)");
            else
                throw std::runtime_error("Failed to set processing precision");
        }
    }

    // Track properties
    void set_track_properties(std::optional<std::string> name, std::optional<unsigned int> colour) {
        const char* name_ptr = name.has_value() ? name->c_str() : nullptr;
        int has_colour = colour.has_value() ? 1 : 0;
        unsigned int colour_val = colour.value_or(0);
        if (!mh_set_track_properties(live(), name_ptr, has_colour, colour_val)) {
            throw std::runtime_error("Failed to set track properties");
        }
    }

    // Bus layout validation
    bool check_buses_layout(std::vector<int> input_channels, std::vector<int> output_channels) const {
        return mh_check_buses_layout(
            plugin_,
            input_channels.data(), static_cast<int>(input_channels.size()),
            output_channels.data(), static_cast<int>(output_channels.size())) != 0;
    }

    // Parameter gestures (host -> plugin)
    void begin_param_gesture(int index) {
        if (!mh_begin_param_gesture(live(), index)) {
            throw std::runtime_error("Failed to begin parameter gesture");
        }
    }

    void end_param_gesture(int index) {
        if (!mh_end_param_gesture(live(), index)) {
            throw std::runtime_error("Failed to end parameter gesture");
        }
    }

    // Current program state (lighter-weight per-program state)
    nb::bytes get_program_state() const {
        int size = mh_get_program_state_size(live());
        if (size <= 0) {
            return nb::bytes(nullptr, 0);
        }

        std::vector<char> buffer(size);
        if (!mh_get_program_state(live(), buffer.data(), size)) {
            throw std::runtime_error("Failed to get program state");
        }

        return nb::bytes(buffer.data(), size);
    }

    void set_program_state(nb::bytes data) {
        const char* ptr = data.c_str();
        const int size = static_cast<int>(data.size());
        bool ok;
        {
            nb::gil_scoped_release nogil;
            std::lock_guard<std::mutex> busy(busy_);
            ok = mh_set_program_state(live(), ptr, size) != 0;
        }
        if (!ok) {
            throw std::runtime_error("Failed to set program state");
        }
    }

    // Change notification callbacks
    void set_change_callback(nb::handle cb) {
        if (cb.is_none()) {
            change_callback_ = nb::object();
            mh_set_change_callback(live(), nullptr, nullptr);
        } else {
            change_callback_ = nb::borrow<nb::object>(cb);
            mh_set_change_callback(live(), &Plugin::change_callback_trampoline, this);
        }
    }

    void set_param_value_callback(nb::handle cb) {
        if (cb.is_none()) {
            param_value_callback_ = nb::object();
            mh_set_param_value_callback(live(), nullptr, nullptr);
        } else {
            param_value_callback_ = nb::borrow<nb::object>(cb);
            mh_set_param_value_callback(live(), &Plugin::param_value_callback_trampoline, this);
        }
    }

    void set_param_gesture_callback(nb::handle cb) {
        if (cb.is_none()) {
            param_gesture_callback_ = nb::object();
            mh_set_param_gesture_callback(live(), nullptr, nullptr);
        } else {
            param_gesture_callback_ = nb::borrow<nb::object>(cb);
            mh_set_param_gesture_callback(live(), &Plugin::param_gesture_callback_trampoline, this);
        }
    }

    // Drain pending callback events and dispatch to registered Python callbacks.
    // Call this from the main thread (or any non-audio thread) to receive
    // notifications that the plugin queued since the last poll.
    // Returns the number of events dispatched.
    int poll_callbacks() {
        // Deliver whatever JUCE has queued first. On macOS that is this
        // call's only chance to happen (the queue is bound to the main run
        // loop, which a headless host never runs), and the events it
        // generates -- a latency or parameter-info change -- land in the
        // queue drained just below, so they arrive on this poll rather than
        // the next. On Linux and Windows it flushes the plugin thread's
        // queue rather than waiting for its next 10 ms pump.
        // Without the GIL: plugin code runs here, and the native callbacks
        // it triggers only enqueue.
        {
            nb::gil_scoped_release nogil;
            mh_message_thread_poll();
        }
        warn_on_callback_overflow();

        // A callback that polls again would overwrite dispatch_buffer_ while
        // the loop below iterates it. The outer call is already delivering in
        // order, so a nested one has nothing to do.
        if (dispatching_) return 0;
        dispatching_ = true;
        struct Reset { bool& f; ~Reset() { f = false; } } reset{dispatching_};

        // Copy out events under the lock; clear() preserves capacity so the
        // producer side never has to reallocate inside the trampoline. The
        // local `dispatch_buffer_` is reused across calls for the same
        // reason on the consumer side.
        {
            std::lock_guard<std::mutex> lock(cb_queue_mutex_);
            // Use assign-from-iterators so dispatch_buffer_ keeps its own
            // capacity across calls and only grows once.
            dispatch_buffer_.assign(cb_queue_.begin(), cb_queue_.end());
            cb_queue_.clear();
        }

        size_t delivered = 0;
        try {
            for (; delivered < dispatch_buffer_.size(); ++delivered) {
                dispatch_one(dispatch_buffer_[delivered]);
            }
        } catch (...) {
            // Put the undelivered tail back ahead of anything queued since,
            // so the next poll resumes in order; the queue was cleared above.
            std::lock_guard<std::mutex> lock(cb_queue_mutex_);
            cb_queue_.insert(cb_queue_.begin(),
                             dispatch_buffer_.begin() + (std::ptrdiff_t)(delivered + 1),
                             dispatch_buffer_.end());
            throw;
        }
        return static_cast<int>(delivered);
    }

    void dispatch_one(const CallbackEvent& ev) {
        switch (ev.type) {
            case CallbackEvent::Change:
                if (change_callback_.is_valid() && !change_callback_.is_none())
                    change_callback_(ev.int_val);
                break;
            case CallbackEvent::ParamValue:
                if (param_value_callback_.is_valid() && !param_value_callback_.is_none())
                    param_value_callback_(ev.int_val, ev.float_val);
                break;
            case CallbackEvent::GestureBegin:
                if (param_gesture_callback_.is_valid() && !param_gesture_callback_.is_none())
                    param_gesture_callback_(ev.int_val, true);
                break;
            case CallbackEvent::GestureEnd:
                if (param_gesture_callback_.is_valid() && !param_gesture_callback_.is_none())
                    param_gesture_callback_(ev.int_val, false);
                break;
        }
    }

    // Number of callback events dropped because the bounded queue was full.
    // Resets to zero on read; useful for diagnostics if poll_callbacks() is
    // not being drained frequently enough.
    int callback_events_dropped() {
        return cb_queue_dropped_.exchange(0, std::memory_order_relaxed);
    }

    // Warn once per plugin after the first dropped event, so a callback that
    // is never polled does not fail silently. Call with no lock held: a
    // warning filter can run Python that calls back into this plugin.
    void warn_on_callback_overflow() {
        if (!cb_overflowed_.load(std::memory_order_relaxed)
            || cb_overflow_warned_.exchange(true))
            return;
        nb::gil_scoped_acquire gil;
        if (PyErr_WarnEx(PyExc_RuntimeWarning,
                         "plugin callback queue is full (1024 events) and is "
                         "dropping events; call poll_callbacks() regularly",
                         1) < 0)
            throw nb::python_error();
    }

    // ---- cyclic garbage collection ----
    //
    // Plugin holds Python callables. A callable defined at module scope
    // reaches its module's __dict__ through __globals__, and that dict
    // normally holds the Plugin too -- so `plugin.set_param_value_callback(
    // lambda i, v: ...)` closes a reference cycle that runs through a C++
    // member. Python's collector cannot see an edge held in C++ unless the
    // type says where to look, so without these the cycle is uncollectable
    // and the Plugin leaks for the life of the process, taking its native
    // instance and the loaded plugin bundle with it.
    //
    // The callbacks are the only Python references held here; the deferred
    // dispatch queue carries plain scalars, not objects.
    static int tp_traverse(PyObject* self, visitproc visit, void* arg) {
        // Instances are GC-tracked from allocation, which is before the C++
        // constructor runs, so nothing may be read until the object is ready.
        if (nb::inst_ready(self)) {
            Plugin* p = nb::inst_ptr<Plugin>(self);
            Py_VISIT(p->change_callback_.ptr());
            Py_VISIT(p->param_value_callback_.ptr());
            Py_VISIT(p->param_gesture_callback_.ptr());
        }
        // Heap types must visit their type object.
        Py_VISIT(Py_TYPE(self));
        return 0;
    }

    static int tp_clear(PyObject* self) {
        if (nb::inst_ready(self)) {
            Plugin* p = nb::inst_ptr<Plugin>(self);
            // Only the Python references are dropped. The native callbacks
            // stay registered: unregistering takes the plugin's state mutex,
            // and taking a lock inside a GC pass invites a deadlock. It is
            // safe to leave them -- poll_callbacks() checks each holder for
            // validity before calling, and a cleared holder is invalid, so a
            // trampoline that fires after this dispatches to nothing.
            p->change_callback_.reset();
            p->param_value_callback_.reset();
            p->param_gesture_callback_.reset();
        }
        return 0;
    }

private:
    MH_Plugin* plugin_ = nullptr;  // handle_->p while open; nullptr after close
    PluginRef handle_;
    // Held by native calls that run without the GIL, and by close(), so a
    // close() from another thread waits rather than freeing mid-call.
    mutable std::mutex busy_;
    double sample_rate_;
    int max_block_size_;
    // Passed to each process call; see parse_midi_block.
    SysExBuffer sysex_;

    // Take ownership of plugin_ after a successful open, and pre-allocate
    // the callback queues so the audio-thread trampoline never has to
    // allocate (clear() rather than swap() keeps the capacity).
    void adopt_native() {
        handle_ = std::make_shared<PluginHandle>(plugin_);
        cb_queue_.reserve(CB_QUEUE_CAPACITY);
        dispatch_buffer_.reserve(CB_QUEUE_CAPACITY);
    }
    bool non_realtime_ = false;

    // Python callback holders (prevent GC). Reachable by the collector
    // through tp_traverse above -- see the note there for why that matters.
    nb::object change_callback_;
    nb::object param_value_callback_;
    nb::object param_gesture_callback_;

    // Bounded, capacity-preserving queue for deferred callback dispatch.
    // Trampolines push events here from any thread (including the audio
    // thread) without acquiring the GIL. Python drains via poll_callbacks().
    //
    // RT-safety on the producer side rests on three properties:
    //   1. cb_queue_ is reserve()'d to CB_QUEUE_CAPACITY at construction.
    //   2. push_back on a vector with sufficient capacity does not allocate.
    //   3. poll_callbacks() uses clear() (not swap) so capacity is preserved
    //      across drains.
    // The mutex hold is microseconds (one push_back, no allocation). When
    // the queue is full, events are dropped and counted in
    // cb_queue_dropped_; the producer never blocks waiting for the consumer.
    static constexpr size_t CB_QUEUE_CAPACITY = 1024;
    std::mutex cb_queue_mutex_;
    std::vector<CallbackEvent> cb_queue_;
    std::vector<CallbackEvent> dispatch_buffer_;   // owned by poll_callbacks
    bool dispatching_ = false;                     // poll_callbacks in progress
    std::atomic<int> cb_queue_dropped_{0};
    std::atomic<bool> cb_overflowed_{false};
    std::atomic<bool> cb_overflow_warned_{false};

    // Push helper: returns true if pushed, false if dropped (queue full).
    bool push_callback_event(const CallbackEvent& ev) {
        std::lock_guard<std::mutex> lock(cb_queue_mutex_);
        if (cb_queue_.size() >= CB_QUEUE_CAPACITY) {
            cb_queue_dropped_.fetch_add(1, std::memory_order_relaxed);
            cb_overflowed_.store(true, std::memory_order_relaxed);
            return false;
        }
        cb_queue_.push_back(ev);
        return true;
    }

    // Static trampolines -- enqueue events without touching the GIL.
    static void change_callback_trampoline(MH_Plugin*, int flags, void* user_data) {
        auto* self = static_cast<Plugin*>(user_data);
        self->push_callback_event({CallbackEvent::Change, flags, 0.0f});
    }

    static void param_value_callback_trampoline(MH_Plugin*, int param_index, float new_value, void* user_data) {
        auto* self = static_cast<Plugin*>(user_data);
        self->push_callback_event({CallbackEvent::ParamValue, param_index, new_value});
    }

    static void param_gesture_callback_trampoline(MH_Plugin*, int param_index, int gesture_starting, void* user_data) {
        auto* self = static_cast<Plugin*>(user_data);
        self->push_callback_event({gesture_starting ? CallbackEvent::GestureBegin : CallbackEvent::GestureEnd,
                                   param_index, 0.0f});
    }

    // Allow AudioDevice and PluginChain to access raw plugin pointer
    friend class AudioDevice;
    friend class PluginChain;
    friend class PluginGraph;

    // See LiveEntry. Declared last on purpose.
    LiveEntry live_{ [this] { close(); } };
};


// Python wrapper class for MH_PluginChain
class PluginChain {
public:
    static int tp_traverse(PyObject* self, visitproc visit, void* arg) {
        if (nb::inst_ready(self)) {
            PluginChain* c = nb::inst_ptr<PluginChain>(self);
            Py_VISIT(c->owner_.ptr());
        }
        Py_VISIT(Py_TYPE(self));
        return 0;
    }

    static int tp_clear(PyObject* self) {
        if (nb::inst_ready(self)) {
            PluginChain* c = nb::inst_ptr<PluginChain>(self);
            // Close before releasing the plugins the chain points into.
            c->close();
            c->owner_.reset();
        }
        return 0;
    }

    PluginChain(nb::list plugins)
    {
        if (nb::len(plugins) == 0) {
            throw std::runtime_error("Plugin chain must contain at least one plugin");
        }

        // Share each plugin's native handle: the chain keeps it alive even
        // if the Plugin is closed first.
        std::vector<MH_Plugin*> raw_ptrs;
        std::vector<PluginRef> handles;
        for (size_t i = 0; i < nb::len(plugins); ++i) {
            Plugin& p = nb::cast<Plugin&>(plugins[i]);
            handles.push_back(p.share(("PluginChain: plugin " + std::to_string(i)).c_str()));
            raw_ptrs.push_back(handles.back()->p);
            plugin_refs_.push_back(&p);
        }

        // Hold the caller's list so the raw plugin_refs_ cannot dangle. This
        // used to be an nb::keep_alive<1, 2> on the binding, which pins the
        // same lifetime in a nanobind side table the cycle collector cannot
        // walk -- see AudioDevice::owner_ for the full story.
        owner_ = std::move(plugins);

        char err[1024] = {0};
        chain_ = mh_chain_create(raw_ptrs.data(), static_cast<int>(raw_ptrs.size()),
                                  err, sizeof(err));
        if (!chain_) {
            throw std::runtime_error(std::string("Failed to create plugin chain: ") + err);
        }
        handle_ = std::make_shared<ChainHandle>(chain_, std::move(handles));
    }

    ~PluginChain() {
        close();
    }

    // Releases this wrapper's reference; a bus or device still using the
    // chain keeps it alive. Waits for a process call on another thread.
    void close() {
        std::lock_guard<std::mutex> busy(busy_);
        chain_ = nullptr;
        handle_.reset();
    }

    ChainRef share(const char* what) const {
        if (!handle_)
            throw std::runtime_error(std::string(what) + ": chain is closed");
        return handle_;
    }

    PluginChain& enter() { return *this; }
    void exit(nb::object, nb::object, nb::object) { close(); }

    PluginChain(const PluginChain&) = delete;
    PluginChain& operator=(const PluginChain&) = delete;
    PluginChain(PluginChain&&) = delete;
    PluginChain& operator=(PluginChain&&) = delete;

    // Properties
    int num_plugins() const {
        return mh_chain_get_num_plugins(chain_);
    }

    int latency_samples() const {
        return mh_chain_get_latency_samples(chain_);
    }

    int midi_dropped() const {
        return mh_chain_get_midi_dropped(chain_);
    }

    int num_input_channels() const {
        return mh_chain_get_num_input_channels(chain_);
    }

    int num_output_channels() const {
        return mh_chain_get_num_output_channels(chain_);
    }

    double get_sample_rate() const {
        return mh_chain_get_sample_rate(chain_);
    }

    double tail_seconds() const {
        return mh_chain_get_tail_seconds(chain_);
    }

    int max_block_size() const {
        return mh_chain_get_max_block_size(chain_);
    }

    // Reset all plugins
    void reset() {
        if (!mh_chain_reset(chain_)) {
            throw std::runtime_error("Failed to reset plugin chain");
        }
    }

    // Non-realtime mode
    void set_non_realtime(bool non_realtime) {
        if (!mh_chain_set_non_realtime(chain_, non_realtime ? 1 : 0)) {
            throw std::runtime_error("Failed to set non-realtime mode");
        }
    }

    // Get a plugin from the chain by index
    Plugin* get_plugin(int index) {
        if (index < 0 || index >= static_cast<int>(plugin_refs_.size())) {
            throw std::runtime_error("Plugin index out of range");
        }
        return plugin_refs_[index];
    }

    // Per-plugin dry/wet mix
    void set_mix(int plugin_index, float mix) {
        if (plugin_index < 0 ||
            plugin_index >= static_cast<int>(plugin_refs_.size())) {
            throw std::runtime_error("Plugin index out of range");
        }
        if (mix < 0.0f || mix > 1.0f) {
            throw std::runtime_error("mix must be in [0.0, 1.0]");
        }
        if (!mh_chain_set_mix(chain_, plugin_index, mix)) {
            const int latency =
                mh_get_latency_samples(mh_chain_get_plugin(chain_, plugin_index));
            if (mix < 1.0f && latency > mh_chain_get_sample_rate(chain_))
                throw std::runtime_error(
                    "Plugin reports " + std::to_string(latency) + " samples of "
                    "latency, more than the 1 s the dry path can be delayed to match.");
            throw std::runtime_error(
                "Plugin's input and output channel counts must match for "
                "dry/wet mix to be enabled.");
        }
    }

    float get_mix(int plugin_index) {
        if (plugin_index < 0 ||
            plugin_index >= static_cast<int>(plugin_refs_.size())) {
            throw std::runtime_error("Plugin index out of range");
        }
        float v = mh_chain_get_mix(chain_, plugin_index);
        if (v < 0.0f) {
            throw std::runtime_error("Failed to get mix");
        }
        return v;
    }

    // Process audio (no MIDI)
    void process(AudioArray input, AudioArray output) {
        // Bound with the GIL released for the whole call.
        std::lock_guard<std::mutex> busy(busy_);
        int in_channels = checked_dim(input.shape(0));
        int out_channels = checked_dim(output.shape(0));
        int in_frames = checked_dim(input.shape(1));
        int out_frames = checked_dim(output.shape(1));

        validate_process_shape(in_channels, out_channels, in_frames, out_frames,
                               mh_chain_get_num_input_channels(chain_),
                               mh_chain_get_num_output_channels(chain_),
                               mh_chain_get_max_block_size(chain_));

        std::vector<const float*> in_ptrs(in_channels);
        std::vector<float*> out_ptrs(out_channels);

        for (int ch = 0; ch < in_channels; ++ch) {
            in_ptrs[ch] = input.data() + ch * in_frames;
        }
        for (int ch = 0; ch < out_channels; ++ch) {
            out_ptrs[ch] = output.data() + ch * out_frames;
        }

        if (!mh_chain_process(chain_, in_ptrs.data(), out_ptrs.data(), in_frames)) {
            throw std::runtime_error("Chain process failed");
        }
        zero_unwritten(out_ptrs, mh_chain_get_num_output_channels(chain_), in_frames);
    }

    // Process with MIDI
    nb::list process_midi(AudioArray input, AudioArray output, nb::list midi_in,
                          int midi_out_capacity)
    {
        check_midi_capacity(midi_out_capacity);
        int in_channels = checked_dim(input.shape(0));
        int out_channels = checked_dim(output.shape(0));
        int in_frames = checked_dim(input.shape(1));
        int out_frames = checked_dim(output.shape(1));

        validate_process_shape(in_channels, out_channels, in_frames, out_frames,
                               mh_chain_get_num_input_channels(chain_),
                               mh_chain_get_num_output_channels(chain_),
                               mh_chain_get_max_block_size(chain_));

        std::vector<MH_MidiEvent> midi_events = parse_midi_block(midi_in, sysex_);

        std::vector<const float*> in_ptrs(in_channels);
        std::vector<float*> out_ptrs(out_channels);

        for (int ch = 0; ch < in_channels; ++ch) {
            in_ptrs[ch] = input.data() + ch * in_frames;
        }
        for (int ch = 0; ch < out_channels; ++ch) {
            out_ptrs[ch] = output.data() + ch * out_frames;
        }

        // Output MIDI buffer (capped at midi_out_capacity; excess dropped)
        std::vector<MH_MidiEvent> midi_out(midi_out_capacity);
        int num_midi_out = 0;

        // Release the GIL for the native call only -- the surrounding code
        // touches Python objects (the MIDI lists), so a whole-function
        // call_guard would be unsafe. Errors are raised after the GIL is back.
        bool ok;
        {
            nb::gil_scoped_release nogil;
            std::lock_guard<std::mutex> busy(busy_);
            ok = mh_chain_process_midi_io_pool(chain_, in_ptrs.data(), out_ptrs.data(), in_frames,
                                               midi_events.data(), static_cast<int>(midi_events.size()),
                                               midi_out.data(), midi_out_capacity, &num_midi_out,
                                               sysex_.get()) != 0;
        }
        if (!ok) {
            throw std::runtime_error("Chain process failed");
        }
        zero_unwritten(out_ptrs, mh_chain_get_num_output_channels(chain_), in_frames);

        // Convert MIDI output to Python list
        nb::list result;
        for (int i = 0; i < num_midi_out; ++i) {
            result.append(sysex_.to_py(midi_out[i]));
        }
        return result;
    }

    // Process with sample-accurate automation
    // num_params[i]: parameter count of chain slot i.
    static MH_ChainParamChange parse_chain_param_change(
            nb::handle item, const std::vector<int>& num_params, int max_offset) {
        const char* what = "automation entry";
        nb::tuple t = require_tuple(
            item, 4, what, "(sample_offset, plugin_index, param_index, value)");
        MH_ChainParamChange c;
        c.sample_offset = tuple_int(t, 0, what, "sample_offset", 0, max_offset);
        c.plugin_index = tuple_int(t, 1, what, "plugin_index", 0,
                                   (int) num_params.size() - 1);
        c.param_index = tuple_int(t, 2, what, "param_index", 0,
                                  num_params[(size_t) c.plugin_index] - 1);
        c.value = tuple_finite_float(t, 3, what, "value");
        return c;
    }

    nb::list process_auto(AudioArray input, AudioArray output,
                          nb::list midi_in, nb::list param_changes,
                          int midi_out_capacity)
    {
        check_midi_capacity(midi_out_capacity);
        int in_channels = checked_dim(input.shape(0));
        int out_channels = checked_dim(output.shape(0));
        int in_frames = checked_dim(input.shape(1));
        int out_frames = checked_dim(output.shape(1));

        validate_process_shape(in_channels, out_channels, in_frames, out_frames,
                               mh_chain_get_num_input_channels(chain_),
                               mh_chain_get_num_output_channels(chain_),
                               mh_chain_get_max_block_size(chain_));

        std::vector<MH_MidiEvent> midi_events = parse_midi_block(midi_in, sysex_);

        // Convert param changes (4-tuples: sample_offset, plugin_index, param_index, value)
        std::vector<int> num_params((size_t) mh_chain_get_num_plugins(chain_));
        for (size_t k = 0; k < num_params.size(); ++k)
            num_params[k] = mh_get_num_params(mh_chain_get_plugin(chain_, (int) k));
        std::vector<MH_ChainParamChange> changes;
        for (size_t i = 0; i < nb::len(param_changes); ++i) {
            changes.push_back(parse_chain_param_change(param_changes[i], num_params, in_frames - 1));
        }
        sort_by_offset(midi_events);
        sort_by_offset(changes);

        // Set up channel pointers
        std::vector<const float*> in_ptrs(in_channels);
        std::vector<float*> out_ptrs(out_channels);

        for (int ch = 0; ch < in_channels; ++ch) {
            in_ptrs[ch] = input.data() + ch * in_frames;
        }
        for (int ch = 0; ch < out_channels; ++ch) {
            out_ptrs[ch] = output.data() + ch * out_frames;
        }

        // Output MIDI buffer (capped at midi_out_capacity; excess dropped)
        std::vector<MH_MidiEvent> midi_out(midi_out_capacity);
        int num_midi_out = 0;

        // Release the GIL for the native call only -- the surrounding code
        // touches Python objects (the MIDI lists), so a whole-function
        // call_guard would be unsafe. Errors are raised after the GIL is back.
        bool ok;
        {
            nb::gil_scoped_release nogil;
            std::lock_guard<std::mutex> busy(busy_);
            ok = mh_chain_process_auto_pool(chain_, in_ptrs.data(), out_ptrs.data(), in_frames,
                                            midi_events.data(), static_cast<int>(midi_events.size()),
                                            midi_out.data(), midi_out_capacity, &num_midi_out,
                                            changes.data(), static_cast<int>(changes.size()),
                                            sysex_.get()) != 0;
        }
        if (!ok) {
            throw std::runtime_error("Chain process_auto failed");
        }
        zero_unwritten(out_ptrs, mh_chain_get_num_output_channels(chain_), in_frames);

        // Convert MIDI output to Python list
        nb::list result;
        for (int i = 0; i < num_midi_out; ++i) {
            result.append(sysex_.to_py(midi_out[i]));
        }
        return result;
    }

private:
    MH_PluginChain* chain_ = nullptr;  // handle_->c while open; nullptr after close
    ChainRef handle_;
    mutable std::mutex busy_;  // see Plugin::busy_
    SysExBuffer sysex_;  // see Plugin::sysex_
    std::vector<Plugin*> plugin_refs_;  // Keep references to prevent plugins from being GC'd
    // The caller's list, holding the Plugin objects plugin_refs_ points at.
    // Reachable by the collector through tp_traverse above; see the note at
    // the assignment in the constructor.
    nb::object owner_;

    // Allow AudioDevice and PluginBus to access the raw chain pointer.
    friend class AudioDevice;
    friend class PluginBus;

    // See LiveEntry. Declared last on purpose.
    LiveEntry live_{ [this] { close(); } };
};


// Python wrapper class for MH_PluginBus
class PluginBus {
public:
    static int tp_traverse(PyObject* self, visitproc visit, void* arg) {
        if (nb::inst_ready(self)) {
            PluginBus* b = nb::inst_ptr<PluginBus>(self);
            Py_VISIT(b->owner_.ptr());
        }
        Py_VISIT(Py_TYPE(self));
        return 0;
    }

    static int tp_clear(PyObject* self) {
        if (nb::inst_ready(self)) {
            PluginBus* b = nb::inst_ptr<PluginBus>(self);
            b->close();
            b->owner_.reset();
        }
        return 0;
    }

    PluginBus(int num_in_channels, int num_out_channels,
                int max_block_size, double sample_rate)
    {
        char err[256] = {0};
        graph_ = mh_bus_create(num_in_channels, num_out_channels,
                                  max_block_size, sample_rate,
                                  err, sizeof(err));
        if (!graph_) {
            throw std::runtime_error(
                std::string("Failed to create plugin graph: ") + err);
        }
    }

    ~PluginBus() { close(); }

    void close() {
        std::lock_guard<std::mutex> busy(busy_);
        if (graph_) {
            mh_bus_close(graph_);
            graph_ = nullptr;
        }
        branch_handles_.clear();  // after the bus that processes through them
    }

    PluginBus(const PluginBus&) = delete;
    PluginBus& operator=(const PluginBus&) = delete;

    PluginBus& enter() { return *this; }
    void exit(nb::object, nb::object, nb::object) { close(); }

    int add_branch(PluginChain& chain, float gain) {
        require_finite(gain, "gain");
        // mh_bus_add_branch reallocates the branch table a process call reads.
        std::lock_guard<std::mutex> busy(busy_);
        ChainRef handle = chain.share("add_branch");
        char err[256] = {0};
        int idx = mh_bus_add_branch(graph_, handle->c, gain,
                                       err, sizeof(err));
        if (idx < 0) {
            throw std::runtime_error(
                std::string("Failed to add graph branch: ") + err);
        }
        branch_refs_.push_back(&chain);
        branch_handles_.push_back(std::move(handle));
        // Held here rather than by nb::keep_alive so the collector can see it.
        if (!owner_.is_valid())
            owner_ = nb::list();
        nb::cast<nb::list>(owner_).append(nb::find(&chain));
        return idx;
    }

    void set_branch_gain(int branch_index, float gain) {
        require_finite(gain, "gain");
        if (!mh_bus_set_branch_gain(graph_, branch_index, gain)) {
            throw std::runtime_error("Branch index out of range");
        }
    }

    float get_branch_gain(int branch_index) {
        float g = mh_bus_get_branch_gain(graph_, branch_index);
        if (std::isnan(g)) {
            throw std::runtime_error("Branch index out of range");
        }
        return g;
    }

    int num_branches() const {
        return mh_bus_get_num_branches(graph_);
    }

    int num_input_channels() const {
        return mh_bus_get_num_input_channels(graph_);
    }

    int num_output_channels() const {
        return mh_bus_get_num_output_channels(graph_);
    }

    double get_sample_rate() const {
        return mh_bus_get_sample_rate(graph_);
    }

    int max_block_size() const {
        return mh_bus_get_max_block_size(graph_);
    }

    int latency_samples() const {
        return mh_bus_get_latency_samples(graph_);
    }

    double tail_seconds() const {
        return mh_bus_get_tail_seconds(graph_);
    }

    void process(AudioArray input, AudioArray output) {
        // Bound with the GIL released for the whole call.
        std::lock_guard<std::mutex> busy(busy_);
        int in_ch = checked_dim(input.shape(0));
        int out_ch = checked_dim(output.shape(0));
        int in_fr = checked_dim(input.shape(1));
        int out_fr = checked_dim(output.shape(1));

        validate_process_shape(in_ch, out_ch, in_fr, out_fr,
                               mh_bus_get_num_input_channels(graph_),
                               mh_bus_get_num_output_channels(graph_),
                               mh_bus_get_max_block_size(graph_));

        std::vector<const float*> in_ptrs(in_ch);
        std::vector<float*> out_ptrs(out_ch);
        for (int c = 0; c < in_ch; ++c)
            in_ptrs[c] = input.data() + c * in_fr;
        for (int c = 0; c < out_ch; ++c)
            out_ptrs[c] = output.data() + c * out_fr;

        if (!mh_bus_process(graph_, in_ptrs.data(), out_ptrs.data(), in_fr)) {
            throw std::runtime_error("Bus process failed");
        }
        zero_unwritten(out_ptrs, mh_bus_get_num_output_channels(graph_), in_fr);
    }

    // Fan audio + MIDI to every branch (MIDI to each branch's first
    // plugin), summing branch outputs. Enables layering one MIDI part
    // across parallel instruments. Returns a (events, overflow) tuple: the
    // merged branch MIDI (time-ordered by sample offset) so parallel MIDI
    // effects (e.g. a layer of arpeggiators) can be chained downstream,
    // and a bool that is True if the merge filled midi_out_capacity and
    // events may have been dropped.
    nb::tuple process_midi(AudioArray input, AudioArray output,
                           nb::list midi_in, int midi_out_capacity) {
        check_midi_capacity(midi_out_capacity);
        int in_ch = checked_dim(input.shape(0));
        int out_ch = checked_dim(output.shape(0));
        int in_fr = checked_dim(input.shape(1));
        int out_fr = checked_dim(output.shape(1));

        validate_process_shape(in_ch, out_ch, in_fr, out_fr,
                               mh_bus_get_num_input_channels(graph_),
                               mh_bus_get_num_output_channels(graph_),
                               mh_bus_get_max_block_size(graph_));

        std::vector<MH_MidiEvent> midi_events = parse_midi_block(midi_in, sysex_);

        std::vector<const float*> in_ptrs(in_ch);
        std::vector<float*> out_ptrs(out_ch);
        for (int c = 0; c < in_ch; ++c)
            in_ptrs[c] = input.data() + c * in_fr;
        for (int c = 0; c < out_ch; ++c)
            out_ptrs[c] = output.data() + c * out_fr;

        // Merged branch MIDI out (capped at midi_out_capacity; excess
        // events are dropped and reported via the overflow flag).
        std::vector<MH_MidiEvent> midi_out(midi_out_capacity);
        int num_midi_out = 0;
        int overflow = 0;

        // Release the GIL for the native call only -- the surrounding code
        // touches Python objects (the MIDI lists), so a whole-function
        // call_guard would be unsafe. Errors are raised after the GIL is back.
        bool ok;
        {
            nb::gil_scoped_release nogil;
            std::lock_guard<std::mutex> busy(busy_);
            ok = mh_bus_process_midi_io_pool(graph_, in_ptrs.data(), out_ptrs.data(),
                                             in_fr, midi_events.data(),
                                             static_cast<int>(midi_events.size()),
                                             midi_out.data(), midi_out_capacity,
                                             &num_midi_out, &overflow, sysex_.get()) != 0;
        }
        if (!ok) {
            throw std::runtime_error("Bus process failed");
        }
        zero_unwritten(out_ptrs, mh_bus_get_num_output_channels(graph_), in_fr);

        nb::list result;
        for (int i = 0; i < num_midi_out; ++i) {
            result.append(sysex_.to_py(midi_out[i]));
        }
        return nb::make_tuple(result, overflow != 0);
    }

private:
    MH_PluginBus* graph_ = nullptr;
    SysExBuffer sysex_;  // see Plugin::sysex_
    std::vector<ChainRef> branch_handles_;  // native chains, alive while the bus is
    std::mutex busy_;  // see Plugin::busy_
    std::vector<PluginChain*> branch_refs_;  // keep branches alive
    nb::object owner_;  // list of the branch Python objects; see tp_traverse

    // See LiveEntry. Declared last on purpose.
    LiveEntry live_{ [this] { close(); } };
};


// Python wrapper class for MH_PluginGraph (general-DAG executor).
// Plugin refs are kept alive via plugin_refs_; add_plugin also appends the
// Plugin's Python object to owner_, which ties its lifetime to this graph and
// keeps the edge visible to the cycle collector.
class PluginGraph {
public:
    static int tp_traverse(PyObject* self, visitproc visit, void* arg) {
        if (nb::inst_ready(self)) {
            PluginGraph* g = nb::inst_ptr<PluginGraph>(self);
            Py_VISIT(g->owner_.ptr());
        }
        Py_VISIT(Py_TYPE(self));
        return 0;
    }

    static int tp_clear(PyObject* self) {
        if (nb::inst_ready(self)) {
            PluginGraph* g = nb::inst_ptr<PluginGraph>(self);
            g->close();
            g->owner_.reset();
        }
        return 0;
    }

    PluginGraph(int max_block_size, double sample_rate)
    {
        char err[256] = {0};
        graph_ = mh_graph_create(max_block_size, sample_rate,
                                    err, sizeof(err));
        if (!graph_)
            throw std::runtime_error(
                std::string("Failed to create PluginGraph: ") + err);
    }

    ~PluginGraph() { close(); }

    void close() {
        std::lock_guard<std::mutex> busy(busy_);
        if (graph_) {
            mh_graph_close(graph_);
            graph_ = nullptr;
        }
        node_plugins_.clear();  // after the graph that processes through them
    }

    PluginGraph(const PluginGraph&) = delete;
    PluginGraph& operator=(const PluginGraph&) = delete;

    PluginGraph& enter() { return *this; }
    void exit(nb::object, nb::object, nb::object) { close(); }

    int add_plugin(Plugin& p) {
        PluginRef handle = p.share("add_plugin");
        char err[256] = {0};
        int id = mh_graph_add_plugin(graph_, handle->p,
                                        err, sizeof(err));
        if (id < 0)
            throw std::runtime_error(
                std::string("add_plugin failed: ") + err);
        plugin_refs_.push_back(&p);
        node_plugins_[id] = std::move(handle);
        // Held here rather than by nb::keep_alive so the collector can see it.
        if (!owner_.is_valid())
            owner_ = nb::list();
        nb::cast<nb::list>(owner_).append(nb::find(&p));
        return id;
    }

    int add_input(int channels) {
        char err[256] = {0};
        int id = mh_graph_add_input(graph_, channels,
                                       err, sizeof(err));
        if (id < 0)
            throw std::runtime_error(
                std::string("add_input failed: ") + err);
        return id;
    }

    int add_output(int channels) {
        char err[256] = {0};
        int id = mh_graph_add_output(graph_, channels,
                                        err, sizeof(err));
        if (id < 0)
            throw std::runtime_error(
                std::string("add_output failed: ") + err);
        return id;
    }

    int add_mix(int num_inputs, int channels) {
        char err[256] = {0};
        int id = mh_graph_add_mix(graph_, num_inputs, channels,
                                     err, sizeof(err));
        if (id < 0)
            throw std::runtime_error(
                std::string("add_mix failed: ") + err);
        return id;
    }

    int add_pick_channel(int in_channels, int channel_index) {
        char err[256] = {0};
        int id = mh_graph_add_pick_channel(graph_, in_channels,
                                              channel_index,
                                              err, sizeof(err));
        if (id < 0)
            throw std::runtime_error(
                std::string("add_pick_channel failed: ") + err);
        return id;
    }

    int add_merge_channels(int out_channels) {
        char err[256] = {0};
        int id = mh_graph_add_merge_channels(graph_, out_channels,
                                                err, sizeof(err));
        if (id < 0)
            throw std::runtime_error(
                std::string("add_merge_channels failed: ") + err);
        return id;
    }

    int add_delay(int channels, int samples) {
        char err[256] = {0};
        int id = mh_graph_add_delay(graph_, channels, samples,
                                    err, sizeof(err));
        if (id < 0)
            throw std::runtime_error(
                std::string("add_delay failed: ") + err);
        return id;
    }

    int add_signal(int channels, const std::string& type, double level_db,
                   double freq, double f0, double f1, double length_seconds,
                   double repeat_seconds, long long seed) {
        MH_SignalParams p{};
        if      (type == "sine")    p.type = MH_SIGNAL_SINE;
        else if (type == "noise")   p.type = MH_SIGNAL_NOISE;
        else if (type == "sweep")   p.type = MH_SIGNAL_SWEEP;
        else if (type == "impulse") p.type = MH_SIGNAL_IMPULSE;
        else throw nb::value_error(("unknown signal type '" + type
            + "' (expected sine, noise, sweep or impulse)").c_str());
        if (seed < 0 || seed > 0xFFFFFFFFLL)
            throw nb::value_error(("seed must be in [0, 4294967295], got "
                + std::to_string(seed)).c_str());
        p.level_db       = level_db;
        p.freq           = freq;
        p.f0             = f0;
        p.f1             = f1;
        p.length_seconds = length_seconds;
        p.repeat_seconds = repeat_seconds;
        p.seed           = (unsigned int) seed;
        char err[256] = {0};
        int id = mh_graph_add_signal(graph_, channels, &p, err, sizeof(err));
        if (id < 0)
            throw std::runtime_error(
                std::string("add_signal failed: ") + err);
        return id;
    }

    // Build params from a kwargs-style dict; missing fields use C
    // defaults so callers only set what they need for their op.
    static MH_MidiProcessorParamsEx parse_processor_params(nb::dict p) {
        MH_MidiProcessorParamsEx x{};
        auto& out = x.base;
        out.op                  = MH_MIDI_OP_FILTER;
        out.min_note            = 0;
        out.max_note            = 127;
        out.channel_mask        = 0xFFFF;
        out.transpose_semitones = 0;
        out.velocity_gamma      = 1.0f;
        for (int i = 0; i < 16; ++i) x.channel_map[i] = i;
        x.out_max = 127;
        // Ranges are checked by the C layer; this only rejects non-numbers,
        // which nb::cast reported as a bare std::bad_cast.
        auto num = [](nb::handle v, const std::string& k, auto& dst) {
            if (!nb::try_cast(v, dst))
                throw nb::value_error(
                    ("MIDI processor param " + k + " must be a number in range, got "
                     + nb::repr(v).c_str()).c_str());
        };
        for (auto item : p) {
            auto k = nb::cast<std::string>(item.first);
            if (k == "op") {
                int op = 0;
                num(item.second, k, op);
                // Casting an int outside the enum's range is undefined.
                if (op < MH_MIDI_OP_FILTER || op > MH_MIDI_OP_CC_MAP)
                    throw nb::value_error(
                        ("invalid MH_MidiOp " + std::to_string(op)).c_str());
                out.op = (MH_MidiOp) op;
            }
            else if (k == "min_note")      num(item.second, k, out.min_note);
            else if (k == "max_note")      num(item.second, k, out.max_note);
            else if (k == "channel_mask")  num(item.second, k, out.channel_mask);
            else if (k == "transpose_semitones") num(item.second, k, out.transpose_semitones);
            else if (k == "velocity_gamma")      num(item.second, k, out.velocity_gamma);
            else if (k == "src_cc")  num(item.second, k, x.src_cc);
            else if (k == "dst_cc")  num(item.second, k, x.dst_cc);
            else if (k == "out_min") num(item.second, k, x.out_min);
            else if (k == "out_max") num(item.second, k, x.out_max);
            else if (k == "channel_map") {
                std::vector<int> m;
                if (!nb::try_cast(item.second, m) || m.size() != 16)
                    throw nb::value_error(
                        ("channel_map must be a list of 16 ints, got "
                         + std::string(nb::repr(item.second).c_str())).c_str());
                for (int i = 0; i < 16; ++i) x.channel_map[i] = m[(size_t) i];
            }
            else throw std::runtime_error(
                std::string("unknown MIDI processor param: ") + k);
        }
        return x;
    }

    int add_midi_processor(nb::dict params) {
        char err[256] = {0};
        const auto cp = parse_processor_params(params);
        int id = mh_graph_add_midi_processor_ex(graph_, &cp,
                                                err, sizeof(err));
        if (id < 0)
            throw std::runtime_error(
                std::string("add_midi_processor failed: ") + err);
        return id;
    }

    void set_midi_processor_params(int node_id, nb::dict params) {
        const auto cp = parse_processor_params(params);
        if (!mh_graph_set_midi_processor_params_ex(graph_, node_id, &cp))
            throw std::runtime_error(
                "set_midi_processor_params failed (bad node id or kind, "
                "or params out of range)");
    }

    int add_midi_merge(int num_inputs) {
        char err[256] = {0};
        int id = mh_graph_add_midi_merge(graph_, num_inputs,
                                            err, sizeof(err));
        if (id < 0)
            throw std::runtime_error(
                std::string("add_midi_merge failed: ") + err);
        return id;
    }

    void connect_midi_port(int src, int dst, int dst_port) {
        char err[256] = {0};
        if (!mh_graph_connect_midi_port(graph_, src, dst, dst_port,
                                           err, sizeof(err)))
            throw std::runtime_error(
                std::string("connect_midi_port failed: ") + err);
    }

    int add_midi_input() {
        char err[256] = {0};
        int id = mh_graph_add_midi_input(graph_, err, sizeof(err));
        if (id < 0)
            throw std::runtime_error(
                std::string("add_midi_input failed: ") + err);
        return id;
    }

    int add_midi_output() {
        char err[256] = {0};
        int id = mh_graph_add_midi_output(graph_, err, sizeof(err));
        if (id < 0)
            throw std::runtime_error(
                std::string("add_midi_output failed: ") + err);
        return id;
    }

    void connect(int src, int dst, int dst_port) {
        char err[256] = {0};
        if (!mh_graph_connect(graph_, src, 0, dst, dst_port,
                                 err, sizeof(err)))
            throw std::runtime_error(
                std::string("connect failed: ") + err);
    }

    void connect_midi(int src, int dst) {
        char err[256] = {0};
        if (!mh_graph_connect_midi(graph_, src, dst,
                                      err, sizeof(err)))
            throw std::runtime_error(
                std::string("connect_midi failed: ") + err);
    }

    // The graph keeps a pointer into each scratch slot until the next
    // render_block. Parse into a local first, so a throw mid-parse cannot
    // leave that pointer on a freed or half-filled buffer.
    std::vector<MH_MidiEvent> parse_midi_list(nb::list events) {
        begin_block();
        std::vector<MH_MidiEvent> out;
        for (auto item : events) out.push_back(parse_midi_event(item, &sysex_));
        sort_by_offset(out);
        return out;
    }

    // The pool holds one block: the messages staged for the next render
    // and, after it, the ones plugins emitted. The first staging call or
    // render after a render starts the next block.
    void begin_block() {
        if (!sysex_rendered_) return;
        sysex_.clear();
        sysex_rendered_ = false;
    }

    void set_midi_input_events(int node_id, nb::list events) {
        // render_block reads the scratch slot this replaces.
        std::lock_guard<std::mutex> busy(busy_);
        auto parsed = parse_midi_list(events);
        auto& buf = midi_in_scratch_[node_id];
        buf.swap(parsed);
        if (!mh_graph_set_midi_input_events(
                graph_, node_id,
                buf.empty() ? nullptr : buf.data(),
                (int) buf.size()))
            throw std::runtime_error(
                "set_midi_input_events failed (bad node id or kind)");
    }

    // Stage MIDI straight onto a plugin node, with no MIDI_INPUT node
    // and no edge. An incoming MIDI edge takes precedence, so this is
    // for graphs that drive a plugin directly rather than wiring a MIDI
    // topology.
    void set_node_midi(int node_id, nb::list events) {
        // render_block reads the scratch slot this replaces.
        std::lock_guard<std::mutex> busy(busy_);
        auto parsed = parse_midi_list(events);
        auto& buf = midi_in_scratch_[node_id];
        buf.swap(parsed);
        if (!mh_graph_set_node_midi(
                graph_, node_id,
                buf.empty() ? nullptr : buf.data(),
                (int) buf.size()))
            throw std::runtime_error(
                "set_node_midi failed (node is not a plugin, or out of range)");
    }

    nb::list get_midi_output_events(int node_id) {
        int total = 0;
        if (!mh_graph_get_midi_output_events(graph_, node_id,
                                                nullptr, 0, &total))
            throw std::runtime_error(
                "get_midi_output_events failed (bad node id or kind)");
        std::vector<MH_MidiEvent> buf((size_t) total);
        if (total > 0) {
            int n = 0;
            mh_graph_get_midi_output_events(graph_, node_id,
                                               buf.data(), total, &n);
            buf.resize((size_t) n);
        }
        int dropped = 0;
        mh_graph_get_midi_output_dropped(graph_, node_id, &dropped);
        if (dropped > 0
            && PyErr_WarnFormat(PyExc_RuntimeWarning, 1,
                    "MIDI output node %d: %d events dropped this block at "
                    "it or upstream (per-node limit %d)", node_id, dropped,
                    MH_GRAPH_MIDI_OUTPUT_CAPACITY) < 0)
            throw nb::python_error();
        nb::list out;
        for (const auto& e : buf) out.append(sysex_.to_py(e));
        return out;
    }

    nb::tuple node_time(int node) {
        double seconds = 0.0;
        long long frames = 0;
        if (!mh_graph_get_node_time(graph_, node, &seconds, &frames))
            throw std::runtime_error("node_time failed (graph not compiled, or bad node)");
        return nb::make_tuple(seconds, frames);
    }

    void set_node_bypass(int node, bool bypass) {
        if (!mh_graph_set_node_bypass(graph_, node, bypass ? 1 : 0))
            throw std::runtime_error(
                "set_node_bypass failed (not a plugin node, or graph compiled)");
    }

    void set_mix_gain(int mix_node, int input_index, float gain) {
        if (!mh_graph_set_mix_gain(graph_, mix_node, input_index, gain))
            throw std::runtime_error(
                "set_mix_gain failed (bad node or input index)");
    }

    void compile() {
        char err[256] = {0};
        if (!mh_graph_compile(graph_, err, sizeof(err)))
            throw std::runtime_error(
                std::string("compile failed: ") + err);
    }

    // Stage parameter automation for a plugin node. `changes` is a
    // list of (sample_offset, param_index, value) tuples; cleared
    // after the next render_block call.
    void set_node_automation(int node_id, nb::list changes) {
        // render_block reads the scratch slot this replaces.
        std::lock_guard<std::mutex> busy(busy_);
        auto node = node_plugins_.find(node_id);
        if (node == node_plugins_.end())
            throw std::runtime_error(
                "set_node_automation failed (bad node id)");
        const int num_params = mh_get_num_params(node->second->p);
        std::vector<MH_ParamChange> parsed;
        for (auto item : changes)
            parsed.push_back(parse_param_change(item, num_params));
        sort_by_offset(parsed);
        // Copy into a scratch vector that outlives this Python call;
        // the graph reads it during the next render_block.
        auto& buf = autos_scratch_[node_id];
        buf.swap(parsed);
        if (!mh_graph_set_node_automation(
                graph_, node_id,
                buf.empty() ? nullptr : buf.data(),
                (int) buf.size()))
            throw std::runtime_error(
                "set_node_automation failed (bad node id)");
    }

    // Takes a list of 2D float32 ndarrays (one per input node, one
    // per output node), shape (channels, nframes). All output arrays
    // and all input arrays must share the same nframes value, and
    // each array's channel count must match its node's declared
    // count (validated by mh_graph_render_block).
    void render_block(nb::list inputs, nb::list outputs, int nframes) {
        const int num_in  = mh_graph_num_input_nodes(graph_);
        const int num_out = mh_graph_num_output_nodes(graph_);
        if ((int) inputs.size() != num_in)
            throw std::runtime_error(
                "inputs list length does not match num_input_nodes");
        if ((int) outputs.size() != num_out)
            throw std::runtime_error(
                "outputs list length does not match num_output_nodes");

        // Build per-node channel pointer tables. Each entry is a
        // vector<const float*> (input) or vector<float*> (output)
        // and we collect their .data() pointers into top-level
        // vectors that we pass to the C API.
        std::vector<std::vector<const float*>> in_ptrs_per_node(num_in);
        std::vector<std::vector<float*>>       out_ptrs_per_node(num_out);
        std::vector<const float* const*>       in_top(num_in);
        std::vector<float* const*>             out_top(num_out);

        for (int i = 0; i < num_in; ++i) {
            auto arr = nb::cast<AudioArray>(inputs[i]);
            const int ch = checked_dim(arr.shape(0));
            const int fr = checked_dim(arr.shape(1));
            if (fr < nframes)
                throw std::runtime_error(
                    "input array has fewer frames than nframes");
            in_ptrs_per_node[i].resize(ch);
            for (int c = 0; c < ch; ++c)
                in_ptrs_per_node[i][c] = arr.data() + (size_t) c * fr;
            in_top[i] = in_ptrs_per_node[i].data();
        }
        for (int i = 0; i < num_out; ++i) {
            auto arr = nb::cast<AudioArray>(outputs[i]);
            const int ch = checked_dim(arr.shape(0));
            const int fr = checked_dim(arr.shape(1));
            if (fr < nframes)
                throw std::runtime_error(
                    "output array has fewer frames than nframes");
            out_ptrs_per_node[i].resize(ch);
            for (int c = 0; c < ch; ++c)
                out_ptrs_per_node[i][c] = arr.data() + (size_t) c * fr;
            out_top[i] = out_ptrs_per_node[i].data();
        }

        begin_block();
        sysex_.reserve_output();
        bool ok;
        {
            // Native render only; the pointer tables above were built from
            // Python lists and must not be touched without the GIL.
            nb::gil_scoped_release nogil;
            std::lock_guard<std::mutex> busy(busy_);
            mh_graph_set_sysex_pool(graph_, sysex_.get());
            ok = mh_graph_render_block(graph_,
                                       in_top.data(),  num_in,
                                       out_top.data(), num_out,
                                       nframes) != 0;
            mh_graph_set_sysex_pool(graph_, nullptr);
        }
        sysex_rendered_ = true;
        if (!ok)
            throw std::runtime_error("render_block failed");
    }

    int num_nodes()        const { return mh_graph_num_nodes(graph_); }
    int num_input_nodes()  const { return mh_graph_num_input_nodes(graph_); }
    int num_output_nodes() const { return mh_graph_num_output_nodes(graph_); }
    bool is_compiled()     const { return mh_graph_is_compiled(graph_) != 0; }

private:
    MH_PluginGraph* graph_ = nullptr;
    std::vector<Plugin*> plugin_refs_;
    // Plugin node id -> native plugin, kept alive while the graph is.
    std::unordered_map<int, PluginRef> node_plugins_;
    std::mutex busy_;  // see Plugin::busy_
    nb::object owner_;  // list of the node Python objects; see tp_traverse
    // Per-node automation scratch buffers that outlive Python call
    // boundaries (the graph borrows pointers during render_block).
    std::unordered_map<int, std::vector<MH_ParamChange>> autos_scratch_;
    std::unordered_map<int, std::vector<MH_MidiEvent>>   midi_in_scratch_;
    SysExBuffer sysex_;  // see begin_block
    bool sysex_rendered_ = false;

    // See LiveEntry. Declared last on purpose.
    LiveEntry live_{ [this] { close(); } };
};


// Python wrapper class for MH_Session.
// The session holds one shared JUCE AudioPluginFormatManager and is
// passed to mh_session_open / mh_session_probe / mh_session_scan_directory
// so the format registration is paid once per session rather than once
// per plugin call.
class Session {
public:
    Session() {
        char err[256] = {0};
        session_ = mh_session_create(err, sizeof(err));
        if (!session_) {
            throw std::runtime_error(
                std::string("Failed to create session: ") + err);
        }
    }

    ~Session() { close(); }

    void close() {
        std::lock_guard<std::mutex> busy(busy_);
        if (session_) {
            mh_session_close(session_);
            session_ = nullptr;
        }
    }

    // For the loaders that run without the GIL: holds off close() until the
    // load returns, and raises if the session is already closed.
    std::unique_lock<std::mutex> hold() {
        std::unique_lock<std::mutex> busy(busy_);
        if (!session_) throw std::runtime_error("Session is closed");
        return busy;
    }

    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    Session& enter() { return *this; }
    void exit(nb::object, nb::object, nb::object) { close(); }

    MH_Session* raw() const { return session_; }

private:
    MH_Session* session_ = nullptr;
    std::mutex busy_;  // see Plugin::busy_

    // See LiveEntry. Declared last on purpose.
    LiveEntry live_{ [this] { close(); } };
};


// Python wrapper class for MH_AudioDevice
class AudioDevice {
public:
    // Constructor for single plugin
    AudioDevice(Plugin& plugin, double sample_rate = 0, int buffer_frames = 0,
                int output_channels = 0, int midi_input_port = -1, int midi_output_port = -1,
                bool capture = false, int playback_device_index = -1,
                int capture_device_index = -1)
        : plugin_handle_(plugin.share("AudioDevice"))
    {
        MH_AudioConfig config;
        config.sample_rate = sample_rate;
        config.buffer_frames = buffer_frames;
        config.output_channels = output_channels;
        config.midi_input_port = midi_input_port;
        config.midi_output_port = midi_output_port;
        config.capture = capture ? 1 : 0;
        config.playback_device_index = playback_device_index;
        config.capture_device_index = capture_device_index;

        char err[1024] = {0};
        device_ = mh_audio_open(plugin_handle_->p, &config, err, sizeof(err));
        if (!device_) {
            throw std::runtime_error(std::string("Failed to open audio device: ") + err);
        }
    }

    // Constructor for plugin chain
    AudioDevice(PluginChain& chain, double sample_rate = 0, int buffer_frames = 0,
                int output_channels = 0, int midi_input_port = -1, int midi_output_port = -1,
                bool capture = false, int playback_device_index = -1,
                int capture_device_index = -1)
        : chain_handle_(chain.share("AudioDevice"))
    {
        MH_AudioConfig config;
        config.sample_rate = sample_rate;
        config.buffer_frames = buffer_frames;
        config.output_channels = output_channels;
        config.midi_input_port = midi_input_port;
        config.midi_output_port = midi_output_port;
        config.capture = capture ? 1 : 0;
        config.playback_device_index = playback_device_index;
        config.capture_device_index = capture_device_index;

        char err[1024] = {0};
        device_ = mh_audio_open_chain(chain_handle_->c, &config, err, sizeof(err));
        if (!device_) {
            throw std::runtime_error(std::string("Failed to open audio device with chain: ") + err);
        }
    }

    ~AudioDevice() {
        if (device_) {
            mh_audio_close(device_);
            device_ = nullptr;
        }
    }

    AudioDevice(const AudioDevice&) = delete;
    AudioDevice& operator=(const AudioDevice&) = delete;
    AudioDevice(AudioDevice&&) = delete;
    AudioDevice& operator=(AudioDevice&&) = delete;

    void start() {
        if (!mh_audio_start(device_)) {
            throw std::runtime_error("Failed to start audio");
        }
    }

    void stop() {
        if (!mh_audio_stop(device_)) {
            throw std::runtime_error("Failed to stop audio");
        }
    }

    bool is_playing() const {
        return mh_audio_is_playing(device_) != 0;
    }

    double get_sample_rate() const {
        return mh_audio_get_sample_rate(device_);
    }

    int get_buffer_frames() const {
        return mh_audio_get_buffer_frames(device_);
    }

    int get_channels() const {
        return mh_audio_get_channels(device_);
    }

    // MIDI connection
    void connect_midi_input(int port_index) {
        if (!mh_audio_connect_midi_input(device_, port_index)) {
            throw std::runtime_error(std::string("Failed to connect MIDI input: ") +
                                     mh_audio_get_midi_error(device_));
        }
    }

    void connect_midi_output(int port_index) {
        if (!mh_audio_connect_midi_output(device_, port_index)) {
            throw std::runtime_error(std::string("Failed to connect MIDI output: ") +
                                     mh_audio_get_midi_error(device_));
        }
    }

    void disconnect_midi_input() {
        mh_audio_disconnect_midi_input(device_);
    }

    void disconnect_midi_output() {
        mh_audio_disconnect_midi_output(device_);
    }

    int get_midi_input_port() const {
        return mh_audio_get_midi_input_port(device_);
    }

    int get_midi_output_port() const {
        return mh_audio_get_midi_output_port(device_);
    }

    // Virtual MIDI ports
    void create_virtual_midi_input(const std::string& port_name) {
        if (!mh_audio_create_virtual_midi_input(device_, port_name.c_str())) {
            throw std::runtime_error(std::string("Failed to create virtual MIDI input: ") +
                                     mh_audio_get_midi_error(device_));
        }
    }

    void create_virtual_midi_output(const std::string& port_name) {
        if (!mh_audio_create_virtual_midi_output(device_, port_name.c_str())) {
            throw std::runtime_error(std::string("Failed to create virtual MIDI output: ") +
                                     mh_audio_get_midi_error(device_));
        }
    }

    bool is_midi_input_virtual() const {
        return mh_audio_is_midi_input_virtual(device_) != 0;
    }

    bool is_midi_output_virtual() const {
        return mh_audio_is_midi_output_virtual(device_) != 0;
    }

    // Send MIDI event programmatically
    void send_midi(int status, int data1, int data2) {
        if (status == MH_MIDI_SYSEX)
            throw nb::value_error("send_midi cannot send SysEx; use send_sysex");
        if (!mh_audio_send_midi(device_,
                                midi_byte(status, "status", 0x80, 0xFF),
                                midi_byte(data1, "data1", 0, 0x7F),
                                midi_byte(data2, "data2", 0, 0x7F))) {
            throw std::runtime_error("Failed to send MIDI (queue may be full)");
        }
    }

    void send_sysex(nb::bytes data) {
        const auto* d = reinterpret_cast<const unsigned char*>(data.c_str());
        const size_t n = data.size();
        if (n < 2 || d[0] != 0xF0 || d[n - 1] != 0xF7)
            throw nb::value_error("SysEx data must start with 0xF0 and end with 0xF7");
        if (n > MH_SYSEX_MAX_LEN)
            throw nb::value_error("SysEx message longer than 65535 bytes");
        for (size_t i = 1; i + 1 < n; ++i)
            if (d[i] >= 0x80)
                throw nb::value_error("SysEx data bytes must be below 0x80");
        if (!mh_audio_send_sysex(device_, d, (int) n))
            throw std::runtime_error("Failed to send SysEx (queue may be full)");
    }

    // ---- host playhead ----
    //
    // The audio thread owns the transport; these post commands to a ring it
    // drains each block, so a setter never blocks and its effect is visible
    // one block later.
    void set_transport_enabled(bool enabled) {
        mh_audio_set_transport_enabled(device_, enabled ? 1 : 0);
    }

    bool transport_enabled() const {
        return mh_audio_get_transport_enabled(device_) != 0;
    }

    void transport_play() { mh_audio_transport_play(device_); }
    void transport_stop() { mh_audio_transport_stop(device_); }

    void transport_set_bpm(double bpm) {
        if (!mh_audio_transport_set_bpm(device_, bpm))
            throw nb::value_error("bpm must be a finite number greater than 0");
    }

    void transport_set_time_sig(int numerator, int denominator) {
        if (!mh_audio_transport_set_time_sig(device_, numerator, denominator))
            throw nb::value_error("time signature parts must be greater than 0");
    }

    void transport_set_position(long long position_samples) {
        if (!mh_audio_transport_set_position(device_, position_samples))
            throw nb::value_error("position_samples must not be negative");
    }

    void transport_set_loop(bool enabled, long long start, long long end) {
        if (!mh_audio_transport_set_loop(device_, enabled ? 1 : 0, start, end))
            throw nb::value_error(
                "loop needs 0 <= start < end when enabled");
    }

    void transport_set_recording(bool recording) {
        mh_audio_transport_set_recording(device_, recording ? 1 : 0);
    }

    nb::object transport() const {
        MH_TransportInfo info;
        if (!mh_audio_get_transport(device_, &info))
            return nb::none();
        nb::dict d;
        d["bpm"] = info.bpm;
        d["time_sig_numerator"] = info.time_sig_numerator;
        d["time_sig_denominator"] = info.time_sig_denominator;
        d["position_samples"] = info.position_samples;
        d["position_beats"] = info.position_beats;
        d["is_playing"] = info.is_playing != 0;
        d["is_recording"] = info.is_recording != 0;
        d["is_looping"] = info.is_looping != 0;
        d["loop_start_samples"] = info.loop_start_samples;
        d["loop_end_samples"] = info.loop_end_samples;
        return d;
    }

    // Native OSC parameter input: the socket thread pushes straight to the
    // control ring, taking neither a lock nor the GIL.
    void connect_osc(int port) {
        if (!mh_audio_connect_osc(device_, port)) {
            throw std::runtime_error(
                "Failed to bind OSC port " + std::to_string(port) +
                " (in use, or not permitted)");
        }
    }

    void set_slot_name(int slot_index, nb::object name) {
        const char* text = nullptr;
        std::string held;
        if (!name.is_none()) {
            held = nb::cast<std::string>(name);
            text = held.c_str();
        }
        if (!mh_audio_set_slot_name(device_, slot_index, text)) {
            throw nb::value_error(
                "slot name must be alphanumeric and start with a letter, the "
                "slot must be in range, the name must not already belong to "
                "another slot, and OSC must not be connected yet");
        }
    }

    nb::object slot_name(int slot_index) const {
        const char* name = mh_audio_get_slot_name(device_, slot_index);
        return name ? nb::cast<nb::object>(nb::str(name)) : nb::none();
    }

    void disconnect_osc() {
        // No Python runs on this socket thread -- the native path parses the
        // address in C -- but releasing the GIL while joining a thread is the
        // rule here, and a future callback on that path would otherwise
        // reintroduce the deadlock silently.
        nb::gil_scoped_release nogil;
        mh_audio_disconnect_osc(device_);
    }

    int osc_port() const { return mh_audio_get_osc_port(device_); }

    // Send a parameter change programmatically. Goes through the ring the
    // audio thread drains, so the write lands at a defined point in the block
    // instead of racing processBlock through Plugin.set_param's mutex.
    // The audio thread skips a change it cannot apply without reporting it,
    // so the target and value are checked here, on the caller's thread.
    void check_param_target(int plugin_index, int param_index, float value) const {
        require_finite(value, "value");
        if (!device_) throw std::runtime_error("AudioDevice is closed");
        MH_Plugin* p = nullptr;
        if (chain_handle_) {
            const int n = mh_chain_get_num_plugins(chain_handle_->c);
            if (plugin_index < 0 || plugin_index >= n)
                field_error("send_param", "plugin_index", 0, n - 1);
            p = mh_chain_get_plugin(chain_handle_->c, plugin_index);
        } else {
            if (plugin_index != 0)
                field_error("send_param on a single-plugin device", "plugin_index", 0, 0);
            p = plugin_handle_->p;
        }
        const int n = mh_get_num_params(p);
        if (param_index < 0 || param_index >= n)
            field_error("send_param", "param_index", 0, n - 1);
    }

    void send_param(int param_index, float value, int plugin_index) {
        check_param_target(plugin_index, param_index, value);
        if (!mh_audio_send_param(device_, plugin_index, param_index, value)) {
            throw std::runtime_error("Failed to send parameter (queue may be full)");
        }
    }

    // Same, from a control-surface thread. Its own ring, so a surface and
    // application code are never two producers on one.
    void send_param_control(int param_index, float value, int plugin_index) {
        check_param_target(plugin_index, param_index, value);
        if (!mh_audio_send_param_control(device_, plugin_index, param_index, value)) {
            throw std::runtime_error("Failed to send parameter (queue may be full)");
        }
    }

    // Audio input via lock-free ring buffer (no GIL on audio thread)
    void enable_input(int capacity_frames = 0) {
        if (capacity_frames <= 0) {
            // Default: ~0.5s at device sample rate
            double sr = mh_audio_get_sample_rate(device_);
            capacity_frames = static_cast<int>(sr > 0 ? sr * 0.5 : 24000);
        }
        if (!mh_audio_enable_input(device_, capacity_frames)) {
            throw std::runtime_error("Failed to enable audio input ring buffer");
        }
    }

    void disable_input() {
        mh_audio_disable_input(device_);
    }

    int write_input(AudioArray data) {
        int channels = checked_dim(data.shape(0));
        int frames = checked_dim(data.shape(1));
        int dev_channels = mh_audio_get_channels(device_);

        // Interleave: numpy is [channels, frames] row-major, ring buffer wants interleaved
        std::vector<float> interleaved(frames * dev_channels, 0.0f);
        const float* src = data.data();
        int copy_ch = std::min(channels, dev_channels);
        for (int f = 0; f < frames; f++) {
            for (int c = 0; c < copy_ch; c++) {
                interleaved[f * dev_channels + c] = src[c * frames + f];
            }
        }

        return mh_audio_write_input(device_, interleaved.data(), frames);
    }

    // Called from the constructor bindings, which have the Python argument in
    // hand; the C++ constructors take a reference and cannot find it.
    void set_owner(nb::object owner) { owner_ = std::move(owner); }

    static int tp_traverse(PyObject* self, visitproc visit, void* arg) {
        if (nb::inst_ready(self)) {
            AudioDevice* d = nb::inst_ptr<AudioDevice>(self);
            Py_VISIT(d->owner_.ptr());
        }
        Py_VISIT(Py_TYPE(self));
        return 0;
    }

    static int tp_clear(PyObject* self) {
        if (nb::inst_ready(self)) {
            AudioDevice* d = nb::inst_ptr<AudioDevice>(self);
            // Close the device before dropping the reference: the audio
            // thread reaches the plugin through a raw pointer, so it must be
            // stopped while the plugin is still guaranteed to be alive. Using
            // the C entry point directly rather than stop(), which raises on
            // failure -- an exception must not escape a GC pass.
            if (d->device_) {
                mh_audio_close(d->device_);
                d->device_ = nullptr;
            }
            d->owner_.reset();
        }
        return 0;
    }

    int input_available() const {
        return mh_audio_input_available(device_);
    }

    // Context manager support
    AudioDevice& enter() {
        start();
        return *this;
    }

    void exit(nb::object, nb::object, nb::object) {
        stop();
    }

private:
    // The Python object owning the plugin or chain this device processes.
    //
    // This used to be an nb::keep_alive<1, 2>, which pins the same lifetime
    // but records it in nanobind's internal keep_alive table -- a side map the
    // Python collector cannot walk. A plugin holding a module-scope callback
    // reaches its module dict, which holds this device, which held the plugin:
    // a cycle with one edge invisible to the collector, so nothing in it was
    // ever freed. Holding the reference here instead makes that edge visible
    // to tp_traverse below, and keeps the lifetime guarantee identical.
    nb::object owner_;

    // What the audio thread processes through. Declared before device_, so
    // destroyed after it: the destructor closes the device first.
    PluginRef plugin_handle_;
    ChainRef chain_handle_;
    MH_AudioDevice* device_ = nullptr;

    // Last member: constructed after everything its closer touches, and
    // destroyed (unregistered) before them. See LiveEntry.
    // The handles go too: a device kept alive past atexit would otherwise
    // destroy its plugin during finalization, which hangs on Linux.
    LiveEntry live_{ [this] {
        if (device_) { mh_audio_close(device_); device_ = nullptr; }
        plugin_handle_.reset();
        chain_handle_.reset();
    } };
};


// Module-level probe function
nb::dict probe_plugin(const std::string& path) {
    check_path(path);
    MH_PluginDesc desc;
    char err[1024] = {0};

    int ok;
    {
        // A probe instantiates the plugin: seconds, for some.
        nb::gil_scoped_release nogil;
        ok = mh_probe(path.c_str(), &desc, err, sizeof(err));
    }
    if (!ok) {
        throw std::runtime_error(std::string("Failed to probe plugin: ") + err);
    }

    return plugin_desc_to_dict(desc);
}

// Callback context for scan_directory
struct ScanContext {
    std::vector<nb::dict>* results;
};

static void scan_callback(const MH_PluginDesc* desc, void* user_data) {
    auto* ctx = static_cast<ScanContext*>(user_data);
    ctx->results->push_back(plugin_desc_to_dict(*desc));
}

// Module-level scan_directory function
nb::list scan_directory(const std::string& directory_path) {
    check_path(directory_path);
    std::vector<nb::dict> results;
    ScanContext ctx{&results};

    int count = mh_scan_directory(directory_path.c_str(), scan_callback, &ctx);

    if (count < 0) {
        throw std::runtime_error("Failed to scan directory: " + directory_path);
    }

    nb::list result_list;
    for (const auto& d : results) {
        result_list.append(d);
    }
    return result_list;
}

// MIDI port enumeration callback context
struct MidiPortContext {
    std::vector<nb::dict>* results;
};

static void midi_port_callback(const MH_MidiPortInfo* port, void* user_data) {
    auto* ctx = static_cast<MidiPortContext*>(user_data);
    nb::dict d;
    d["name"] = std::string(port->name);
    d["index"] = port->index;
    ctx->results->push_back(d);
}

// Module-level MIDI port enumeration
nb::list midi_get_input_ports() {
    std::vector<nb::dict> results;
    MidiPortContext ctx{&results};

    mh_midi_enumerate_inputs(midi_port_callback, &ctx);

    nb::list result_list;
    for (const auto& d : results) {
        result_list.append(d);
    }
    return result_list;
}

nb::list midi_get_output_ports() {
    std::vector<nb::dict> results;
    MidiPortContext ctx{&results};

    mh_midi_enumerate_outputs(midi_port_callback, &ctx);

    nb::list result_list;
    for (const auto& d : results) {
        result_list.append(d);
    }
    return result_list;
}

// Audio device enumeration
static nb::list audio_enumerate(bool capture) {
    // First pass: count
    int total = capture
        ? mh_audio_enumerate_capture_devices(nullptr, 0)
        : mh_audio_enumerate_playback_devices(nullptr, 0);

    nb::list result_list;
    if (total <= 0) {
        return result_list;
    }

    std::vector<MH_AudioDeviceInfo> infos(total);
    int n = capture
        ? mh_audio_enumerate_capture_devices(infos.data(), total)
        : mh_audio_enumerate_playback_devices(infos.data(), total);
    if (n < 0) n = 0;

    for (int i = 0; i < n; i++) {
        nb::dict d;
        d["name"] = std::string(infos[i].name);
        d["index"] = i;
        d["is_default"] = infos[i].is_default != 0;
        result_list.append(d);
    }
    return result_list;
}

nb::list audio_get_playback_devices() { return audio_enumerate(false); }
nb::list audio_get_capture_devices() { return audio_enumerate(true); }

// MIDI file wrapper class
class MidiFile {
public:
    MidiFile() = default;

    // Load from file
    // Parsed into a temporary so a failed load leaves this file untouched;
    // it used to keep half of the rejected file.
    bool load(const std::string& path) {
        check_path(path);
        // midifile turns an SMPTE division into ticks per second and drops
        // the flag, so the renderer applied tempo to it (a 1 s note played at
        // 0.5 s). A division of 0 divided by zero later. Both are refused.
        {
            std::ifstream in(path, std::ios::binary);
            unsigned char hdr[14] = {};
            if (!in.read(reinterpret_cast<char*>(hdr), sizeof hdr)) return false;
            const int division = (hdr[12] << 8) | hdr[13];
            if (division == 0 || (division & 0x8000)) return false;
        }
        smf::MidiFile parsed;
        if (!parsed.read(path)) {
            return false;
        }
        parsed.doTimeAnalysis();
        parsed.linkNotePairs();
        file_ = std::move(parsed);
        return true;
    }

    // Save to file
    bool save(const std::string& path) {
        check_path(path);
        // An event added before a later one was written as a negative delta,
        // corrupting the file. Numbering first keeps same-tick events in the
        // caller's order; midifile's sort alone moves note-ons last.
        if (file_.isAbsoluteTicks()) {
            file_.markSequence();
            file_.sortTracks();
        }
        return file_.write(path);
    }

    // Get number of tracks
    int num_tracks() const {
        return file_.getTrackCount();
    }

    // Get ticks per quarter note
    int ticks_per_quarter() const {
        return file_.getTicksPerQuarterNote();
    }

    // Set ticks per quarter note
    void set_ticks_per_quarter(int tpq) {
        // 0 divided by zero in rendering; the high bit means SMPTE.
        if (tpq < 1 || tpq > 0x7FFF)
            throw nb::value_error("ticks_per_quarter must be in [1, 32767]");
        file_.setTicksPerQuarterNote(tpq);
    }

    // Get total duration in seconds
    double duration_seconds() {
        file_.doTimeAnalysis();
        return file_.getFileDurationInSeconds();
    }

    // Add a track
    int add_track() {
        return file_.addTrack();
    }

    // midifile indexes its track list unchecked, so a bad index writes
    // out of bounds.
    void check_track(int track) const {
        if (track < 0 || track >= file_.getTrackCount())
            throw nb::index_error(("track " + std::to_string(track)
                                   + " out of range [0, "
                                   + std::to_string(file_.getTrackCount())
                                   + ")").c_str());
    }

    // Add a tempo event (BPM)
    // midifile masks out-of-range values silently: channel 20 became 4,
    // pitch 300 became 44, bpm 0 became 3.58.
    static void check_range(int v, int lo, int hi, const char* name) {
        if (v < lo || v > hi)
            throw nb::value_error((std::string(name) + " must be in [" + std::to_string(lo)
                                   + ", " + std::to_string(hi) + "], got "
                                   + std::to_string(v)).c_str());
    }

    void check_event(int track, int tick, int channel) const {
        check_track(track);
        check_range(tick, 0, INT_MAX, "tick");
        check_range(channel, 0, 15, "channel");
    }

    void add_tempo(int track, int tick, double bpm) {
        check_track(track);
        check_range(tick, 0, INT_MAX, "tick");
        if (!(std::isfinite(bpm) && bpm > 0.0))
            throw nb::value_error("bpm must be a finite number greater than 0");
        file_.addTempo(track, tick, bpm);
    }

    // Add a note on event
    void add_note_on(int track, int tick, int channel, int pitch, int velocity) {
        check_event(track, tick, channel);
        check_range(pitch, 0, 127, "pitch");
        check_range(velocity, 0, 127, "velocity");
        file_.addNoteOn(track, tick, channel, pitch, velocity);
    }

    // Add a note off event
    void add_note_off(int track, int tick, int channel, int pitch, int velocity = 0) {
        check_event(track, tick, channel);
        check_range(pitch, 0, 127, "pitch");
        check_range(velocity, 0, 127, "velocity");
        file_.addNoteOff(track, tick, channel, pitch, velocity);
    }

    // Add a control change event
    void add_control_change(int track, int tick, int channel, int controller, int value) {
        check_event(track, tick, channel);
        check_range(controller, 0, 127, "controller");
        check_range(value, 0, 127, "value");
        file_.addController(track, tick, channel, controller, value);
    }

    // Add a program change event
    void add_program_change(int track, int tick, int channel, int program) {
        check_event(track, tick, channel);
        check_range(program, 0, 127, "program");
        file_.addPatchChange(track, tick, channel, program);
    }

    // Add a pitch bend event
    void add_pitch_bend(int track, int tick, int channel, int value) {
        check_event(track, tick, channel);
        check_range(value, 0, 16383, "value");
        // midifile takes -1..1; the int was passed straight in, so 0 (full
        // down) was written as centre and 8192 (centre) as full up.
        file_.addPitchBend(track, tick, channel, (value - 8192) / 8192.0);
    }

    // Add a complete SysEx message, 0xF0 through 0xF7.
    void add_sysex(int track, int tick, nb::bytes data) {
        check_track(track);
        check_range(tick, 0, INT_MAX, "tick");
        const auto* d = reinterpret_cast<const unsigned char*>(data.c_str());
        const size_t n = data.size();
        if (n < 2 || d[0] != 0xF0 || d[n - 1] != 0xF7)
            throw nb::value_error("SysEx data must start with 0xF0 and end with 0xF7");
        for (size_t i = 1; i + 1 < n; ++i)
            if (d[i] >= 0x80)
                throw nb::value_error("SysEx data bytes must be below 0x80");
        // midifile writes the length itself; makeSysExMessage would add a
        // second one.
        std::vector<unsigned char> bytes(d, d + n);
        file_.addEvent(track, tick, bytes);
    }

    // Get all events from a track as a list of dicts
    nb::list get_events(int track) const {
        nb::list events;

        if (track < 0 || track >= file_.getTrackCount()) {
            return events;
        }

        const auto& track_events = file_[track];
        for (int i = 0; i < track_events.getEventCount(); i++) {
            const auto& event = track_events[i];

            nb::dict d;
            d["tick"] = event.tick;
            d["seconds"] = event.seconds;

            if (event.isNoteOn()) {
                d["type"] = "note_on";
                d["channel"] = event.getChannel();
                d["pitch"] = event.getKeyNumber();
                d["velocity"] = event.getVelocity();
            } else if (event.isNoteOff()) {
                d["type"] = "note_off";
                d["channel"] = event.getChannel();
                d["pitch"] = event.getKeyNumber();
                d["velocity"] = event.getVelocity();
            } else if (event.isController()) {
                d["type"] = "control_change";
                d["channel"] = event.getChannel();
                d["controller"] = event.getP1();
                d["value"] = event.getP2();
            } else if (event.isTimbre()) {
                d["type"] = "program_change";
                d["channel"] = event.getChannel();
                d["program"] = event.getP1();
            } else if (event.isPitchbend()) {
                d["type"] = "pitch_bend";
                d["channel"] = event.getChannel();
                d["value"] = event.getP1() | (event.getP2() << 7);
            } else if (event.isTempo()) {
                d["type"] = "tempo";
                d["bpm"] = event.getTempoBPM();
            } else if (event.size() >= 2 && event[0] == 0xF0) {
                d["type"] = "sysex";
                std::string raw(event.begin(), event.end());
                d["data"] = nb::bytes(raw.data(), raw.size());
            } else if (event.isMeta()) {
                d["type"] = "meta";
                d["meta_type"] = static_cast<int>(event[1]);
            } else {
                d["type"] = "other";
                d["status"] = static_cast<int>(event[0]);
            }

            events.append(d);
        }

        return events;
    }

    // Convert to absolute ticks
    void make_absolute_ticks() {
        file_.makeAbsoluteTicks();
    }

    // Convert to delta ticks
    void make_delta_ticks() {
        file_.makeDeltaTicks();
    }

    // Join all tracks into track 0 (Type 0 format)
    void join_tracks() {
        file_.joinTracks();
    }

    // Split tracks (Type 1 format)
    void split_tracks() {
        file_.splitTracks();
    }

private:
    smf::MidiFile file_;
};


// Python wrapper class for MH_MidiIn (standalone MIDI input without a plugin)
class MidiIn {
public:
    // Private constructor - use static factory methods
    MidiIn() : handle_(nullptr) {}

    ~MidiIn() {
        close();
    }

    // Neither copyable nor movable: the C layer stores this object's address
    // as the callback user_data, so the instance must never change address
    // after mh_midi_in_open. The factories below heap-allocate and hand
    // ownership to Python (nb::rv_policy::take_ownership) precisely so the
    // registered address stays valid for the object's whole lifetime.
    MidiIn(const MidiIn&) = delete;
    MidiIn& operator=(const MidiIn&) = delete;
    MidiIn(MidiIn&&) = delete;
    MidiIn& operator=(MidiIn&&) = delete;

    static MidiIn* open(int port_index, nb::callable callback) {
        auto m = std::make_unique<MidiIn>();
        m->callback_ = std::move(callback);

        char err[1024] = {0};
        // Register with the final heap address -- see the note above.
        m->handle_ = mh_midi_in_open(port_index, &MidiIn::midi_callback, m.get(),
                                     err, sizeof(err));
        if (!m->handle_) {
            throw std::runtime_error(std::string("Failed to open MIDI input: ") + err);
        }
        return m.release();
    }

    static MidiIn* open_virtual(const std::string& name, nb::callable callback) {
        auto m = std::make_unique<MidiIn>();
        m->callback_ = std::move(callback);

        char err[1024] = {0};
        m->handle_ = mh_midi_in_open_virtual(name.c_str(), &MidiIn::midi_callback, m.get(),
                                             err, sizeof(err));
        if (!m->handle_) {
            throw std::runtime_error(std::string("Failed to open virtual MIDI input: ") + err);
        }
        return m.release();
    }

    void close() {
        if (handle_) {
            MH_MidiIn* handle = handle_;
            handle_ = nullptr;
            // Release the GIL for the same reason OscServer::close does: this
            // stops the libremidi input thread, which may be inside
            // midi_callback waiting for the GIL this thread holds.
            nb::gil_scoped_release nogil;
            mh_midi_in_close(handle);
        }
    }

    MidiIn& enter() {
        return *this;
    }

    void exit(nb::object, nb::object, nb::object) {
        close();
    }

    // Cyclic garbage collection -- see Plugin::tp_traverse for why a type
    // holding a Python callable in a C++ member needs these. MidiIn is the
    // other such type: `MidiIn.open(0, mapper)` holds the mapper, and a
    // mapper defined at module scope reaches the module dict that holds the
    // MidiIn.
    static int tp_traverse(PyObject* self, visitproc visit, void* arg) {
        if (nb::inst_ready(self)) {
            MidiIn* m = nb::inst_ptr<MidiIn>(self);
            Py_VISIT(m->callback_.ptr());
        }
        Py_VISIT(Py_TYPE(self));
        return 0;
    }

    static int tp_clear(PyObject* self) {
        if (nb::inst_ready(self)) {
            MidiIn* m = nb::inst_ptr<MidiIn>(self);
            // Close the port first: unlike Plugin's deferred queue, this
            // callback is invoked directly from the MIDI thread, so the
            // reference must not be dropped while a port can still fire.
            m->close();
            m->callback_ = nb::callable();
        }
        return 0;
    }

private:
    MH_MidiIn* handle_;
    nb::callable callback_;

    // NOTE: Called from the MIDI I/O thread. Acquires the GIL; callback must
    // return quickly to avoid missed MIDI events.
    static void midi_callback(const unsigned char* data, size_t len, void* user_data) {
        nb::gil_scoped_acquire gil;
        auto* self = static_cast<MidiIn*>(user_data);
        if (self->callback_.is_valid() && !self->callback_.is_none()) {
            // An exception escaping into the libremidi thread terminates the
            // process; report it as unraisable, like a failing __del__.
            try {
                self->callback_(nb::bytes(reinterpret_cast<const char*>(data), len));
            } catch (nb::python_error& e) {
                e.discard_as_unraisable("MidiIn callback");
            }
        }
    }
};


// OSC input. Shaped like MidiIn deliberately: same factory-plus-handle
// pattern, same context-manager surface, same non-movable rule.
class OscServer {
public:
    OscServer() : handle_(nullptr) {}

    ~OscServer() { close(); }

    // Neither copyable nor movable: the C layer stores this object's address
    // as the callback user_data, exactly as for MidiIn.
    OscServer(const OscServer&) = delete;
    OscServer& operator=(const OscServer&) = delete;
    OscServer(OscServer&&) = delete;
    OscServer& operator=(OscServer&&) = delete;

    static OscServer* open(int port, nb::callable callback) {
        auto s = std::make_unique<OscServer>();
        s->callback_ = std::move(callback);

        char err[1024] = {0};
        s->handle_ = mh_osc_server_open(port, &OscServer::osc_callback, s.get(),
                                        err, sizeof(err));
        if (!s->handle_) {
            throw std::runtime_error(std::string("Failed to open OSC server: ") + err);
        }
        return s.release();
    }

    void close() {
        if (handle_) {
            MH_OscServer* handle = handle_;
            handle_ = nullptr;
            // The GIL MUST be released here. mh_osc_server_close joins the
            // socket thread, and that thread is very likely inside
            // osc_callback waiting for the GIL we hold -- close would then
            // wait for a thread that is waiting for us. It deadlocks in
            // practice, not just in theory: any burst of queued messages at
            // close time is enough.
            //
            // handle_ is cleared first so a concurrent close cannot enter
            // the same join twice.
            nb::gil_scoped_release nogil;
            mh_osc_server_close(handle);
        }
    }

    int port() const { return handle_ ? mh_osc_server_get_port(handle_) : -1; }
    int format_errors() const { return handle_ ? mh_osc_server_get_format_errors(handle_) : 0; }

    OscServer& enter() { return *this; }
    void exit(nb::object, nb::object, nb::object) { close(); }

    static int tp_traverse(PyObject* self, visitproc visit, void* arg) {
        if (nb::inst_ready(self)) {
            OscServer* s = nb::inst_ptr<OscServer>(self);
            Py_VISIT(s->callback_.ptr());
        }
        Py_VISIT(Py_TYPE(self));
        return 0;
    }

    static int tp_clear(PyObject* self) {
        if (nb::inst_ready(self)) {
            OscServer* s = nb::inst_ptr<OscServer>(self);
            // Close before dropping the callable: it is invoked directly from
            // the socket thread, so the reference must outlive the port.
            s->close();
            s->callback_ = nb::callable();
        }
        return 0;
    }

private:
    MH_OscServer* handle_;
    nb::callable callback_;

    // NOTE: Called from the OSC socket thread. Acquires the GIL; the callback
    // must return quickly, because that thread is the only reader and a slow
    // handler costs incoming messages.
    static void osc_callback(const char* address, const float* args, int num_args,
                             void* user_data) {
        nb::gil_scoped_acquire gil;
        auto* self = static_cast<OscServer*>(user_data);
        if (self->callback_.is_valid() && !self->callback_.is_none()) {
            nb::list py_args;
            for (int i = 0; i < num_args; ++i)
                py_args.append(args[i]);
            // Uncaught, the exception silently ended the socket thread and
            // every later message was dropped.
            try {
                self->callback_(nb::str(address), py_args);
            } catch (nb::python_error& e) {
                e.discard_as_unraisable("OscServer callback");
            }
        }
    }
};

// OSC output.
class OscClient {
public:
    OscClient(const std::string& host, int port) {
        char err[1024] = {0};
        handle_ = mh_osc_client_open(host.c_str(), port, err, sizeof(err));
        if (!handle_) {
            throw std::runtime_error(std::string("Failed to open OSC client: ") + err);
        }
    }

    ~OscClient() { close(); }

    OscClient(const OscClient&) = delete;
    OscClient& operator=(const OscClient&) = delete;

    void close() {
        if (handle_) {
            mh_osc_client_close(handle_);
            handle_ = nullptr;
        }
    }

    void send(const std::string& address, nb::object value) {
        if (!handle_) throw std::runtime_error("OSC client is closed");

        int ok;
        if (value.is_none()) {
            ok = mh_osc_send_bang(handle_, address.c_str());
        } else if (nb::isinstance<nb::str>(value)) {
            ok = mh_osc_send_string(handle_, address.c_str(),
                                    nb::cast<std::string>(value).c_str());
        } else if (nb::isinstance<nb::bool_>(value) || nb::isinstance<nb::int_>(value)) {
            // bool before int: in Python bool IS an int, and a caller writing
            // True means the integer 1, not a type error.
            ok = mh_osc_send_int(handle_, address.c_str(), nb::cast<int>(value));
        } else if (nb::isinstance<nb::float_>(value)) {
            ok = mh_osc_send_float(handle_, address.c_str(), nb::cast<float>(value));
        } else if (nb::isinstance<nb::list>(value) || nb::isinstance<nb::tuple>(value)) {
            std::vector<float> values;
            for (nb::handle item : value)
                values.push_back(nb::cast<float>(item));
            ok = mh_osc_send_floats(handle_, address.c_str(),
                                    values.empty() ? nullptr : values.data(),
                                    static_cast<int>(values.size()));
        } else {
            throw nb::type_error(
                "OSC value must be float, int, bool, str, a sequence of floats, "
                "or None for a message with no arguments");
        }

        if (!ok) {
            throw std::runtime_error(
                "Failed to send OSC message to '" + address +
                "' (is the address a valid OSC pattern?)");
        }
    }

    OscClient& enter() { return *this; }
    void exit(nb::object, nb::object, nb::object) { close(); }

private:
    MH_OscClient* handle_ = nullptr;
};


// Note: Async plugin loading in Python is best done using Python's threading module:
//
//   import threading
//   import minihost
//
//   def load_plugin_async(path, callback):
//       def loader():
//           try:
//               plugin = minihost.Plugin(path, sample_rate=48000)
//               callback(plugin, None)
//           except Exception as e:
//               callback(None, str(e))
//       thread = threading.Thread(target=loader, daemon=True)
//       thread.start()
//       return thread
//
// The C API provides mh_open_async() for C/C++ applications needing async loading.

NB_MODULE(_core, m) {
    m.doc() = "minihost - Python bindings for audio plugin hosting";

    // Cleanly stop the native plugin thread at interpreter exit. Registered
    // with atexit in __init__.py; without it, a MessageManager left alive on
    // the background thread deadlocks process exit on Linux.
    m.def("_message_thread_poll", &mh_message_thread_poll,
          "Deliver JUCE messages a plugin has queued and return how many. "
          "Automatic on Linux/Windows every 10 ms; this call flushes it now. "
          "On macOS this is the only delivery path and must come from the "
          "main thread.");

    m.def("_message_thread_shutdown", []() {
              // Close what is still open first. The plugin thread and the
              // JUCE MessageManager go with this call; anything destroyed
              // after them is destroyed without either, which hangs on Linux.
              live_close_all();
              mh_message_thread_shutdown();
          },
          "Close every open native handle, then stop the dedicated native "
          "plugin thread (registered with atexit).");

    // ABI version of the linked C library. Header constants
    // MH_API_VERSION_{MAJOR,MINOR,PATCH} are exposed so a wheel built against
    // one header version can detect a mismatch with a separately-installed
    // libminihost. Layout: MAJOR*10000 + MINOR*100 + PATCH.
    m.attr("MH_API_VERSION_MAJOR") = MH_API_VERSION_MAJOR;
    m.attr("MH_API_VERSION_MINOR") = MH_API_VERSION_MINOR;
    m.attr("MH_API_VERSION_PATCH") = MH_API_VERSION_PATCH;
    m.attr("MH_API_VERSION_NUMBER") = MH_API_VERSION_NUMBER;
    m.attr("MH_API_VERSION_STRING") = MH_API_VERSION_STRING;
    m.def("api_version", &mh_api_version,
          "Return the ABI version the linked C library was compiled against, "
          "as MAJOR*10000 + MINOR*100 + PATCH.");
    m.def("api_version_string", &mh_api_version_string,
          "Return the linked C library's ABI version as 'MAJOR.MINOR.PATCH'.");

    // Module-level functions
    m.def("probe", &probe_plugin,
          nb::arg("path"),
          "Get plugin metadata without full instantiation");

    m.def("scan_directory", &scan_directory,
          nb::arg("directory_path"),
          "Scan a directory for plugins (VST3, AudioUnit, LV2, CLAP). Returns list of plugin metadata dicts.");

    // Session: shared format-manager state across loads/probes/scans.
    // Snapshot interpolation, exposed so minihost.morph.lerp can delegate
    // rather than reimplement the same arithmetic in Python. One
    // implementation of the maths (mh_morph_lerp / _per_param) keeps the
    // clamping and extrapolation behaviour from drifting between the two
    // languages.
    m.def("morph_lerp",
          [](const std::vector<float>& a, const std::vector<float>& b, float t) {
              if (a.size() != b.size())
                  throw nb::value_error("snapshots differ in length");
              std::vector<float> out(a.size());
              if (!a.empty() && !mh_morph_lerp(a.data(), b.data(), out.data(),
                                               (int) a.size(), t))
                  throw nb::value_error(
                      "mh_morph_lerp failed (non-finite snapshot value or t)");
              return out;
          },
          nb::arg("a"), nb::arg("b"), nb::arg("t"),
          "Interpolate two snapshots at one blend amount, clamped to "
          "[0, 1]. Backs minihost.morph.lerp for scalar t.");

    m.def("morph_lerp_per_param",
          [](const std::vector<float>& a, const std::vector<float>& b,
             const std::vector<float>& t) {
              if (a.size() != b.size())
                  throw nb::value_error("snapshots differ in length");
              if (t.size() != a.size())
                  throw nb::value_error(
                      "per-parameter t length does not match the snapshots");
              std::vector<float> out(a.size());
              if (!a.empty() && !mh_morph_lerp_per_param(a.data(), b.data(),
                                                         out.data(),
                                                         (int) a.size(), t.data()))
                  throw nb::value_error(
                      "mh_morph_lerp_per_param failed (non-finite snapshot value or t)");
              return out;
          },
          nb::arg("a"), nb::arg("b"), nb::arg("t"),
          "Interpolate two snapshots with one blend amount per parameter, "
          "clamped to [0, 1]. Backs minihost.morph.lerp for sequence t.");

    nb::class_<Session>(m, "Session")
        .def(nb::init<>(),
             "Create a session that holds one shared JUCE "
             "AudioPluginFormatManager. Subsequent open() / probe() / "
             "scan_directory() calls on the session reuse that "
             "manager, avoiding the per-call format registration cost. "
             "Most useful for multi-plugin and directory-scanning "
             "workflows.")
        .def("open",
             [](Session& self, const std::string& path,
                double sample_rate, int max_block_size,
                int in_channels, int out_channels,
                int sidechain_channels) {
                 auto busy = self.hold();
                 return new Plugin(self.raw(), path, sample_rate,
                                    max_block_size, in_channels,
                                    out_channels, sidechain_channels);
             },
             nb::arg("path"),
             nb::arg("sample_rate") = 48000.0,
             nb::arg("max_block_size") = 512,
             nb::arg("in_channels") = 2,
             nb::arg("out_channels") = 2,
             nb::arg("sidechain_channels") = 0,
             nb::rv_policy::take_ownership,
             // Release the GIL across the blocking native load (marshaled to
             // and waited on across the dedicated plugin thread), matching the
             // direct Plugin(...) constructor. Without this, loading a plugin
             // on the session path holds the GIL for the whole multi-second
             // instantiation and serializes the concurrent multi-plugin /
             // scan workflow the Session is meant for.
             nb::call_guard<nb::gil_scoped_release>(),
             "Load a plugin using the session's shared format manager. "
             "Returns a Plugin. The returned Plugin does not depend on "
             "the session post-construction; it is safe to close the "
             "session while the Plugin remains in use.")
        .def("open_desc",
             [](Session& self, const std::string& pd_xml,
                double sample_rate, int max_block_size,
                int in_channels, int out_channels) {
                 auto busy = self.hold();
                 return new Plugin(Plugin::SessionDescriptorTag{}, self.raw(),
                                   pd_xml, sample_rate, max_block_size,
                                   in_channels, out_channels);
             },
             nb::arg("pd_xml"),
             nb::arg("sample_rate") = 48000.0,
             nb::arg("max_block_size") = 512,
             nb::arg("in_channels") = 2,
             nb::arg("out_channels") = 2,
             nb::rv_policy::take_ownership,
             nb::call_guard<nb::gil_scoped_release>(),
             "Load a plugin from a serialized PluginDescription (see "
             "Plugin.from_descriptor) using the session's shared format "
             "manager. This is the AudioUnit path -- AUs are identified by "
             "an id rather than a file path -- done without paying the "
             "format-registration cost per plugin.")
        .def("probe",
             [](Session& self, const std::string& path) {
                 check_path(path);
                 MH_PluginDesc desc;
                 char err[1024] = {0};
                 if (!mh_session_probe(self.raw(), path.c_str(), &desc,
                                        err, sizeof(err))) {
                     throw std::runtime_error(
                         std::string("Session.probe failed: ") + err);
                 }
                 return plugin_desc_to_dict(desc);
             },
             nb::arg("path"),
             "Probe a plugin using the session's shared format manager. "
             "Returns the same dict shape as the module-level probe().")
        .def("scan_directory",
             [](Session& self, const std::string& directory_path) {
                 check_path(directory_path);
                 std::vector<nb::dict> results;
                 ScanContext ctx{&results};
                 int n = mh_session_scan_directory(
                     self.raw(), directory_path.c_str(),
                     scan_callback, &ctx);
                 if (n < 0) {
                     throw std::runtime_error(
                         "Session.scan_directory failed: " + directory_path);
                 }
                 nb::list out;
                 for (const auto& d : results) out.append(d);
                 return out;
             },
             nb::arg("directory_path"),
             "Scan a directory for plugins using the session's shared "
             "format manager. Returns the same list-of-dicts shape as "
             "the module-level scan_directory().")
        .def("close", &Session::close,
             "Release the session's format manager. Idempotent. Plugins "
             "previously created via Session.open remain valid (the "
             "AudioPluginInstance is self-contained post-creation).")
        .def("__enter__", &Session::enter, nb::rv_policy::reference)
        .def("__exit__", [](Session& self, const nb::args&) {
            self.close();
        });

    // MIDI port enumeration
    m.def("midi_get_input_ports", &midi_get_input_ports,
          "Get list of available MIDI input ports. Returns list of dicts with 'name' and 'index'.");
    m.def("midi_get_output_ports", &midi_get_output_ports,
          "Get list of available MIDI output ports. Returns list of dicts with 'name' and 'index'.");

    // Audio device enumeration
    m.def("audio_get_playback_devices", &audio_get_playback_devices,
          "Get list of available audio playback (output) devices. "
          "Returns list of dicts with 'name', 'index', and 'is_default'.");
    m.def("audio_get_capture_devices", &audio_get_capture_devices,
          "Get list of available audio capture (input) devices. "
          "Returns list of dicts with 'name', 'index', and 'is_default'.");

    // ----------------------------------------------------------------------
    // JUCE state blob <-> raw VST3 chunks.
    //
    // juce::VST3PluginInstance::getStateInformation does NOT hand back the
    // plugin's raw VST3 component state. It builds a <VST3PluginState> XML
    // document whose <IComponent> / <IEditController> elements hold the raw
    // IComponent::getState() / IEditController::getState() bytes, then wraps
    // that in AudioProcessor::copyXmlToBinary's container:
    //
    //     'VC2!' | uint32 LE xml-length | single-line XML | '\0'
    //
    // The .vstpreset format wants those raw chunks directly (as 'Comp' and
    // 'Cont'), so writing a JUCE blob into a preset file produces something no
    // other VST3 host can read, and feeding a real preset's chunk to
    // set_state() silently does nothing (getXmlFromBinary fails and JUCE just
    // returns). These two helpers convert between the representations.
    //
    // The base64 here is JUCE's own variant -- a "<size>." prefix followed by
    // LSB-first 6-bit groups over a custom alphabet -- so the conversion is
    // done with juce::MemoryBlock's codec rather than reimplemented, keeping it
    // exactly in step with whatever JUCE does.
    // ----------------------------------------------------------------------
    m.def("vst3_state_split",
          [](nb::bytes state) -> nb::tuple {
              const auto* data = reinterpret_cast<const uint8_t*>(state.c_str());
              const size_t size = state.size();
              if (size <= 9 || juce::ByteOrder::littleEndianInt(data) != 0x21324356u) {
                  throw std::runtime_error(
                      "not a JUCE plugin-state blob (missing 'VC2!' header); "
                      "this is only meaningful for VST3 plugins hosted by JUCE");
              }
              const auto xml_len =
                  (int) juce::ByteOrder::littleEndianInt(data + 4);
              if (xml_len <= 0) {
                  throw std::runtime_error("JUCE state blob has an empty XML payload");
              }
              auto xml = juce::parseXML(juce::String::fromUTF8(
                  reinterpret_cast<const char*>(data) + 8,
                  juce::jmin((int) size - 8, xml_len)));
              if (xml == nullptr) {
                  throw std::runtime_error("JUCE state blob contains malformed XML");
              }
              // Require the exact root JUCE's VST3 host writes. A JUCE-built
              // *plugin* returns its own copyXmlToBinary blob from
              // IComponent::getState, so a leading 'VC2!' alone does not tell
              // the two layers apart -- the root tag does, which is what lets
              // callers use this to detect a nested/legacy blob.
              if (!xml->hasTagName("VST3PluginState")) {
                  throw std::runtime_error(
                      std::string("not a JUCE VST3 host state blob (root element is '")
                      + xml->getTagName().toRawUTF8() + "', expected 'VST3PluginState')");
              }
              auto chunk = [&](const char* tag) -> nb::object {
                  if (auto* child = xml->getChildByName(tag)) {
                      juce::MemoryBlock mb;
                      if (mb.fromBase64Encoding(child->getAllSubText())) {
                          return nb::cast<nb::object>(nb::bytes(
                              static_cast<const char*>(mb.getData()), mb.getSize()));
                      }
                  }
                  return nb::none();
              };
              return nb::make_tuple(chunk("IComponent"), chunk("IEditController"));
          },
          nb::arg("state"),
          "Split a JUCE VST3 plugin-state blob (as returned by "
          "Plugin.get_state()) into its raw (component_state, controller_state) "
          "chunks -- the bytes a .vstpreset file's 'Comp' and 'Cont' chunks "
          "actually hold. Either element may be None if absent. Raises "
          "RuntimeError if the blob is not in JUCE's container format.");

    m.def("vst3_state_join",
          [](nb::bytes component, std::optional<nb::bytes> controller) {
              juce::XmlElement xml("VST3PluginState");
              xml.createNewChildElement("IComponent")
                 ->addTextElement(juce::MemoryBlock(component.c_str(),
                                                    component.size())
                                      .toBase64Encoding());
              if (controller.has_value() && controller->size() > 0) {
                  xml.createNewChildElement("IEditController")
                     ->addTextElement(juce::MemoryBlock(controller->c_str(),
                                                        controller->size())
                                          .toBase64Encoding());
              }
              const auto text = xml.toString(
                  juce::XmlElement::TextFormat().singleLine());
              const auto utf8 = text.toRawUTF8();
              const auto len = (uint32_t) std::strlen(utf8);

              std::vector<char> out;
              out.reserve(len + 9);
              const char magic[4] = { 'V', 'C', '2', '!' };
              out.insert(out.end(), magic, magic + 4);
              for (int i = 0; i < 4; ++i)
                  out.push_back((char) ((len >> (8 * i)) & 0xFF));
              out.insert(out.end(), utf8, utf8 + len);
              out.push_back('\0');
              return nb::bytes(out.data(), out.size());
          },
          nb::arg("component_state"), nb::arg("controller_state") = nb::none(),
          "Build a JUCE VST3 plugin-state blob from raw component (and "
          "optionally controller) chunks, i.e. the inverse of "
          "vst3_state_split. The result is what Plugin.set_state() expects.");

    // VST3 .vstpreset helpers
    m.def("vstpreset_read_class_id_from_bundle",
          [](const std::string& vst3_path) {
              check_path(vst3_path);
              char class_id[MH_VSTPRESET_CLASS_ID_LEN + 1] = {0};
              char err[512] = {0};
              if (!mh_vstpreset_read_class_id_from_bundle(
                      vst3_path.c_str(), class_id, err, sizeof(err))) {
                  throw std::runtime_error(std::string("vstpreset_read_class_id_from_bundle: ") + err);
              }
              return std::string(class_id);
          },
          nb::arg("vst3_path"),
          "Read the processor class ID (32-char uppercase hex FUID) from a "
          "VST3 bundle's Contents/Resources/moduleinfo.json. Raises RuntimeError "
          "if the file is missing (plugin predates VST3 SDK 3.7.5), malformed, "
          "or contains no Audio Module Class entry.");

    // Read a .vstpreset via the C parser; return (class_id, component_state, controller_state).
    // controller_state is None if not present in the file.
    m.def("vstpreset_read",
          [](const std::string& path) {
              check_path(path);
              MH_VstPreset preset{};
              char err[512] = {0};
              if (!mh_vstpreset_read(path.c_str(), &preset, err, sizeof(err))) {
                  throw std::runtime_error(std::string("vstpreset_read: ") + err);
              }
              std::string class_id(preset.class_id);
              nb::object comp = preset.component_state
                  ? nb::cast<nb::object>(nb::bytes(static_cast<const char*>(preset.component_state),
                                                    preset.component_size))
                  : nb::none();
              nb::object cont = preset.controller_state
                  ? nb::cast<nb::object>(nb::bytes(static_cast<const char*>(preset.controller_state),
                                                    preset.controller_size))
                  : nb::none();
              mh_vstpreset_free(&preset);
              return nb::make_tuple(class_id, comp, cont);
          },
          nb::arg("path"),
          "Read a .vstpreset file via the C parser. Returns "
          "(class_id, component_state, controller_state) where the latter two "
          "are bytes objects (or None if the chunk is absent).");

    // Write a .vstpreset via the C writer.
    m.def("vstpreset_write",
          [](const std::string& path, const std::string& class_id,
             nb::bytes component_state, std::optional<nb::bytes> controller_state) {
              check_path(path);
              char err[512] = {0};
              const void* cont_data = nullptr;
              int cont_size = 0;
              if (controller_state.has_value()) {
                  cont_data = controller_state->c_str();
                  cont_size = static_cast<int>(controller_state->size());
              }
              if (!mh_vstpreset_write(
                      path.c_str(), class_id.c_str(),
                      component_state.c_str(),
                      static_cast<int>(component_state.size()),
                      cont_data, cont_size,
                      err, sizeof(err))) {
                  throw std::runtime_error(std::string("vstpreset_write: ") + err);
              }
          },
          nb::arg("path"), nb::arg("class_id"), nb::arg("component_state"),
          nb::arg("controller_state") = nb::none(),
          "Write a .vstpreset file via the C writer. controller_state is "
          "optional; pass None to write only the 'Comp' chunk.");

    // Sequencer note generation, shared with the desktop app.
    m.def("sequencer_events",
          [](nb::list lanes, double sample_rate, double bpm, int64_t s0, int64_t s1) {
              std::vector<MH_SequencerParams> ps(nb::len(lanes));
              for (size_t i = 0; i < ps.size(); ++i)
              {
                  nb::dict d = nb::cast<nb::dict>(lanes[i]);
                  MH_SequencerParams& p = ps[i];
                  mh_sequencer_params_default(&p);
                  auto get = [&](const char* key, auto& field) {
                      if (!d.contains(key)) throw nb::key_error(key);
                      field = nb::cast<std::decay_t<decltype(field)>>(d[key]);
                  };
                  get("steps", p.steps);     get("rate", p.rate);
                  get("root", p.root);       get("scale", p.scale);
                  get("octaves", p.octaves); get("density", p.density);
                  get("gate", p.gate);       get("vel_min", p.vel_min);
                  get("vel_max", p.vel_max); get("mutate", p.mutate);
                  get("seed", p.seed);       get("channel", p.channel);
                  get("rhythm", p.rhythm);   get("hits", p.hits);
                  get("rotate", p.rotate);   get("pitch", p.pitch);
                  get("note", p.note);       get("cells", p.cells);
                  auto bytes = [&](const char* key, unsigned char* dst) {
                      std::vector<int> v;
                      get(key, v);
                      if (v.size() > 64) throw nb::value_error(key);
                      for (size_t k = 0; k < v.size(); ++k)
                          dst[k] = (unsigned char) std::clamp(v[k], 0, 127);
                  };
                  bytes("cell_velocity", p.cell_velocity);
                  bytes("cell_note", p.cell_note);
                  get("mute", p.mute);       get("solo", p.solo);
              }
              std::vector<MH_MidiEvent> buf(256);
              int n;
              while ((n = mh_sequencer_lanes_events(ps.data(), (int) ps.size(),
                                                    sample_rate, bpm, s0, s1, buf.data(),
                                                    (int) buf.size())) > (int) buf.size())
                  buf.resize((size_t) n);
              nb::list out;
              for (int k = 0; k < n; ++k)
                  out.append(nb::make_tuple(buf[k].sample_offset, buf[k].status,
                                            buf[k].data1, buf[k].data2));
              return out;
          },
          nb::arg("lanes"), nb::arg("sample_rate"), nb::arg("bpm"),
          nb::arg("s0"), nb::arg("s1"),
          "Merged note-ons and note-offs of sequencer lanes at absolute samples "
          "[s0, s1), as (offset from s0, status, data1, data2). Each lane is a "
          "dict of every MH_SequencerParams field, modes as enum values and "
          "cell arrays as lists.");

    // Change notification flag constants
    m.attr("MH_CHANGE_LATENCY")         = MH_CHANGE_LATENCY;
    m.attr("MH_CHANGE_PARAM_INFO")      = MH_CHANGE_PARAM_INFO;
    m.attr("MH_CHANGE_PROGRAM")         = MH_CHANGE_PROGRAM;
    m.attr("MH_CHANGE_NON_PARAM_STATE") = MH_CHANGE_NON_PARAM_STATE;

    // Processing precision constants
    m.attr("MH_PRECISION_SINGLE") = MH_PRECISION_SINGLE;
    m.attr("MH_PRECISION_DOUBLE") = MH_PRECISION_DOUBLE;

    // Default capacity of the MIDI-output buffer used by process_midi /
    // process_auto when the caller does not pass an explicit
    // midi_out_capacity. Events beyond the active capacity are dropped by
    // the C layer; a returned MIDI-out list whose length equals the
    // capacity means output may have been truncated -- raise the per-call
    // midi_out_capacity argument for dense streams (e.g. MPE aftertouch).
    m.attr("MIDI_OUT_CAPACITY") = MIDI_OUT_CAPACITY;

    // ----------------------------------------------------------------------
    // AudioBuffer (wrapper around juce::AudioBuffer<float>)
    // ----------------------------------------------------------------------
    //
    // Layout: planar float32, row-major (channels x frames). Data is one
    // contiguous block; the wrapper enforces this by only allowing the
    // (channels, frames) constructor of juce::AudioBuffer.
    //
    // Buffer-protocol exposure: __dlpack__ returns an nb::ndarray that
    // aliases the underlying memory. nanobind's nb::ndarray<...> parameter
    // converter consults __dlpack__, so AudioBuffer instances can be passed
    // directly to Plugin.process / chain.process / etc. on Python 3.10+
    // without an explicit .array property or memoryview cast.
    //
    // Slicing: numpy-shaped 2-axis indexing, with documented limits (no
    // strided slices, no fancy indexing, no Ellipsis -- raise TypeError
    // pointing the user at .as_ndarray() for those).
    // AudioBuffer (float32) and AudioBufferD (float64) share one
    // implementation: a generic lambda binds the class for a sample type T.
    // The local `using MhAudioBuffer` shadows the file-scope float alias so
    // the body below is written once and instantiated for both types.
    auto bind_audio_buffer = [&m](auto sample_tag, const char* name,
                                  const char* dtype_str) {
        using T = decltype(sample_tag);
        using MhAudioBuffer = MhAudioBufferT<T>;
        const std::string class_doc =
            std::string("Planar ") + dtype_str +
            " audio buffer (stdlib-only; backed by juce::AudioBuffer).\n\n"
            "Layout is (channels x frames) row-major. The buffer is always\n"
            "contiguous in memory and exposes the DLPack buffer protocol, so it\n"
            "can be passed directly to Plugin.process / PluginChain.process /\n"
            "minihost.write_audio without an explicit conversion.\n\n"
            "2-axis indexing follows numpy conventions with deliberate limits:\n"
            "  buf[ch, fr]                -> float\n"
            "  buf[ch_slice, fr_slice]    -> same-dtype buffer (copy, not view)\n"
            "Strided slices (step != 1), fancy indexing, boolean indexing, and\n"
            "Ellipsis raise TypeError; use .as_ndarray() if you need those.";
    nb::class_<MhAudioBuffer>(m, name, class_doc.c_str())
        .def(nb::init<int, int>(), "channels"_a, "frames"_a,
             "Allocate a new buffer of (channels, frames) samples, "
             "zero-initialized.")

        .def_prop_ro("channels", &MhAudioBuffer::channels,
                     "Number of channels.")
        .def_prop_ro("frames", &MhAudioBuffer::frames,
                     "Number of frames per channel.")
        .def_prop_ro("shape",
                     [](const MhAudioBuffer& self) {
                         return nb::make_tuple(self.channels(), self.frames());
                     },
                     "(channels, frames). Matches numpy's .shape on 2D arrays.")
        .def_prop_ro_static("dtype",
                            [dtype_str](nb::handle) { return std::string(dtype_str); },
                            "Element dtype string ('float32' or 'float64').")

        .def("__len__", &MhAudioBuffer::channels,
             "Number of channels (matches numpy's len() on 2D arrays).")
        .def("__repr__",
             [name](const MhAudioBuffer& self) {
                 return std::string(name) + "(channels=" +
                        std::to_string(self.channels()) +
                        ", frames=" + std::to_string(self.frames()) + ")";
             })

        // ---- 2-axis indexing ----
        .def("__getitem__",
             [](MhAudioBuffer& self, nb::object key) -> nb::object {
                 auto [ch_key, fr_key] = require_2tuple(key);

                 // Scalar/scalar fast path -> Python float
                 if (PyLong_Check(ch_key.ptr()) && PyLong_Check(fr_key.ptr())) {
                     int ch = normalize_index(nb::cast<int>(ch_key),
                                              self.channels(), "channel");
                     int fr = normalize_index(nb::cast<int>(fr_key),
                                              self.frames(), "frame");
                     return nb::cast(self.data()[(size_t)ch * self.frames() + fr]);
                 }

                 // Slice or scalar mixed -> new AudioBuffer (copy).
                 // Scalar axis becomes 1-element (so buf[0, 100:200] returns
                 // a 1xN buffer, never a flat 1D array -- consistent shape).
                 auto [ch_start, ch_count] = resolve_axis_key(ch_key,
                                                              self.channels(),
                                                              "channel");
                 auto [fr_start, fr_count] = resolve_axis_key(fr_key,
                                                              self.frames(),
                                                              "frame");
                 auto* out = new MhAudioBuffer(ch_count, fr_count);
                 const T* src = self.data();
                 T* dst = out->data();
                 const size_t src_stride = (size_t)self.frames();
                 const size_t dst_stride = (size_t)fr_count;
                 const size_t bytes = (size_t)fr_count * sizeof(T);
                 for (int i = 0; i < ch_count; ++i) {
                     std::memcpy(dst + (size_t)i * dst_stride,
                                 src + ((size_t)ch_start + i) * src_stride + fr_start,
                                 bytes);
                 }
                 // Hand ownership of the new instance to Python.
                 return nb::cast(out, nb::rv_policy::take_ownership);
             })
        .def("__setitem__",
             [](MhAudioBuffer& self, nb::object key, nb::object value) {
                 auto [ch_key, fr_key] = require_2tuple(key);
                 auto [ch_start, ch_count] = resolve_axis_key(ch_key,
                                                              self.channels(),
                                                              "channel");
                 auto [fr_start, fr_count] = resolve_axis_key(fr_key,
                                                              self.frames(),
                                                              "frame");

                 T* dst = self.data();
                 const size_t dst_stride = (size_t)self.frames();
                 const size_t bytes = (size_t)fr_count * sizeof(T);

                 // Scalar broadcast.
                 if (PyFloat_Check(value.ptr()) || PyLong_Check(value.ptr())) {
                     T v = nb::cast<T>(value);
                     for (int i = 0; i < ch_count; ++i) {
                         T* row = dst + ((size_t)ch_start + i) * dst_stride
                                      + fr_start;
                         for (int j = 0; j < fr_count; ++j) row[j] = v;
                     }
                     return;
                 }

                 // 2D buffer-protocol source (numpy ndarray, AudioBuffer
                 // via DLPack, etc.). Shape and dtype must match exactly.
                 nb::ndarray<const T, nb::shape<-1, -1>, nb::c_contig,
                             nb::device::cpu> src;
                 try {
                     src = nb::cast<nb::ndarray<const T, nb::shape<-1, -1>,
                                                nb::c_contig, nb::device::cpu>>(value);
                 } catch (const nb::cast_error&) {
                     throw nb::type_error(
                         "AudioBuffer.__setitem__ value must be a Python "
                         "scalar (broadcast) or a 2D c-contiguous buffer of "
                         "matching dtype (AudioBuffer / numpy ndarray / similar).");
                 }
                 if (checked_dim(src.shape(0)) != ch_count
                     || checked_dim(src.shape(1)) != fr_count) {
                     throw nb::value_error(
                         ("Source shape " + std::to_string(src.shape(0)) + "x"
                          + std::to_string(src.shape(1)) +
                          " does not match destination slice " +
                          std::to_string(ch_count) + "x" +
                          std::to_string(fr_count)).c_str());
                 }
                 const T* src_data = src.data();
                 const size_t src_stride = (size_t)src.shape(1);
                 for (int i = 0; i < ch_count; ++i) {
                     std::memcpy(dst + ((size_t)ch_start + i) * dst_stride
                                       + fr_start,
                                 src_data + (size_t)i * src_stride,
                                 bytes);
                 }
             })

        // ---- DSP ops borrowed from juce::AudioBuffer ----
        .def("clear",
             [](MhAudioBuffer& self,
                std::optional<int> start, std::optional<int> count) {
                 int s = start.value_or(0);
                 int n = count.value_or(self.frames() - s);
                 if (s < 0 || n < 0 || s + n > self.frames()) {
                     throw nb::value_error("clear range out of bounds");
                 }
                 self.juce().clear(s, n);
             },
             "start"_a = nb::none(), "count"_a = nb::none(),
             "Zero-fill all channels in the range [start, start+count). "
             "Defaults to the whole buffer.")
        .def("apply_gain",
             [](MhAudioBuffer& self, float gain) {
                 self.juce().applyGain(gain);
             }, "gain"_a,
             "Multiply every sample by `gain` in place.")
        .def("magnitude",
             [](MhAudioBuffer& self,
                std::optional<int> start, std::optional<int> count) {
                 int s = start.value_or(0);
                 int n = count.value_or(self.frames() - s);
                 if (s < 0 || n < 0 || s + n > self.frames()) {
                     throw nb::value_error("magnitude range out of bounds");
                 }
                 // JUCE's min/max scan skips NaN, so a buffer with NaN at
                 // frame 0 reported 0.0 and normalisation silently did nothing.
                 const auto& buf = self.juce();
                 using Sample = std::decay_t<decltype(*buf.getReadPointer(0))>;
                 for (int c = 0; c < buf.getNumChannels(); ++c) {
                     const Sample* x = buf.getReadPointer(c);
                     for (int i = s; i < s + n; ++i)
                         if (std::isnan(x[i]))
                             return std::numeric_limits<Sample>::quiet_NaN();
                 }
                 return buf.getMagnitude(s, n);
             },
             "start"_a = nb::none(), "count"_a = nb::none(),
             "Return the peak absolute sample value across all channels in "
             "the range [start, start+count). Defaults to the whole buffer. "
             "NaN if the range contains NaN.")
        .def("copy",
             [](const MhAudioBuffer& self) {
                 auto* out = new MhAudioBuffer(self.channels(),
                                               self.frames());
                 std::memcpy(out->data(), self.data(),
                             (size_t)self.channels() * self.frames()
                                 * sizeof(T));
                 return nb::cast(out, nb::rv_policy::take_ownership);
             },
             "Return a deep copy of this buffer.")

        // ---- Extended JUCE DSP ops ----
        // Each is a thin wrapper over juce::AudioBuffer<float>'s
        // corresponding method, with bounds-checking translated to
        // ValueError.
        .def("apply_gain_ramp",
             [](MhAudioBuffer& self,
                int start, int count,
                float gain_start, float gain_end) {
                 if (start < 0 || count < 0
                     || start + count > self.frames()) {
                     throw nb::value_error("apply_gain_ramp range out of bounds");
                 }
                 self.juce().applyGainRamp(start, count, gain_start, gain_end);
             },
             "start"_a, "count"_a, "gain_start"_a, "gain_end"_a,
             "Apply a linear gain ramp from gain_start to gain_end across "
             "[start, start+count) samples on all channels in place. "
             "Useful for declicking, fade-in/fade-out without numpy.")
        .def("apply_gain_per_channel",
             [](MhAudioBuffer& self, const std::vector<float>& gains) {
                 if ((int)gains.size() != self.channels()) {
                     throw nb::value_error(
                         ("gains length " + std::to_string(gains.size()) +
                          " does not match channel count " +
                          std::to_string(self.channels())).c_str());
                 }
                 for (int ch = 0; ch < self.channels(); ++ch) {
                     self.juce().applyGain(ch, 0, self.frames(), gains[ch]);
                 }
             },
             "gains"_a,
             "Apply a per-channel gain in a single call. `gains` must be "
             "a sequence of floats with length equal to the buffer's "
             "channel count.")
        .def("add_from",
             [](MhAudioBuffer& self,
                int dest_channel, int dest_start,
                const MhAudioBuffer& source,
                int source_channel, int source_start,
                int count, float gain) {
                 if (dest_channel < 0 || dest_channel >= self.channels()) {
                     throw nb::value_error("dest_channel out of range");
                 }
                 if (source_channel < 0 || source_channel >= source.channels()) {
                     throw nb::value_error("source_channel out of range");
                 }
                 if (count < 0 || dest_start < 0
                     || dest_start + count > self.frames()) {
                     throw nb::value_error("dest range out of bounds");
                 }
                 if (source_start < 0
                     || source_start + count > source.frames()) {
                     throw nb::value_error("source range out of bounds");
                 }
                 self.juce().addFrom(dest_channel, dest_start,
                                     source.juce(),
                                     source_channel, source_start,
                                     count, gain);
             },
             "dest_channel"_a, "dest_start"_a, "source"_a,
             "source_channel"_a, "source_start"_a, "count"_a,
             "gain"_a = 1.0f,
             "Mix `count` samples from "
             "source[source_channel, source_start : source_start+count] into "
             "self[dest_channel, dest_start : dest_start+count] in place, "
             "scaled by `gain`. The destination range is overwritten as "
             "dst[i] += gain * src[i].")
        .def("add_from_with_ramp",
             [](MhAudioBuffer& self,
                int dest_channel, int dest_start,
                const MhAudioBuffer& source,
                int source_channel, int source_start,
                int count, float gain_start, float gain_end) {
                 if (dest_channel < 0 || dest_channel >= self.channels()) {
                     throw nb::value_error("dest_channel out of range");
                 }
                 if (source_channel < 0 || source_channel >= source.channels()) {
                     throw nb::value_error("source_channel out of range");
                 }
                 if (count < 0 || dest_start < 0
                     || dest_start + count > self.frames()) {
                     throw nb::value_error("dest range out of bounds");
                 }
                 if (source_start < 0
                     || source_start + count > source.frames()) {
                     throw nb::value_error("source range out of bounds");
                 }
                 const T* src_ptr =
                     source.juce().getReadPointer(source_channel) + source_start;
                 self.juce().addFromWithRamp(dest_channel, dest_start, src_ptr,
                                              count, gain_start, gain_end);
             },
             "dest_channel"_a, "dest_start"_a, "source"_a,
             "source_channel"_a, "source_start"_a, "count"_a,
             "gain_start"_a, "gain_end"_a,
             "Mix `count` samples from source with a linear gain ramp from "
             "gain_start to gain_end into the named destination range "
             "in place. Useful for ramped crossfades / mixes.")
        .def("get_rms_level",
             [](MhAudioBuffer& self, int channel,
                int start, std::optional<int> count) {
                 int n = count.value_or(self.frames() - start);
                 if (channel < 0 || channel >= self.channels()) {
                     throw nb::value_error("channel out of range");
                 }
                 if (start < 0 || n < 0 || start + n > self.frames()) {
                     throw nb::value_error("get_rms_level range out of bounds");
                 }
                 return self.juce().getRMSLevel(channel, start, n);
             },
             "channel"_a, "start"_a = 0, "count"_a = nb::none(),
             "Return the RMS level of `channel` over [start, start+count). "
             "Defaults to the whole channel.")
        .def("reverse",
             [](MhAudioBuffer& self,
                std::optional<int> start_opt,
                std::optional<int> count_opt) {
                 int start = start_opt.value_or(0);
                 int n = count_opt.value_or(self.frames() - start);
                 if (start < 0 || n < 0 || start + n > self.frames()) {
                     throw nb::value_error("reverse range out of bounds");
                 }
                 self.juce().reverse(start, n);
             },
             "start"_a = nb::none(), "count"_a = nb::none(),
             "Reverse sample order in place across all channels. Defaults "
             "to the whole buffer. For a single-channel reverse use "
             "reverse_channel().")
        .def("reverse_channel",
             [](MhAudioBuffer& self, int channel,
                std::optional<int> start_opt,
                std::optional<int> count_opt) {
                 int start = start_opt.value_or(0);
                 int n = count_opt.value_or(self.frames() - start);
                 if (channel < 0 || channel >= self.channels()) {
                     throw nb::value_error("channel out of range");
                 }
                 if (start < 0 || n < 0 || start + n > self.frames()) {
                     throw nb::value_error("reverse range out of bounds");
                 }
                 self.juce().reverse(channel, start, n);
             },
             "channel"_a, "start"_a = nb::none(), "count"_a = nb::none(),
             "Reverse a single channel's sample order in place over "
             "[start, start+count). Defaults to the whole channel.")

        // ---- Zero-copy channel-range view ----
        .def("channel_view",
             [](nb::handle self_h, int start, int count) {
                 auto& self = nb::cast<MhAudioBuffer&>(self_h);
                 if (start < 0 || count < 1 ||
                     start + count > self.channels()) {
                     throw nb::value_error(
                         "channel_view range out of bounds "
                         "(need start >= 0, count >= 1, "
                         "start + count <= channels)");
                 }
                 std::vector<T*> ptrs((size_t)count);
                 for (int i = 0; i < count; ++i) {
                     ptrs[(size_t)i] = self.juce().getWritePointer(start + i);
                 }
                 auto* view = new MhAudioBuffer(
                     typename MhAudioBuffer::AliasTag{},
                     ptrs.data(), count, self.frames());
                 return nb::cast(view, nb::rv_policy::take_ownership);
             },
             "start"_a, "count"_a, nb::keep_alive<0, 1>(),
             "Return a new AudioBuffer aliasing (zero-copy) the contiguous "
             "channel range [start, start+count) of this buffer. Writes "
             "through the view are visible in the parent and vice versa. The "
             "parent is kept alive for the view's lifetime; do not resize the "
             "parent while a view exists. Only channel ranges are supported "
             "(channels are contiguous); frame slicing would require strided "
             "views and is not offered.")

        // ---- Buffer-protocol export (DLPack) ----
        // Allows Plugin.process(buf, out) etc. to consume AudioBuffer
        // directly without an explicit .as_ndarray() / memoryview conversion.
        .def("__dlpack__",
             [](nb::handle self_h, nb::handle /*stream*/) {
                 auto& self = nb::cast<MhAudioBuffer&>(self_h);
                 size_t shape[2] = { (size_t)self.channels(),
                                     (size_t)self.frames() };
                 return nb::ndarray<T, nb::shape<-1, -1>, nb::c_contig,
                                    nb::device::cpu>(
                     self.data(), 2, shape, self_h);
             },
             "stream"_a = nb::none(),
             "DLPack export. Consumers like nanobind's nb::ndarray and "
             "numpy.asarray call this to obtain a zero-copy view. AudioBufferD "
             "exports float64, so it feeds Plugin.process_double directly.")
        .def("__dlpack_device__",
             [](const MhAudioBuffer&) {
                 return nb::make_tuple(1, 0);  // (kDLCPU, device_id=0)
             },
             "DLPack device descriptor. Always (kDLCPU=1, 0).")

        // ---- numpy interop (lazy import) ----
        // For both .as_ndarray() and .__array__(), we receive the bound
        // object as nb::handle (the Python self) so we can pass it as the
        // owner of the returned nb::ndarray. The owner is what keeps the
        // AudioBuffer alive while the consuming numpy array (or DLPack
        // capsule) is in use; without it the underlying memory is freed
        // out from under any view that outlives the local reference.
        .def("as_ndarray",
             [](nb::handle self_h) {
                 auto& self = nb::cast<MhAudioBuffer&>(self_h);
                 size_t shape[2] = { (size_t)self.channels(),
                                     (size_t)self.frames() };
                 return nb::ndarray<nb::numpy, T, nb::shape<-1, -1>,
                                    nb::c_contig>(
                     self.data(), 2, shape, self_h);
             },
             "Return a numpy.ndarray view of this buffer (zero-copy). "
             "Requires numpy installed; raises ImportError otherwise.")
        // numpy's asarray()/array() consult __array__ before __dlpack__.
        // Without this hook, numpy falls back to iterating __getitem__,
        // which our 2-axis-only indexing rejects.
        .def("__array__",
             [](nb::handle self_h,
                nb::handle /*dtype*/, nb::handle /*copy*/) {
                 auto& self = nb::cast<MhAudioBuffer&>(self_h);
                 size_t shape[2] = { (size_t)self.channels(),
                                     (size_t)self.frames() };
                 return nb::ndarray<nb::numpy, T, nb::shape<-1, -1>,
                                    nb::c_contig>(
                     self.data(), 2, shape, self_h);
             },
             "dtype"_a = nb::none(), "copy"_a = nb::none(),
             "numpy interop hook. Returns a numpy ndarray view (zero-copy). "
             "dtype and copy arguments are accepted for numpy 2.x compatibility "
             "but ignored (the view keeps the buffer's dtype; numpy may copy).")
        .def_static("from_numpy",
             [](nb::ndarray<const T, nb::shape<-1, -1>, nb::c_contig,
                            nb::device::cpu> arr) {
                 int channels = checked_dim(arr.shape(0));
                 int frames = checked_dim(arr.shape(1));
                 auto* buf = new MhAudioBuffer(channels, frames);
                 std::memcpy(buf->data(), arr.data(),
                             (size_t)channels * frames * sizeof(T));
                 return nb::cast(buf, nb::rv_policy::take_ownership);
             }, "array"_a,
             "Construct a new buffer by copying from a 2D c-contiguous array "
             "of matching dtype (numpy ndarray, another buffer, etc.).");
    };  // bind_audio_buffer

    bind_audio_buffer(float{},  "AudioBuffer",  "float32");
    bind_audio_buffer(double{}, "AudioBufferD", "float64");

    // GC slots for the two types that hold Python callables in C++ members.
    // See Plugin::tp_traverse for why a type in that position needs them.
    // Supplying Py_tp_traverse is what makes nanobind set Py_TPFLAGS_HAVE_GC
    // on the type, which is what puts its instances in front of the
    // collector at all.
    static PyType_Slot plugin_slots[] = {
        { Py_tp_traverse, (void*) Plugin::tp_traverse },
        { Py_tp_clear,    (void*) Plugin::tp_clear },
        { 0, nullptr }
    };

    static PyType_Slot midi_in_slots[] = {
        { Py_tp_traverse, (void*) MidiIn::tp_traverse },
        { Py_tp_clear,    (void*) MidiIn::tp_clear },
        { 0, nullptr }
    };

    static PyType_Slot osc_server_slots[] = {
        { Py_tp_traverse, (void*) OscServer::tp_traverse },
        { Py_tp_clear,    (void*) OscServer::tp_clear },
        { 0, nullptr }
    };

    nb::class_<Plugin>(m, "Plugin", nb::type_slots(plugin_slots),
        "A loaded audio plugin (VST3 or AudioUnit).\n\n"
        "Threading: construction, destruction, and thread-affine control "
        "operations (state, parameter text, program names, reset, sample_rate, "
        "processing precision, ...) are marshaled onto a dedicated native "
        "plugin thread, so a plugin may be built on one thread and used or "
        "closed from another (this is what makes open_async safe). Disable "
        "with the MINIHOST_MESSAGE_THREAD=0 environment variable. The process "
        "methods (process, process_midi, process_auto, process_double, "
        "process_sidechain) are the exception: they run lock-free on the "
        "caller's thread for real-time use and must be called from a single "
        "thread. Reconfiguring methods (set_sample_rate, set_state, "
        "set_processing_precision, set_non_realtime, reset) still must not "
        "overlap a process call -- they reconfigure the audio pipeline while "
        "process runs unprotected. Stop processing before calling them.")
        .def(nb::init<const std::string&, double, int, int, int, int>(),
             nb::arg("path"),
             nb::arg("sample_rate") = 48000.0,
             nb::arg("max_block_size") = 512,
             nb::arg("in_channels") = 2,
             nb::arg("out_channels") = 2,
             nb::arg("sidechain_channels") = 0,
             nb::call_guard<nb::gil_scoped_release>(),
             "Open an audio plugin (VST3 or AudioUnit). Use sidechain_channels > 0 for sidechain support.")

        .def_static("from_descriptor", &Plugin::from_descriptor,
             nb::arg("descriptor_xml"),
             nb::arg("sample_rate") = 48000.0,
             nb::arg("max_block_size") = 512,
             nb::arg("in_channels") = 2,
             nb::arg("out_channels") = 2,
             nb::rv_policy::take_ownership,
             // Release the GIL across the blocking native load, matching the
             // direct Plugin(...) constructor (see Session.open above).
             nb::call_guard<nb::gil_scoped_release>(),
             "Open a plugin from a serialized juce::PluginDescription (its "
             "createXml() form). Required for AudioUnits, which have no file "
             "path. descriptor_xml is the UTF-8 XML string.")

        // Properties
        .def_prop_ro("path", &Plugin::path,
                     "Plugin file path passed to the constructor")
        .def_prop_ro("num_params", &Plugin::num_params,
                     "Number of parameters")
        .def_prop_ro("num_input_channels", &Plugin::num_input_channels,
                     "Number of input channels")
        .def_prop_ro("num_output_channels", &Plugin::num_output_channels,
                     "Number of output channels")
        .def_prop_ro("latency_samples", &Plugin::latency_samples,
                     "Plugin latency in samples")
        .def_prop_ro("midi_out_dropped",
                     &Plugin::midi_out_dropped,
                     "MIDI output events the last process_midi / process_auto call "
                     "produced beyond midi_out_capacity, and so dropped.")
        .def_prop_ro("tail_seconds", &Plugin::tail_seconds,
                     "Plugin tail length in seconds")
        .def_prop_ro("sidechain_channels", &Plugin::sidechain_channels,
                     "Number of sidechain input channels (0 if none)")
        .def_prop_ro("max_block_size", &Plugin::max_block_size,
                     "Largest block (frames) this plugin was prepared for. "
                     "Every process call rejects more than this.")
        .def_prop_ro("accepts_midi", &Plugin::accepts_midi,
                     "True if plugin accepts MIDI input")
        .def_prop_ro("produces_midi", &Plugin::produces_midi,
                     "True if plugin produces MIDI output")
        .def_prop_ro("is_midi_effect", &Plugin::is_midi_effect,
                     "True if plugin is a pure MIDI effect (no audio)")
        .def_prop_ro("supports_mpe", &Plugin::supports_mpe,
                     "True if plugin supports MIDI Polyphonic Expression")
        .def_prop_ro("num_input_buses", &Plugin::num_input_buses,
                     "Number of input buses")
        .def_prop_ro("num_output_buses", &Plugin::num_output_buses,
                     "Number of output buses")
        .def_prop_rw("sample_rate", &Plugin::get_sample_rate, &Plugin::set_sample_rate,
                     "Current sample rate (can be changed without reloading)")

        // Bus layout
        .def("get_bus_info", &Plugin::get_bus_info,
             nb::arg("is_input"), nb::arg("bus_index"),
             "Get bus info as dict (name, num_channels, is_main, is_enabled)")

        // Parameter access
        .def("get_param", &Plugin::get_param,
             nb::arg("index"),
             "Get parameter value (normalized 0-1)")
        .def("set_param", &Plugin::set_param,
             nb::arg("index"), nb::arg("value"),
             "Set parameter value (normalized 0-1)")
        .def("get_param_info", &Plugin::get_param_info,
             nb::arg("index"),
             "Get parameter metadata as dict")
        .def("find_param", &Plugin::find_param,
             nb::arg("name"),
             "Find parameter index by name (case-insensitive). Raises RuntimeError if not found.")
        .def("get_param_by_name", &Plugin::get_param_by_name,
             nb::arg("name"),
             "Get parameter value by name (case-insensitive)")
        .def("set_param_by_name", &Plugin::set_param_by_name,
             nb::arg("name"), nb::arg("value"),
             "Set parameter value by name (case-insensitive)")

        // Parameter morphing (native mh_morph_* C API)
        .def("morph_capture", &Plugin::morph_capture,
             "Capture a snapshot of every parameter's current normalized "
             "value. Returns a list of floats, one per parameter (native "
             "single-call equivalent of minihost.morph.capture).")
        .def("morph_apply", &Plugin::morph_apply,
             nb::arg("values"),
             "Apply a snapshot: set every parameter from values (clamped to "
             "[0, 1]). Raises ValueError if len(values) != num_params.")
        .def("morph", &Plugin::morph,
             nb::arg("a"), nb::arg("b"), nb::arg("t"),
             "Interpolate snapshots a and b at blend t (a + (b-a)*t, clamped "
             "to [0, 1]) and apply the result to the plugin. Returns the "
             "applied snapshot. Raises ValueError on length mismatch.")

        .def("param_to_text", &Plugin::param_to_text,
             nb::arg("index"), nb::arg("value"),
             "Convert normalized value (0-1) to display string (e.g., '2500 Hz')")
        .def("param_from_text", &Plugin::param_from_text,
             nb::arg("index"), nb::arg("text"),
             "Convert display string to normalized value (0-1)")

        // Factory presets (programs)
        .def_prop_ro("num_programs", &Plugin::num_programs,
                     "Number of factory presets")
        .def("get_program_name", &Plugin::get_program_name,
             nb::arg("index"),
             "Get name of factory preset at index")
        .def_prop_rw("program", &Plugin::get_program, &Plugin::set_program,
                     "Current factory preset index")

        // State
        .def("get_state", &Plugin::get_state,
             "Get plugin state as bytes")
        .def("set_state", &Plugin::set_state,
             nb::arg("data"),
             "Restore plugin state from bytes")

        // Bypass
        .def_prop_rw("bypass", &Plugin::get_bypass, &Plugin::set_bypass,
                     "Bypass state")

        // Reset
        .def("reset", &Plugin::reset, nb::call_guard<nb::gil_scoped_release>(),
             "Reset internal state (clears delay lines, reverb tails, etc.)")

        // Non-realtime mode
        .def_prop_rw("non_realtime", &Plugin::get_non_realtime, &Plugin::set_non_realtime,
                     "Non-realtime mode (enables higher-quality algorithms for offline processing)")

        // Transport
        .def("set_transport", &Plugin::set_transport,
             nb::arg("bpm"),
             nb::arg("time_sig_num") = 4,
             nb::arg("time_sig_denom") = 4,
             nb::arg("position_samples") = 0LL,
             nb::arg("position_beats") = 0.0,
             nb::arg("is_playing") = true,
             nb::arg("is_recording") = false,
             nb::arg("is_looping") = false,
             nb::arg("loop_start") = 0LL,
             nb::arg("loop_end") = 0LL,
             "Set transport info for tempo-synced plugins")
        .def("clear_transport", &Plugin::clear_transport,
             "Clear transport info")

        // Process
        .def("process", &Plugin::process,
             nb::arg("input"), nb::arg("output"), nb::call_guard<nb::gil_scoped_release>(),
             "Process audio (shape: [channels, frames])")
        .def("process_midi", &Plugin::process_midi,
             nb::arg("input"), nb::arg("output"), nb::arg("midi_in"),
             nb::arg("midi_out_capacity") = MIDI_OUT_CAPACITY,
             "Process audio with MIDI. midi_in: list of (sample_offset, status, data1, data2). "
             "Returns the list of output MIDI events. At most midi_out_capacity "
             "(default 256) events are returned; a returned count equal to "
             "midi_out_capacity means output may have been truncated -- raise it if so.")
        .def("process_auto", &Plugin::process_auto,
             nb::arg("input"), nb::arg("output"), nb::arg("midi_in"), nb::arg("param_changes"),
             nb::arg("midi_out_capacity") = MIDI_OUT_CAPACITY,
             "Process with sample-accurate automation. param_changes: list of (sample_offset, param_index, value). "
             "Returns the list of output MIDI events (capped at midi_out_capacity, default 256).")
        .def("process_sidechain", &Plugin::process_sidechain,
             nb::arg("main_in"), nb::arg("main_out"), nb::arg("sidechain_in"),
             nb::call_guard<nb::gil_scoped_release>(),
             "Process audio with sidechain input (all arrays shape: [channels, frames])")
        .def("process_sidechain_midi", &Plugin::process_sidechain_midi,
             nb::arg("main_in"), nb::arg("main_out"), nb::arg("sidechain_in"),
             nb::arg("midi_in"), nb::arg("midi_out_capacity") = MIDI_OUT_CAPACITY,
             "process_sidechain with MIDI. midi_in and the return value are as in "
             "process_midi.")

        // Double precision processing
        .def_prop_ro("supports_double", &Plugin::supports_double,
                     "True if plugin supports native double precision processing")
        .def("process_double", &Plugin::process_double,
             nb::arg("input"), nb::arg("output"), nb::call_guard<nb::gil_scoped_release>(),
             "Process audio with double precision (float64). Shape: "
             "[channels, frames]. Accepts float64 numpy arrays or AudioBufferD "
             "(via DLPack) -- the latter needs no numpy.")

        // Processing precision
        .def_prop_rw("processing_precision",
                     &Plugin::get_processing_precision, &Plugin::set_processing_precision,
                     "Processing precision (MH_PRECISION_SINGLE=0 or MH_PRECISION_DOUBLE=1)")

        // Track properties
        .def("set_track_properties", &Plugin::set_track_properties,
             nb::arg("name") = nb::none(),
             nb::arg("colour") = nb::none(),
             "Set track name and/or colour (ARGB as int). Pass None to clear.")

        // Bus layout validation
        .def("check_buses_layout", &Plugin::check_buses_layout,
             nb::arg("input_channels"), nb::arg("output_channels"),
             "Check if a bus layout is supported. Takes lists of channel counts per bus.")

        // Parameter gestures (host -> plugin)
        .def("begin_param_gesture", &Plugin::begin_param_gesture,
             nb::arg("index"),
             "Signal start of a parameter change gesture")
        .def("end_param_gesture", &Plugin::end_param_gesture,
             nb::arg("index"),
             "Signal end of a parameter change gesture")

        // Current program state
        .def("get_program_state", &Plugin::get_program_state,
             "Get current program state as bytes (lighter than get_state)")
        .def("set_program_state", &Plugin::set_program_state,
             nb::arg("data"),
             "Restore current program state from bytes")

        // Change notification callbacks (deferred -- never called on audio thread)
        .def("set_change_callback", &Plugin::set_change_callback,
             nb::arg("callback").none(),
             "Register callback for processor-level changes (latency, param info, program). "
             "Callback receives (flags: int). Pass None to clear. "
             "Events are queued and dispatched when poll_callbacks() is called.")
        .def("set_param_value_callback", &Plugin::set_param_value_callback,
             nb::arg("callback").none(),
             "Register callback for plugin-initiated parameter changes. "
             "Callback receives (param_index: int, new_value: float). Pass None to clear. "
             "Events are queued and dispatched when poll_callbacks() is called.")
        .def("set_param_gesture_callback", &Plugin::set_param_gesture_callback,
             nb::arg("callback").none(),
             "Register callback for parameter gesture begin/end from plugin UI. "
             "Callback receives (param_index: int, gesture_starting: bool). Pass None to clear. "
             "Events are queued and dispatched when poll_callbacks() is called.")
        .def("poll_callbacks", &Plugin::poll_callbacks,
             "Drain pending callback events and dispatch to registered Python callbacks. "
             "Call this periodically from your main/UI thread to receive change, "
             "parameter value, and gesture notifications. Returns the number of events dispatched. "
             "If a callback raises, the exception propagates and the undelivered events stay "
             "queued for the next call. Called from inside a callback, it returns 0.")
        .def("callback_events_dropped", &Plugin::callback_events_dropped,
             "Return (and reset) the count of callback events dropped because "
             "the bounded queue (capacity 1024) was full. Non-zero values "
             "indicate poll_callbacks() is not being called frequently enough.")

        // Explicit close + context-manager support
        .def("close", &Plugin::close,
             "Release plugin resources immediately. Idempotent. Subsequent "
             "operations on this Plugin raise RuntimeError. Equivalent to "
             "letting the Plugin go out of scope, but deterministic.")
        .def("__enter__", &Plugin::enter, nb::rv_policy::reference)
        .def("__exit__", [](Plugin& self, const nb::args&) {
            self.close();
        });

    // PluginChain class for chaining multiple plugins
    static PyType_Slot plugin_chain_slots[] = {
        { Py_tp_traverse, (void*) PluginChain::tp_traverse },
        { Py_tp_clear,    (void*) PluginChain::tp_clear },
        { 0, nullptr }
    };

    nb::class_<PluginChain>(m, "PluginChain", nb::type_slots(plugin_chain_slots))
        .def(nb::init<nb::list>(),
             nb::arg("plugins"),
             "Create a plugin chain from a list of Plugin instances. "
             "Audio flows sequentially through plugins (e.g., synth -> reverb -> limiter). "
             "All plugins must have the same sample rate. "
             "MIDI flows alongside the audio: it enters the first plugin that accepts "
             "MIDI, and any plugin reporting produces_midi replaces the stream for the "
             "plugins after it, so a MIDI effect can drive an instrument further down "
             "(e.g. arpeggiator -> synth -> reverb). A plugin reporting no MIDI output "
             "ends the stream, so MIDI effects must come before the instrument.")

        // Properties
        .def_prop_ro("num_plugins", &PluginChain::num_plugins,
                     "Number of plugins in the chain")
        .def_prop_ro("latency_samples", &PluginChain::latency_samples,
                     "Total latency in samples (sum of all plugin latencies)")
        .def_prop_ro("midi_dropped",
                     &PluginChain::midi_dropped,
                     "MIDI events the last process_midi / process_auto call dropped: "
                     "between plugins past 4096 per block, or past midi_out_capacity.")
        .def_prop_ro("num_input_channels", &PluginChain::num_input_channels,
                     "Number of input channels (from first plugin)")
        .def_prop_ro("num_output_channels", &PluginChain::num_output_channels,
                     "Number of output channels (from last plugin)")
        .def_prop_ro("sample_rate", &PluginChain::get_sample_rate,
                     "Sample rate (all plugins have the same rate)")
        .def_prop_ro("tail_seconds", &PluginChain::tail_seconds,
                     "Tail length in seconds: the sum of the plugins' tails, "
                     "since in series each rings on the tail of the one before.")
        .def_prop_ro("max_block_size", &PluginChain::max_block_size,
                     "Largest block (frames) the chain can process -- the "
                     "minimum across its plugins.")

        // Get plugin by index
        .def("get_plugin", &PluginChain::get_plugin,
             nb::arg("index"),
             nb::rv_policy::reference_internal,
             "Get a plugin from the chain by index")

        // Per-plugin dry/wet mix
        .def("set_mix", &PluginChain::set_mix,
             nb::arg("plugin_index"), nb::arg("mix"),
             "Set the dry/wet mix for a plugin in the chain. mix is "
             "in [0.0, 1.0]: 1.0=full wet (default), 0.0=full dry "
             "(plugin output bypassed), 0.5=equal blend. Raises if the "
             "plugin's input and output channel counts differ.")
        .def("get_mix", &PluginChain::get_mix,
             nb::arg("plugin_index"),
             "Get the current dry/wet mix for a plugin in the chain.")

        // Reset
        .def("reset", &PluginChain::reset,
             "Reset all plugins (clears delay lines, reverb tails, etc.)")

        // Non-realtime mode
        .def("set_non_realtime", &PluginChain::set_non_realtime,
             nb::arg("non_realtime"),
             "Set non-realtime mode for all plugins in the chain")

        // Process
        .def("process", &PluginChain::process,
             nb::arg("input"), nb::arg("output"), nb::call_guard<nb::gil_scoped_release>(),
             "Process audio through the chain (shape: [channels, frames])")
        .def("process_midi", &PluginChain::process_midi,
             nb::arg("input"), nb::arg("output"), nb::arg("midi_in"),
             nb::arg("midi_out_capacity") = MIDI_OUT_CAPACITY,
             "Process audio with MIDI. midi_in: list of (sample_offset, status, data1, data2), "
             "delivered to the first plugin that accepts MIDI and then carried onward by any "
             "plugin that produces MIDI. "
             "Returns the MIDI leaving the LAST plugin -- empty unless that plugin reports "
             "produces_midi (capped at midi_out_capacity, default 256).")
        .def("process_auto", &PluginChain::process_auto,
             nb::arg("input"), nb::arg("output"), nb::arg("midi_in"), nb::arg("param_changes"),
             nb::arg("midi_out_capacity") = MIDI_OUT_CAPACITY,
             "Process with sample-accurate automation. param_changes: list of (sample_offset, plugin_index, param_index, value). "
             "Returns the list of output MIDI events (capped at midi_out_capacity, default 256).")

        // Explicit close + context-manager support
        .def("close", &PluginChain::close,
             "Release the chain's internal resources. Idempotent. The "
             "underlying Plugin objects are not closed by this call; they "
             "remain owned by the caller (or by their own context managers).")
        .def("__enter__", &PluginChain::enter, nb::rv_policy::reference)
        .def("__exit__", [](PluginChain& self, const nb::args&) {
            self.close();
        });

    // PluginBus: parallel-branches-summed routing
    static PyType_Slot plugin_bus_slots[] = {
        { Py_tp_traverse, (void*) PluginBus::tp_traverse },
        { Py_tp_clear,    (void*) PluginBus::tp_clear },
        { 0, nullptr }
    };

    nb::class_<PluginBus>(m, "PluginBus", nb::type_slots(plugin_bus_slots))
        .def(nb::init<int, int, int, double>(),
             nb::arg("num_in_channels"),
             nb::arg("num_out_channels"),
             nb::arg("max_block_size") = 8192,
             nb::arg("sample_rate") = 48000.0,
             "Create a plugin bus. Branches added later must produce "
             "num_out_channels outputs at sample_rate and read at most "
             "num_in_channels inputs -- fewer is allowed, and an "
             "instrument branch reads none. Pass num_in_channels=0 to "
             "layer MIDI-driven instruments, which have no audio input. "
             "Branches are processed in parallel and their outputs summed "
             "(with per-branch gain) into the bus output. For arbitrary "
             "node-to-node routing use PluginGraph instead.")
        .def("add_branch", &PluginBus::add_branch,
             nb::arg("chain"), nb::arg("gain") = 1.0f,
             "Add a PluginChain branch with the given summing gain "
             "(linear; default 1.0). The branch must produce the bus's "
             "output channel count and read at most its input channel "
             "count. Returns the branch index.")
        .def("set_branch_gain", &PluginBus::set_branch_gain,
             nb::arg("branch_index"), nb::arg("gain"),
             "Set a branch's summing gain.")
        .def("get_branch_gain", &PluginBus::get_branch_gain,
             nb::arg("branch_index"),
             "Get a branch's summing gain.")
        .def_prop_ro("num_branches", &PluginBus::num_branches,
                     "Number of branches in the graph.")
        .def_prop_ro("num_input_channels", &PluginBus::num_input_channels)
        .def_prop_ro("num_output_channels", &PluginBus::num_output_channels)
        .def_prop_ro("sample_rate", &PluginBus::get_sample_rate)
        .def_prop_ro("max_block_size", &PluginBus::max_block_size)
        .def_prop_ro("latency_samples", &PluginBus::latency_samples,
                     "Maximum latency across all branches (parallel "
                     "branches do not accumulate latency).")
        .def_prop_ro("tail_seconds", &PluginBus::tail_seconds,
                     "Maximum tail across all branches.")
        .def("process", &PluginBus::process,
             nb::arg("input"), nb::arg("output"), nb::call_guard<nb::gil_scoped_release>(),
             "Fan input to every branch, sum branch outputs (each "
             "scaled by its gain) into output.")
        .def("process_midi", &PluginBus::process_midi,
             nb::arg("input"), nb::arg("output"), nb::arg("midi_in"),
             nb::arg("midi_out_capacity") = MIDI_OUT_CAPACITY,
             "Fan input audio and MIDI to every branch (each branch "
             "routes MIDI as PluginChain.process_midi does), then sum branch outputs "
             "(each scaled by its gain) into output. This is the "
             "layering primitive: one MIDI part drives N parallel "
             "instruments whose audio is summed. midi_in is a list of "
             "(sample_offset, status, data1, data2) tuples. Muted "
             "branches (gain 0.0) are skipped. Returns a (events, overflow) "
             "tuple: the MIDI leaving each branch's last plugin, merged, as a list of (sample_offset, "
             "status, data1, data2) tuples, stably sorted by offset (branch "
             "order preserved at equal offsets), and a bool that is True if "
             "the merge hit midi_out_capacity (default 256) and events may "
             "have been dropped.")
        .def("close", &PluginBus::close,
             "Release the bus's internal resources. Idempotent. "
             "The underlying PluginChain branches are not closed.")
        .def("__enter__", &PluginBus::enter, nb::rv_policy::reference)
        .def("__exit__", [](PluginBus& self, const nb::args&) {
            self.close();
        });

    // PluginGraph: general-DAG executor with input/output/mix built-ins.
    static PyType_Slot plugin_graph_slots[] = {
        { Py_tp_traverse, (void*) PluginGraph::tp_traverse },
        { Py_tp_clear,    (void*) PluginGraph::tp_clear },
        { 0, nullptr }
    };

    nb::class_<PluginGraph>(m, "PluginGraph", nb::type_slots(plugin_graph_slots))
        .def(nb::init<int, double>(),
             nb::arg("max_block_size"),
             nb::arg("sample_rate"),
             "Create a general-DAG graph executor. After adding plugin/"
             "input/output/mix nodes and connecting them, call compile() "
             "before render_block(). max_block_size is the largest "
             "frame count accepted by render_block; sample_rate is the "
             "rate every plugin node must have been opened at.")
        .def("add_plugin", &PluginGraph::add_plugin,
             nb::arg("plugin"),
             "Add a plugin node. The graph keeps a reference to the "
             "Plugin so it cannot be garbage-collected while the graph "
             "is alive. Returns the new node id.")
        .def("add_input", &PluginGraph::add_input,
             nb::arg("channels"),
             "Add an input node producing `channels` channels from a "
             "caller-supplied buffer at render time. Returns node id.")
        .def("add_output", &PluginGraph::add_output,
             nb::arg("channels"),
             "Add an output node consuming `channels` channels into a "
             "caller-supplied buffer at render time. Returns node id.")
        .def("add_mix", &PluginGraph::add_mix,
             nb::arg("num_inputs"), nb::arg("channels"),
             "Add a mix node summing `num_inputs` inputs (each "
             "`channels` channels, gain 1.0 by default) into one "
             "`channels`-channel output. Returns node id.")
        .def("add_pick_channel", &PluginGraph::add_pick_channel,
             nb::arg("in_channels"), nb::arg("channel_index"),
             "Add a pick-channel node: takes an in_channels signal "
             "and outputs the single channel at channel_index. "
             "Returns node id.")
        .def("add_merge_channels", &PluginGraph::add_merge_channels,
             nb::arg("out_channels"),
             "Add a merge-channels node: takes out_channels separate "
             "1-channel inputs (one per port) and interleaves them "
             "into one out_channels output signal. Returns node id.")
        .def("add_delay", &PluginGraph::add_delay,
             nb::arg("channels"), nb::arg("samples"),
             "Add a delay node: output is the input `samples` samples "
             "earlier. A delay of at least max_block_size samples may "
             "close a cycle (a feedback loop). Non-finite and tiny "
             "(< 1e-30) input samples are stored as 0. Returns node id.")
        .def("add_signal", &PluginGraph::add_signal,
             nb::arg("channels"), nb::arg("type") = "sine",
             nb::arg("level_db") = -12.0, nb::arg("freq") = 1000.0,
             nb::arg("f0") = 20.0, nb::arg("f1") = 20000.0,
             nb::arg("length_seconds") = 10.0,
             nb::arg("repeat_seconds") = 0.0, nb::arg("seed") = 1,
             "Add a test-signal source with no inputs. type: 'sine' "
             "(freq), 'noise' (seed; uniform white), 'sweep' (f0 -> f1 "
             "exponential over length_seconds, then silence) or "
             "'impulse'. level_db is the peak level (<= 0 dBFS). "
             "repeat_seconds > 0 restarts the signal periodically. All "
             "channels are identical. Returns node id.")
        .def("add_midi_processor", &PluginGraph::add_midi_processor,
             nb::arg("params"),
             "Add a MIDI processor node. params is a dict with key "
             "'op' (0=filter, 1=transpose, 2=velocity_curve, "
             "3=channel_map, 4=cc_map) plus op-specific fields: "
             "min_note/max_note/channel_mask (filter), "
             "transpose_semitones (transpose), velocity_gamma "
             "(velocity_curve), channel_map (16 ints, -1 drops; "
             "channel_map), src_cc/dst_cc/out_min/out_max (cc_map). "
             "Defaults are pass-through identities for fields you omit.")
        .def("set_midi_processor_params",
             &PluginGraph::set_midi_processor_params,
             nb::arg("node_id"), nb::arg("params"),
             "Update the params on an existing MIDI processor node. "
             "Same dict shape as add_midi_processor.")
        .def("add_midi_merge", &PluginGraph::add_midi_merge,
             nb::arg("num_inputs"),
             "Add a MIDI merge node with num_inputs MIDI input "
             "ports. Connect each port via connect_midi_port. "
             "Returns node id.")
        .def("connect_midi_port", &PluginGraph::connect_midi_port,
             nb::arg("src"), nb::arg("dst"), nb::arg("dst_port"),
             "Connect a MIDI edge to a specific dst_port (required "
             "for MIDI_MERGE; other dst kinds accept only port 0).")
        .def("add_midi_input", &PluginGraph::add_midi_input,
             "Add a MIDI input node. Caller stages events per block "
             "via set_midi_input_events. Returns node id.")
        .def("add_midi_output", &PluginGraph::add_midi_output,
             "Add a MIDI output node. Drain via "
             "get_midi_output_events after render_block. Returns node id.")
        .def("connect", &PluginGraph::connect,
             nb::arg("src"), nb::arg("dst"), nb::arg("dst_port") = 0,
             "Connect src.out -> dst.in[dst_port]. dst_port is 0 "
             "except for mix nodes, where it selects one of "
             "num_inputs slots. Channel counts must match. Fan-out "
             "from a source is allowed; fan-in requires a mix node.")
        .def("node_time", &PluginGraph::node_time, nb::arg("node"),
             "(seconds spent processing the node, frames rendered), both "
             "since compile. Their ratio over an interval is the node's "
             "share of the real-time budget.")
        .def("set_node_bypass", &PluginGraph::set_node_bypass,
             nb::arg("node"), nb::arg("bypass"),
             "Bypass a plugin node: audio and MIDI pass through and it adds "
             "no latency. Call before compile.")
        .def("set_mix_gain", &PluginGraph::set_mix_gain,
             nb::arg("mix_node"), nb::arg("input_index"), nb::arg("gain"),
             "Set the per-input gain (linear, default 1.0) on a mix "
             "node. Callable before or after compile.")
        .def("connect_midi", &PluginGraph::connect_midi,
             nb::arg("src"), nb::arg("dst"),
             "Connect a MIDI edge. src must be a MIDI_INPUT node or a "
             "plugin with produces_midi=1; dst must be a MIDI_OUTPUT "
             "node or a plugin with accepts_midi=1. One MIDI edge per "
             "dst; fan-out from a source is allowed.")
        .def("set_midi_input_events", &PluginGraph::set_midi_input_events,
             nb::arg("node_id"), nb::arg("events"),
             "Stage MIDI events on a MIDI_INPUT node for the next "
             "render_block. Each event is a "
             "(sample_offset, status, data1, data2) tuple. Cleared "
             "after render_block.")
        .def("set_node_midi", &PluginGraph::set_node_midi,
             nb::arg("node_id"), nb::arg("events"),
             "Stage MIDI events directly on a plugin node for the next "
             "render_block, without a MIDI_INPUT node or a MIDI edge. "
             "Same event tuple shape as set_midi_input_events. If the "
             "node has an incoming MIDI edge, that edge wins and these "
             "events are ignored for the block.")
        .def("get_midi_output_events", &PluginGraph::get_midi_output_events,
             nb::arg("node_id"),
             "Drain MIDI events that flowed into a MIDI_OUTPUT node "
             "during the most recent render_block. Returns a list of "
             "(sample_offset, status, data1, data2) tuples, and "
             "(sample_offset, bytes) for SysEx. Call it before staging the "
             "next block: staging starts a new SysEx pool.")
        .def("compile", &PluginGraph::compile,
             "Validate topology, build the schedule, and allocate the "
             "per-node buffer pool. After compile, no further add_* / "
             "connect calls are permitted.")
        .def("render_block", &PluginGraph::render_block,
             nb::arg("inputs"), nb::arg("outputs"), nb::arg("nframes"),
             "Render one block. inputs is a list of float32 arrays "
             "shape (channels, nframes), one per input node in the "
             "order add_input was called; outputs is the same for "
             "output nodes. nframes must be <= max_block_size.")
        .def("set_node_automation", &PluginGraph::set_node_automation,
             nb::arg("node_id"), nb::arg("changes"),
             "Stage sample-accurate parameter automation for a plugin "
             "node. `changes` is a list of "
             "(sample_offset, param_index, value) tuples. Cleared "
             "after the next render_block call.")
        .def_prop_ro("num_nodes",        &PluginGraph::num_nodes)
        .def_prop_ro("num_input_nodes",  &PluginGraph::num_input_nodes)
        .def_prop_ro("num_output_nodes", &PluginGraph::num_output_nodes)
        .def_prop_ro("is_compiled",      &PluginGraph::is_compiled)
        .def("close", &PluginGraph::close,
             "Release the graph's internal resources. Idempotent. "
             "Plugin nodes are not closed.")
        .def("__enter__", &PluginGraph::enter, nb::rv_policy::reference)
        .def("__exit__", [](PluginGraph& self, const nb::args&) {
            self.close();
        });

    // AudioDevice class for real-time playback
    static PyType_Slot audio_device_slots[] = {
        { Py_tp_traverse, (void*) AudioDevice::tp_traverse },
        { Py_tp_clear,    (void*) AudioDevice::tp_clear },
        { 0, nullptr }
    };

    nb::class_<AudioDevice>(m, "AudioDevice", nb::type_slots(audio_device_slots))
        .def("__init__",
             [](AudioDevice* self, Plugin& plugin, double sample_rate,
                int buffer_frames, int output_channels, int midi_input_port,
                int midi_output_port, bool capture, int playback_device_index,
                int capture_device_index) {
                 new (self) AudioDevice(plugin, sample_rate, buffer_frames,
                                        output_channels, midi_input_port,
                                        midi_output_port, capture,
                                        playback_device_index,
                                        capture_device_index);
                 // Holds the plugin alive, and does so where tp_traverse can
                 // see it. This replaces nb::keep_alive<1, 2>.
                 self->set_owner(nb::find(&plugin));
             },
             nb::arg("plugin"),
             nb::arg("sample_rate") = 0.0,
             nb::arg("buffer_frames") = 0,
             nb::arg("output_channels") = 0,
             nb::arg("midi_input_port") = -1,
             nb::arg("midi_output_port") = -1,
             nb::arg("capture") = false,
             nb::arg("playback_device_index") = -1,
             nb::arg("capture_device_index") = -1,
             "Open an audio device for real-time playback with a single plugin. "
             "sample_rate=0 uses device default. "
             "buffer_frames=0 uses auto (~256-512). "
             "output_channels=0 uses plugin's output channels. "
             "midi_input_port=-1 means no MIDI input. "
             "midi_output_port=-1 means no MIDI output. "
             "capture=True enables duplex mode (system audio input through plugin). "
             "playback_device_index=-1 uses the system default output device; "
             "pass an index from audio_get_playback_devices() to select a specific one. "
             "capture_device_index=-1 uses the system default input device (only consulted when capture=True); "
             "pass an index from audio_get_capture_devices() to select a specific one.")
        .def("__init__",
             [](AudioDevice* self, PluginChain& chain, double sample_rate,
                int buffer_frames, int output_channels, int midi_input_port,
                int midi_output_port, bool capture, int playback_device_index,
                int capture_device_index) {
                 new (self) AudioDevice(chain, sample_rate, buffer_frames,
                                        output_channels, midi_input_port,
                                        midi_output_port, capture,
                                        playback_device_index,
                                        capture_device_index);
                 self->set_owner(nb::find(&chain));
             },
             nb::arg("chain"),
             nb::arg("sample_rate") = 0.0,
             nb::arg("buffer_frames") = 0,
             nb::arg("output_channels") = 0,
             nb::arg("midi_input_port") = -1,
             nb::arg("midi_output_port") = -1,
             nb::arg("capture") = false,
             nb::arg("playback_device_index") = -1,
             nb::arg("capture_device_index") = -1,
             "Open an audio device for real-time playback with a plugin chain. "
             "sample_rate=0 uses device default. "
             "buffer_frames=0 uses auto (~256-512). "
             "output_channels=0 uses chain's output channels. "
             "midi_input_port=-1 means no MIDI input. "
             "midi_output_port=-1 means no MIDI output. "
             "capture=True enables duplex mode (system audio input through chain). "
             "playback_device_index / capture_device_index: see single-plugin constructor.")

        .def("start", &AudioDevice::start,
             "Start audio playback")
        .def("stop", &AudioDevice::stop,
             "Stop audio playback")

        .def_prop_ro("is_playing", &AudioDevice::is_playing,
                     "True if audio is currently playing")
        .def_prop_ro("sample_rate", &AudioDevice::get_sample_rate,
                     "Actual sample rate (may differ from requested)")
        .def_prop_ro("buffer_frames", &AudioDevice::get_buffer_frames,
                     "Actual buffer size in frames")
        .def_prop_ro("channels", &AudioDevice::get_channels,
                     "Number of output channels")

        // MIDI
        .def("connect_midi_input", &AudioDevice::connect_midi_input,
             nb::arg("port_index"),
             "Connect to a MIDI input port")
        .def("connect_midi_output", &AudioDevice::connect_midi_output,
             nb::arg("port_index"),
             "Connect to a MIDI output port")
        .def("disconnect_midi_input", &AudioDevice::disconnect_midi_input,
             "Disconnect MIDI input")
        .def("disconnect_midi_output", &AudioDevice::disconnect_midi_output,
             "Disconnect MIDI output")
        .def_prop_ro("midi_input_port", &AudioDevice::get_midi_input_port,
                     "Connected MIDI input port index (-1 if not connected or virtual)")
        .def_prop_ro("midi_output_port", &AudioDevice::get_midi_output_port,
                     "Connected MIDI output port index (-1 if not connected or virtual)")

        // Virtual MIDI ports
        .def("create_virtual_midi_input", &AudioDevice::create_virtual_midi_input,
             nb::arg("port_name"),
             "Create a virtual MIDI input port that other applications can send MIDI to")
        .def("create_virtual_midi_output", &AudioDevice::create_virtual_midi_output,
             nb::arg("port_name"),
             "Create a virtual MIDI output port that other applications can receive MIDI from")
        .def_prop_ro("is_midi_input_virtual", &AudioDevice::is_midi_input_virtual,
                     "True if MIDI input is a virtual port")
        .def_prop_ro("is_midi_output_virtual", &AudioDevice::is_midi_output_virtual,
                     "True if MIDI output is a virtual port")

        // Programmatic MIDI
        .def("send_midi", &AudioDevice::send_midi,
             nb::arg("status"), nb::arg("data1"), nb::arg("data2"),
             "Send a MIDI event to the plugin (e.g., send_midi(0x90, 60, 100) for note on). "
             "Call from a single thread: the events go through a lock-free "
             "single-producer queue (separate from the one the MIDI input port "
             "feeds, so the two do not interfere). Raises if that queue is full.")
        .def("send_sysex", &AudioDevice::send_sysex, nb::arg("data"),
             "Send a SysEx message to the plugin: the complete message, 0xF0 "
             "through 0xF7. Same single-thread rule as send_midi, on a queue of "
             "its own. Raises if that queue is full.")

        // Host playhead
        .def("set_transport_enabled", &AudioDevice::set_transport_enabled,
             nb::arg("enabled"),
             "Enable the host playhead. Off by default, in which case the "
             "plugin is told there is no transport -- which is what the live "
             "device did before this existed, so a tempo-synced delay or "
             "arpeggiator ran at its own default with the playhead pinned at "
             "sample 0.")
        .def_prop_ro("transport_enabled", &AudioDevice::transport_enabled,
                     "True if the host playhead is enabled.")
        .def("transport_play", &AudioDevice::transport_play,
             "Start the playhead. Takes effect at the next audio block.")
        .def("transport_stop", &AudioDevice::transport_stop,
             "Stop the playhead, holding its position.")
        .def("transport_set_bpm", &AudioDevice::transport_set_bpm,
             nb::arg("bpm"), "Set the tempo in beats per minute.")
        .def("transport_set_time_sig", &AudioDevice::transport_set_time_sig,
             nb::arg("numerator"), nb::arg("denominator"),
             "Set the time signature, e.g. (4, 4).")
        .def("transport_set_position", &AudioDevice::transport_set_position,
             nb::arg("position_samples"),
             "Move the playhead, in samples from the start.")
        .def("transport_set_loop", &AudioDevice::transport_set_loop,
             nb::arg("enabled"), nb::arg("start_samples") = 0,
             nb::arg("end_samples") = 0,
             "Set loop points in samples. When enabled, end must exceed start.")
        .def("transport_set_recording", &AudioDevice::transport_set_recording,
             nb::arg("recording"),
             "Set the recording flag passed to the plugin. minihost records "
             "nothing itself; this only tells the plugin what the host is "
             "doing.")
        .def_prop_ro("transport", &AudioDevice::transport,
             "The current playhead as a dict, or None if transport is "
             "disabled or no block has been rendered yet.\n\n"
             "The audio thread publishes a snapshot each block and this reads "
             "the most recent. Rotating buffers make a torn read require the "
             "reader to be descheduled across several audio callbacks mid-"
             "copy; that is a bound, not a proof of atomicity.")

        // Native OSC parameter input
        .def("connect_osc", &AudioDevice::connect_osc,
             nb::arg("port") = 0,
             "Listen for OSC on a UDP port and drive parameters directly, with "
             "no Python in the path.\n\n"
             "Recognised addresses, each taking one float in 0..1:\n"
             "  /mh/param/<index>          parameter <index>\n"
             "  /mh/<slot>/param/<index>   parameter <index> of chain slot <slot>\n"
             "Anything else is ignored.\n\n"
             "Only numeric addressing: resolving a parameter name would mean a "
             "name table and a lock on the socket thread. Bind names to indices "
             "up front and send numerically, or use OscServer and route in "
             "Python if you want name handling per message.\n\n"
             "Prefer this to OscServer + send_param_control when the traffic is "
             "parameter automation: it takes neither a lock nor the GIL, where a "
             "Python callback pays a GIL acquisition per message.\n\n"
             "port=0 lets the OS choose; read it back from osc_port.")
        .def("set_slot_name", &AudioDevice::set_slot_name,
             nb::arg("slot_index"), nb::arg("name").none(),
             "Give a chain slot a stable name for OSC addressing, so "
             "/mh/<name>/param/<index> reaches it.\n\n"
             "The numeric form addresses a slot by its position, which is only "
             "stable while the chain is built the same way. A layout generated "
             "for [synth, reverb, limiter] and saved to a file keeps working "
             "until the script that builds the chain is edited -- swap two "
             "entries and every address silently points at a different plugin. "
             "A name attached by the caller survives that, because it is "
             "attached to the plugin rather than to a position.\n\n"
             "Names are alphanumeric and start with a letter, which is what "
             "keeps them distinct from the numeric form. Pass None to clear "
             "one. Must be called before connect_osc: the table is read by the "
             "OSC socket thread and is never written while that thread exists, "
             "which is what makes it lock-free rather than merely usually "
             "fine.")
        .def("slot_name", &AudioDevice::slot_name,
             nb::arg("slot_index"),
             "The name given to a chain slot, or None.")
        .def("disconnect_osc", &AudioDevice::disconnect_osc,
             "Stop listening for OSC. Blocks until the socket thread has stopped.")
        .def_prop_ro("osc_port", &AudioDevice::osc_port,
             "The UDP port OSC is bound to, or -1 if not connected.")

        // Programmatic parameter automation
        .def("send_param", &AudioDevice::send_param,
             nb::arg("param_index"), nb::arg("value"), nb::arg("plugin_index") = 0,
             "Queue a parameter change, applied by the audio thread at the start "
             "of the next block. value is normalized 0..1. plugin_index selects "
             "the chain slot on a device opened with a PluginChain; leave it 0 "
             "for a single plugin. "
             "Prefer this to Plugin.set_param while a device is running: set_param "
             "takes the plugin's state mutex and writes the parameter underneath a "
             "running processBlock, so the change lands at an undefined point. "
             "Call from a single thread -- the changes go through a lock-free "
             "single-producer queue (separate from the control-surface one). "
             "Raises if that queue is full.")
        .def("send_param_control", &AudioDevice::send_param_control,
             nb::arg("param_index"), nb::arg("value"), nb::arg("plugin_index") = 0,
             "As send_param, but writes the queue reserved for control-surface "
             "input -- a MidiIn callback or an OSC thread -- so a surface and "
             "application code are not two producers on one queue. This is what "
             "MidiMapper uses when bound to a device.")

        // Audio input for effect processing (lock-free ring buffer)
        .def("enable_input", &AudioDevice::enable_input,
             nb::arg("capacity_frames") = 0,
             "Enable audio input for effect processing via a lock-free ring buffer. "
             "Use write_input() to push audio data. capacity_frames=0 uses ~0.5s default.")
        .def("disable_input", &AudioDevice::disable_input,
             "Disable audio input and revert to silence")
        .def("write_input", &AudioDevice::write_input,
             nb::arg("data"),
             "Write audio frames into the input ring buffer. "
             "data: numpy array of shape (channels, frames), dtype float32. "
             "Returns number of frames actually written (may be less if buffer is full). "
             "Thread-safe, can be called while playing.")
        .def_prop_ro("input_available", &AudioDevice::input_available,
             "Number of audio frames available in the input ring buffer")

        // Context manager support
        .def("__enter__", &AudioDevice::enter, nb::rv_policy::reference)
        .def("__exit__", [](AudioDevice& self, const nb::args&) {
            self.stop();
        });

    // MidiIn class for standalone MIDI input monitoring
    nb::class_<MidiIn>(m, "MidiIn", nb::type_slots(midi_in_slots))
        .def_static("open", &MidiIn::open,
             nb::arg("port_index"), nb::arg("callback"),
             nb::rv_policy::take_ownership,
             "Open a MIDI input port. callback receives bytes for each message.")
        .def_static("open_virtual", &MidiIn::open_virtual,
             nb::arg("name"), nb::arg("callback"),
             nb::rv_policy::take_ownership,
             "Open a virtual MIDI input port. callback receives bytes for each message.")
        .def("close", &MidiIn::close,
             "Close the MIDI input")
        .def("__enter__", &MidiIn::enter, nb::rv_policy::reference)
        .def("__exit__", [](MidiIn& self, const nb::args&) {
            self.close();
        });

    m.def("osc_address_matches",
          [](const std::string& pattern, const std::string& address) {
              return mh_osc_address_matches(pattern.c_str(), address.c_str()) != 0;
          },
          nb::arg("pattern"), nb::arg("address"),
          "Does an OSC address pattern match a concrete address?\n\n"
          "Senders may address with wildcards (?, *, [a-z], {a,b}), so a "
          "receiver holding concrete addresses has to match rather than look "
          "up. This delegates to JUCE's own OSCAddressPattern, so both ends of "
          "a connection agree by construction rather than by two "
          "implementations of the spec happening to concur.");

    m.def("osc_is_valid_address",
          [](const std::string& address) {
              return mh_osc_is_valid_address(address.c_str()) != 0;
          },
          nb::arg("address"),
          "Is this a valid OSC address pattern? Exposed because the failure it "
          "prevents is silent: a control bound to an address the host will not "
          "accept simply never arrives, with nothing logged at either end.");

    nb::class_<OscServer>(m, "OscServer", nb::type_slots(osc_server_slots))
        .def_static("open", &OscServer::open,
             nb::arg("port"), nb::arg("callback"),
             nb::rv_policy::take_ownership,
             "Listen for OSC on a UDP port. callback(address, args) is called "
             "for each incoming message, where address is the OSC address "
             "pattern and args is a list of floats.\n\n"
             "Pass port=0 to let the OS choose a free port and read it back "
             "from the .port property.\n\n"
             "The callback runs on the OSC socket thread, which is the only "
             "reader, so it must return quickly or incoming messages are lost. "
             "Push to a queue rather than working in it. To drive plugin "
             "parameters, call AudioDevice.send_param_control from here: it is "
             "lock-free and applies the value at the next block boundary.\n\n"
             "Argument types: float32 arrives as itself and int32 is "
             "converted; any other OSC type (string, blob) is reported as 0.0 "
             "rather than dropped, so positions stay aligned with what the "
             "sender wrote.")
        .def_prop_ro("format_errors", &OscServer::format_errors,
                     "Packets dropped because they could not be parsed, "
                     "including OSC type tags JUCE does not support (d, T, F, h).")
        .def_prop_ro("port", &OscServer::port,
             "The UDP port actually bound. Meaningful after opening on port 0.")
        .def("close", &OscServer::close,
             "Stop listening. Blocks until the socket thread has stopped, so "
             "the callback is not running when this returns.")
        .def("__enter__", &OscServer::enter, nb::rv_policy::reference)
        .def("__exit__", [](OscServer& self, const nb::args&) {
            self.close();
        });

    nb::class_<OscClient>(m, "OscClient")
        .def(nb::init<const std::string&, int>(),
             nb::arg("host"), nb::arg("port"),
             "Open an OSC sender aimed at host:port.\n\n"
             "UDP has no connection, so this fails only on a hostname that "
             "will not resolve. Messages sent to a host that is not listening "
             "are discarded by the network with no error -- that is the "
             "protocol, not a limitation of this wrapper.")
        .def("send", &OscClient::send,
             nb::arg("address"), nb::arg("value") = nb::none(),
             "Send one OSC message.\n\n"
             "value may be a float, an int, a bool (sent as int), a str, a "
             "sequence of floats, or None for a message with no arguments "
             "(a trigger such as /mh/transport/play). Raises if the address "
             "is not a valid OSC pattern.")
        .def("close", &OscClient::close, "Close the sender")
        .def("__enter__", &OscClient::enter, nb::rv_policy::reference)
        .def("__exit__", [](OscClient& self, const nb::args&) {
            self.close();
        });

    // MidiFile class for MIDI file read/write
    nb::class_<MidiFile>(m, "MidiFile")
        .def(nb::init<>(),
             "Create a new empty MIDI file")

        // File I/O
        .def("load", &MidiFile::load,
             nb::arg("path"),
             "Load a MIDI file. Returns True on success.")
        .def("save", &MidiFile::save,
             nb::arg("path"),
             "Save to a MIDI file. Returns True on success.")

        // Properties
        .def_prop_ro("num_tracks", &MidiFile::num_tracks,
                     "Number of tracks")
        .def_prop_rw("ticks_per_quarter", &MidiFile::ticks_per_quarter, &MidiFile::set_ticks_per_quarter,
                     "Ticks per quarter note (resolution)")
        .def_prop_ro("duration_seconds", &MidiFile::duration_seconds,
                     "Total duration in seconds")

        // Track management
        .def("add_track", &MidiFile::add_track,
             "Add a new track. Returns the track index.")

        // Adding events
        .def("add_tempo", &MidiFile::add_tempo,
             nb::arg("track"), nb::arg("tick"), nb::arg("bpm"),
             "Add a tempo change event")
        .def("add_note_on", &MidiFile::add_note_on,
             nb::arg("track"), nb::arg("tick"), nb::arg("channel"), nb::arg("pitch"), nb::arg("velocity"),
             "Add a note on event")
        .def("add_note_off", &MidiFile::add_note_off,
             nb::arg("track"), nb::arg("tick"), nb::arg("channel"), nb::arg("pitch"), nb::arg("velocity") = 0,
             "Add a note off event")
        .def("add_control_change", &MidiFile::add_control_change,
             nb::arg("track"), nb::arg("tick"), nb::arg("channel"), nb::arg("controller"), nb::arg("value"),
             "Add a control change (CC) event")
        .def("add_program_change", &MidiFile::add_program_change,
             nb::arg("track"), nb::arg("tick"), nb::arg("channel"), nb::arg("program"),
             "Add a program change event")
        .def("add_pitch_bend", &MidiFile::add_pitch_bend,
             nb::arg("track"), nb::arg("tick"), nb::arg("channel"), nb::arg("value"),
             "Add a pitch bend event (value: 0-16383, center=8192)")
        .def("add_sysex", &MidiFile::add_sysex,
             nb::arg("track"), nb::arg("tick"), nb::arg("data"),
             "Add a SysEx message; data is the complete message, 0xF0 through 0xF7")

        // Reading events
        .def("get_events", &MidiFile::get_events,
             nb::arg("track"),
             "Get all events from a track as a list of dicts")

        // Track format conversion
        .def("make_absolute_ticks", &MidiFile::make_absolute_ticks,
             "Convert all events to absolute tick times")
        .def("make_delta_ticks", &MidiFile::make_delta_ticks,
             "Convert all events to delta tick times")
        .def("join_tracks", &MidiFile::join_tracks,
             "Merge all tracks into track 0 (Type 0 format)")
        .def("split_tracks", &MidiFile::split_tracks,
             "Split by channel into separate tracks (Type 1 format)");

    // Audio file I/O functions
    m.def("audio_read", [](const std::string& path) {
        check_path(path);
        char err[1024] = {0};
        MH_AudioData* data = nullptr;
        MhAudioBuffer* buf = nullptr;
        unsigned int channels = 0, frames = 0, sample_rate = 0;
        {
            // Decode and de-interleave without the GIL -- all native, and the
            // decode is disk-bound. Only the cast back to Python needs it.
            nb::gil_scoped_release nogil;
            data = mh_audio_read(path.c_str(), err, sizeof(err));
            if (data) {
                channels = data->channels;
                frames = data->frames;
                sample_rate = data->sample_rate;
                // De-interleave directly into a fresh AudioBuffer. Avoids the
                // numpy detour: this binding does not require numpy at all.
                if (channels > (unsigned) INT_MAX || frames > (unsigned) INT_MAX) {
                    std::snprintf(err, sizeof(err),
                                  "%s: %u frames exceeds the %d a buffer can hold",
                                  path.c_str(), frames, INT_MAX);
                } else {
                    buf = new MhAudioBuffer((int)channels, (int)frames);
                    interleaved_to_planar(data->data, buf->data(), channels, frames);
                }
                mh_audio_data_free(data);
            }
        }
        if (!buf) {
            throw std::runtime_error(std::string(err));
        }

        return nb::make_tuple(
            nb::cast(buf, nb::rv_policy::take_ownership),
            sample_rate);
    }, nb::arg("path"),
       "Read an audio file. Returns (AudioBuffer, sample_rate) where "
       "the AudioBuffer has shape (channels, frames).");

    m.def("audio_write", [](const std::string& path,
                            nb::ndarray<const float, nb::shape<-1, -1>, nb::c_contig, nb::device::cpu> data,
                            unsigned int sample_rate,
                            int bit_depth,
                            nb::object bwf) {
        check_path(path);
        size_t channels = (size_t) checked_dim(data.shape(0));
        size_t frames = (size_t) checked_dim(data.shape(1));

        // Interleave planar numpy data for the C API
        std::vector<float> interleaved(channels * frames);
        planar_to_interleaved(data.data(), interleaved.data(), channels, frames);

        char err[1024] = {0};
        int ok;
        // The encode touches no Python objects; holding the GIL through it
        // stalled every other thread for the length of the write.
        if (bwf.is_none()) {
            nb::gil_scoped_release nogil;
            ok = mh_audio_write(path.c_str(), interleaved.data(),
                                (unsigned int)channels, (unsigned int)frames,
                                sample_rate, bit_depth, err, sizeof(err));
        } else {
            // Checked key by key: a wrong type used to surface as a bare
            // std::bad_cast, and a misspelled key was silently ignored.
            if (!PyDict_Check(bwf.ptr()))
                throw nb::type_error("bwf must be a dict");
            nb::dict d = nb::borrow<nb::dict>(bwf);
            static const char* const kKeys[] = {
                "description", "originator", "originator_reference",
                "origination_date", "origination_time", "time_reference"};
            for (auto item : d) {
                const std::string k = nb::str(item.first).c_str();
                if (std::find(std::begin(kKeys), std::end(kKeys), k) == std::end(kKeys))
                    throw nb::value_error(("unknown bwf key: " + k).c_str());
            }
            auto get_str = [&](const char* key) -> std::string {
                if (!d.contains(key)) return std::string();
                std::string v;
                if (!nb::try_cast<std::string>(d[key], v))
                    throw nb::type_error((std::string("bwf['") + key + "'] must be a str").c_str());
                return v;
            };
            // Keep the backing strings alive for the duration of the C call;
            // MH_BwfMetadata holds borrowed const char* pointers.
            std::string desc    = get_str("description");
            std::string orig    = get_str("originator");
            std::string origref = get_str("originator_reference");
            std::string date    = get_str("origination_date");
            std::string time    = get_str("origination_time");
            unsigned long long tref = 0;
            if (d.contains("time_reference")) {
                nb::handle v = d["time_reference"];
                if (PyBool_Check(v.ptr()) || !PyLong_Check(v.ptr())
                    || !nb::try_cast<unsigned long long>(v, tref))
                    throw nb::value_error(
                        "bwf['time_reference'] must be an int in [0, 2**64)");
            }
            MH_BwfMetadata meta;
            meta.description          = desc.empty()    ? nullptr : desc.c_str();
            meta.originator           = orig.empty()    ? nullptr : orig.c_str();
            meta.originator_reference = origref.empty() ? nullptr : origref.c_str();
            meta.origination_date     = date.empty()    ? nullptr : date.c_str();
            meta.origination_time     = time.empty()    ? nullptr : time.c_str();
            meta.time_reference       = tref;
            nb::gil_scoped_release nogil;
            ok = mh_audio_write_bwf(path.c_str(), interleaved.data(),
                                    (unsigned int)channels, (unsigned int)frames,
                                    sample_rate, bit_depth, &meta,
                                    err, sizeof(err));
        }
        if (!ok) {
            throw std::runtime_error(std::string(err));
        }
    }, nb::arg("path"), nb::arg("data"), nb::arg("sample_rate"),
       nb::arg("bit_depth") = 24, nb::arg("bwf") = nb::none(),
       "Write audio data to a WAV or FLAC file. Data shape: (channels, "
       "frames). Pass bwf=dict(...) to embed Broadcast Wave (bext) metadata "
       "(WAV only); recognized keys: description, originator, "
       "originator_reference, origination_date ('yyyy-mm-dd'), "
       "origination_time ('hh:mm:ss'), time_reference (int samples since "
       "midnight).");

    m.def("audio_resample", [](
                nb::ndarray<const float, nb::shape<-1, -1>, nb::c_contig, nb::device::cpu> data,
                unsigned int sample_rate_in,
                unsigned int sample_rate_out,
                int quality) {
        size_t channels = (size_t) checked_dim(data.shape(0));
        size_t frames_in = (size_t) checked_dim(data.shape(1));
        // Reject before resampling rather than after: the result must fit an
        // int-indexed buffer.
        if (sample_rate_in > 0
            && (double) frames_in * sample_rate_out / sample_rate_in > (double) INT_MAX)
            throw std::runtime_error(
                "resampled length exceeds the maximum output length "
                "(INT_MAX frames per buffer)");

        // Accept any 2D float32 c-contiguous buffer-protocol producer
        // (numpy ndarray, AudioBuffer via DLPack, memoryview, ...).
        // Interleave for the resampler.
        std::vector<float> interleaved(channels * frames_in);
        planar_to_interleaved(data.data(), interleaved.data(), channels, frames_in);

        char err[1024] = {0};
        MhAudioBuffer* buf = nullptr;
        {
            nb::gil_scoped_release nogil;
            MH_AudioData* result = mh_audio_resample_ex(
                interleaved.data(),
                static_cast<unsigned int>(channels),
                static_cast<unsigned int>(frames_in),
                sample_rate_in, sample_rate_out,
                static_cast<MH_ResampleQuality>(quality),
                err, sizeof(err));
            if (result) {
                // De-interleave directly into a fresh AudioBuffer. No numpy required.
                if (result->frames <= (unsigned) INT_MAX) {
                    buf = new MhAudioBuffer((int)result->channels, (int)result->frames);
                    interleaved_to_planar(result->data, buf->data(),
                                          result->channels, result->frames);
                } else {
                    std::snprintf(err, sizeof(err),
                                  "resampled length exceeds the maximum output length "
                                  "(INT_MAX frames per buffer)");
                }
                mh_audio_data_free(result);
            }
        }
        if (!buf) {
            throw std::runtime_error(std::string(err));
        }

        return nb::cast(buf, nb::rv_policy::take_ownership);
    }, nb::arg("data"), nb::arg("sample_rate_in"), nb::arg("sample_rate_out"),
       nb::arg("quality") = 0,
       "Resample audio data. Input: any 2D float32 c-contiguous buffer-protocol "
       "producer (AudioBuffer / numpy ndarray / ...). Returns an AudioBuffer at "
       "sample_rate_out. quality: 0 best, 1 medium, 2 fastest (libsamplerate sinc).");

    m.def("audio_get_file_info", [](const std::string& path) {
        check_path(path);
        char err[1024] = {0};
        MH_AudioFileInfo info;
        int ok = mh_audio_get_file_info(path.c_str(), &info, err, sizeof(err));
        if (!ok) {
            throw std::runtime_error(std::string(err));
        }

        nb::dict result;
        result["channels"] = info.channels;
        result["sample_rate"] = info.sample_rate;
        result["frames"] = info.frames;
        result["duration"] = info.duration;
        return result;
    }, nb::arg("path"),
       "Get audio file metadata without decoding.");
}
