// minihost.cpp
#include "minihost.h"
#include "transport_seqlock.h"

#include <juce_core/juce_core.h>
#include <juce_audio_basics/juce_audio_basics.h>
#ifdef MINIHOST_HEADLESS
 #include <juce_audio_processors_headless/juce_audio_processors_headless.h>
 using VST3Format = juce::VST3PluginFormatHeadless;
 #if JUCE_MAC
  using AUFormat = juce::AudioUnitPluginFormatHeadless;
 #endif
 #if JUCE_PLUGINHOST_LV2
  using LV2Format = juce::LV2PluginFormatHeadless;
 #endif
#else
 #include <juce_audio_processors/juce_audio_processors.h>
 using VST3Format = juce::VST3PluginFormat;
 #if JUCE_MAC
  using AUFormat = juce::AudioUnitPluginFormat;
 #endif
 #if JUCE_PLUGINHOST_LV2
  using LV2Format = juce::LV2PluginFormat;
 #endif
#endif
#include <juce_events/juce_events.h>
#include <atomic>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>

#include "minihost_clap.h"
#include "minihost_diag.h"
#if defined(__APPLE__)
#include <pthread.h>
#endif
#include <type_traits>
#include <vector>

using namespace juce;

// ---------------------------------------------------------------------------
// Dedicated JUCE plugin thread.
//
// JUCE VST3/AU plugin instances are thread-affine: construction, destruction,
// and control-plane queries (parameter text, state, program names, ...) must
// all run on one consistent thread. In a headless Python host there is no
// natural message thread, and loading/using a plugin across threads (e.g.
// open_async) deadlocks.
//
// This singleton owns one persistent background thread that becomes the JUCE
// message thread and executes every thread-affine plugin operation. Callers on
// any thread push a task + promise onto a plain mutex-protected queue and
// block until it runs -- they never touch JUCE's own marshaling
// (callFunctionOnMessageThread / posted CallbackMessage both proved unreliable
// on macOS). The real-time process*() path is deliberately NOT marshaled.
//
// The thread is created lazily on the first plugin load (see createPluginWithFm),
// not at import, so a process that never loads a plugin does no JUCE init --
// this keeps headless environments (e.g. a Linux CI container with no display)
// from ever touching JUCE. Enabled by default; set MINIHOST_MESSAGE_THREAD=0 to
// disable (run() then executes inline on the caller's thread, the pre-existing
// behavior).
//
// The thread also delivers JUCE's own queued messages -- see pumpJuceMessages
// below. Without that, anything a plugin posts with AsyncUpdater or
// MessageManager::callAsync sits in the queue until process teardown: most
// visibly restartComponent, which is how a VST3 reports a latency, parameter
// or program change, so those never reached the host at all.
// ---------------------------------------------------------------------------

#if JUCE_MAC || JUCE_IOS
// Defined in minihost_pump_mac.cpp, which owns the CoreFoundation include.
extern "C" int mh_pump_main_runloop (int max_messages);
#else
// JUCE's per-platform pump, declared rather than included: it is internal, and
// the only public alternative is MessageManager::runDispatchLoop, which never
// returns (and on macOS is [NSApp run]). JUCE's own plugin client declares it
// exactly this way in detail/juce_LinuxMessageThread.h.
namespace juce::detail { bool dispatchNextMessageOnSystemQueue (bool returnIfNoPendingMessages); }
#endif

namespace {

// Ceiling on messages delivered per pump. A listener that posts from its own
// callback would otherwise keep the thread here indefinitely, starving the
// task queue this thread exists for.
constexpr int kMaxMessagesPerPump = 256;

// Milliseconds the worker waits for a task before pumping again. JUCE's own
// plugin-client message thread polls at 1 ms; control-plane notifications do
// not need that, and this thread is asleep the rest of the time.
constexpr int kPumpIntervalMs = 10;

// Deliver queued JUCE messages, if this thread is the one that can.
//
// The caller-thread check is not defensive, it is the contract. On macOS JUCE
// binds its queue's run-loop source to the *main* run loop
// (juce_MessageQueue_mac.h), whatever thread posted the message or created the
// MessageManager, so only the main thread can deliver. On Linux and Windows it
// is the reverse: the queue belongs to the thread that created the
// MessageManager (a hidden window on Windows, an fd set on Linux), and JUCE's
// Linux pump documents that two threads must never call it at once.
//
// Returns the number of messages delivered.
int pumpJuceMessages()
{
   #if JUCE_MAC || JUCE_IOS
    return mh_pump_main_runloop (kMaxMessagesPerPump);
   #else
    auto* mm = juce::MessageManager::getInstanceWithoutCreating();
    if (mm == nullptr || ! mm->isThisTheMessageThread())
        return 0;

    int n = 0;
    while (n < kMaxMessagesPerPump && juce::detail::dispatchNextMessageOnSystemQueue (true))
        ++n;
    return n;
   #endif
}

class MinihostMessageThread
{
public:
    static MinihostMessageThread& instance()
    {
        static MinihostMessageThread inst;
        return inst;
    }

    void init()
    {
        std::unique_lock<std::shared_mutex> lk(lifeMtx_);
        if (state_ != State::NotStarted)
            return;   // already up, disabled, or shut down for good

        const char* env = std::getenv("MINIHOST_MESSAGE_THREAD");
        if (env != nullptr && env[0] == '0')
        {
            state_ = State::Disabled;
            return;
        }

       #if JUCE_MAC || JUCE_IOS
        // MINIHOST_MESSAGE_THREAD=main: the main thread is the message thread
        // and there is no worker. For a plugin that touches AppKit from a
        // control call this is the only mode that works -- Renoise Redux
        // builds an NSWindow inside setStateInformation, and AppKit raises an
        // NSException anywhere but the main thread, so on the worker the state
        // restore fails. It also makes isThisTheMessageThread() true for the
        // main thread, so a JUCE-built plugin's wrapper calls through
        // synchronously instead of deferring a raw AudioProcessor* to
        // callAsync.
        //
        // Opt-in, because it moves a constraint onto the caller: every
        // minihost call must come from the main thread. JUCE marshals plugin
        // *creation* to the message thread and blocks, so an mh_open from any
        // other thread waits for a main thread that is not pumping -- and the
        // main thread cannot pump while it is inside a minihost call. The
        // default keeps the worker, where cross-thread use is safe.
        if (env != nullptr && std::strcmp(env, "main") == 0
            && pthread_main_np() != 0)
        {
            juce::MessageManager::getInstance();
            state_ = State::MainThread;
            return;
        }
       #endif

        std::promise<void> ready;
        auto fut = ready.get_future();
        thread_ = std::thread([this, &ready]()
        {
                // Create the MessageManager on THIS thread so it becomes the
                // JUCE message thread. We deliberately do NOT call
                // initialiseJuce_GUI(): that pulls in GUI/display setup which
                // blocks in a headless environment (e.g. a Linux CI container
                // with no X server). Plain plugin hosting only needs the
                // MessageManager, which is exactly what plugin construction
                // itself creates on its calling thread when no message thread
                // exists -- so this matches the pre-existing headless path.
                juce::MessageManager::getInstance();
                ready.set_value();
                // Execute queued tasks directly on this (message) thread; they
                // are self-contained, so JUCE's dispatch loop is not what runs
                // them. The condition variable gives immediate wake-up; the
                // timeout exists only so JUCE's own queue gets pumped while no
                // task is arriving.
                for (;;)
                {
                    Task t{ nullptr, nullptr };
                    bool haveTask = false;
                    {
                        std::unique_lock<std::mutex> lk(mtx_);
                        cv_.wait_for(lk, std::chrono::milliseconds(kPumpIntervalMs),
                                     [this] {
                            return ! queue_.empty() || ! running_.load();
                        });
                        if (! queue_.empty())
                        {
                            t = queue_.front();
                            queue_.pop_front();
                            haveTask = true;
                        }
                        else if (! running_.load())
                        {
                            break;   // woken for shutdown with nothing pending
                        }
                    }

                    if (haveTask)
                    {
                        try
                        {
                            (*t.fn)();
                            t.prom->set_value();
                        }
                        catch (...)
                        {
                            t.prom->set_exception(std::current_exception());
                        }
                    }

                    // After a task as well as when idle: a control call is
                    // exactly what makes a plugin post.
                    pumpJuceMessages();
                    minihost::clapfmt::service();
                }
                // Delete the MessageManager on its own (this) thread before the
                // thread ends. Leaving it alive on a background thread past
                // process exit deadlocks JUCE's static teardown on Linux.
                juce::MessageManager::deleteInstance();
            });
        fut.wait();
        state_ = State::Running;
    }

    // Stop the message thread and join it. Idempotent, and final: the
    // lifetime is one-way, so a later init() does not bring the thread back
    // and subsequent run() calls execute inline, as they do when the thread
    // is disabled outright. Restarting would have to re-create a
    // MessageManager that JUCE has already torn down once in this process.
    //
    // Called at process exit (via a Python atexit handler) so the
    // MessageManager is torn down on its own thread rather than left
    // dangling into JUCE's static teardown, which deadlocks on Linux.
    void shutdown()
    {
        // The exclusive side of the lock run() shares: taken across the
        // join, so no inline run can be executing JUCE work while the
        // worker is deleting the MessageManager underneath it.
        std::unique_lock<std::shared_mutex> lk(lifeMtx_);
        const bool wasRunning = (state_ == State::Running);
       #if JUCE_MAC || JUCE_IOS
        const bool ownedByMain = (state_ == State::MainThread);
       #endif
        state_ = State::ShutDown;
       #if JUCE_MAC || JUCE_IOS
        // Same thread that created it, which is where JUCE wants it deleted.
        if (ownedByMain && pthread_main_np() != 0)
            juce::MessageManager::deleteInstance();
       #endif
        if (! wasRunning)
            return;   // never started, disabled, on the main thread, or already shut down

        {
            std::lock_guard<std::mutex> qlk(mtx_);
            running_.store(false);
        }
        cv_.notify_one();
        if (thread_.joinable())
            thread_.join();
    }

    // Run fn on the message thread and block until it finishes. Inline when we
    // are already on it, when the message thread is disabled, and on macOS,
    // where the main thread owns the MessageManager and no worker exists.
    void run(const std::function<void()>& fn)
    {
        // Checked before the lock: a task already running on the message
        // thread holds the shared lock through this nested call, and
        // shared_mutex is not recursive.
        auto* mm = juce::MessageManager::getInstanceWithoutCreating();
        if (mm != nullptr && mm->isThisTheMessageThread())
        {
            fn();
            return;
        }

        std::shared_lock<std::shared_mutex> lk(lifeMtx_);
        if (state_ != State::Running)
        {
            fn();   // disabled, not yet up, shut down, or macOS main-thread mode
            return;
        }
        std::promise<void> prom;
        auto fut = prom.get_future();
        {
            std::lock_guard<std::mutex> qlk(mtx_);
            queue_.push_back(Task{ &fn, &prom });
        }
        cv_.notify_one();
        fut.get();   // blocks; rethrows if the task threw
    }

private:
    MinihostMessageThread() = default;

    struct Task
    {
        const std::function<void()>* fn;
        std::promise<void>* prom;
    };

    enum class State { NotStarted, Running, MainThread, Disabled, ShutDown };

    // Guards state_ and the thread's lifetime. run() holds it shared for as
    // long as its call lasts; init() and shutdown() take it exclusively.
    std::shared_mutex lifeMtx_;
    State state_ = State::NotStarted;
    std::atomic<bool> running_{true};
    std::mutex mtx_;
    std::condition_variable cv_;
    std::deque<Task> queue_;
    std::thread thread_;
};

} // namespace

extern "C" void mh_message_thread_init(void)
{
    MinihostMessageThread::instance().init();
}

extern "C" void mh_message_thread_shutdown(void)
{
    MinihostMessageThread::instance().shutdown();
}

extern "C" int mh_message_thread_poll(void)
{
    int n = 0;
   #if JUCE_MAC || JUCE_IOS
    n = pumpJuceMessages();
    // CLAP requests are serviced on the plugin thread, not the main run loop.
    MinihostMessageThread::instance().run([&n] { n += minihost::clapfmt::service(); });
   #else
    // Pump on the worker and wait: its own pump runs up to kPumpIntervalMs
    // later, so a latency reported by the last block was not yet visible.
    MinihostMessageThread::instance().run([&n]
    {
        n = pumpJuceMessages();
        n += minihost::clapfmt::service();
    });
   #endif
    return n;
}

// Run a callable on the JUCE plugin thread and return its result (or void).
// Wrap the body of any thread-affine control function in this. When the plugin
// thread is disabled, it runs inline. NOT for the process*() hot path.
//
// Nothing a plugin throws leaves here. The C API is documented in return
// codes, and an exception crossing an extern "C" boundary reaches a caller
// that cannot name it: a Python caller gets nanobind's "exception could not be
// translated" instead of the RuntimeError the binding promises. The exception
// need not even be C++ -- Renoise Redux builds an NSWindow while parsing a
// state chunk, and AppKit raises an NSException because the plugin thread is
// not the process's main thread. The call reports failure instead.
namespace {
template <typename Fn>
static auto runOnMsg(Fn&& fn) -> decltype(fn())
{
    using R = decltype(fn());
    if constexpr (std::is_void_v<R>)
    {
        try
        {
            MinihostMessageThread::instance().run([&]() { fn(); });
        }
        catch (...)
        {
            minihost::reportSwallowedException("a thread-affine plugin call");
        }
    }
    else
    {
        R result{};
        try
        {
            MinihostMessageThread::instance().run([&]() { result = fn(); });
        }
        catch (...)
        {
            minihost::reportSwallowedException("a thread-affine plugin call");
            return R{};   // 0 / nullptr: the failure value in every C API here
        }
        return result;
    }
}
} // namespace

// ABI version reporting. The number returned reflects the version the
// implementation was built against. Callers should compare with the
// MH_API_VERSION_NUMBER macro from the header at startup.
extern "C" int mh_api_version(void)
{
    return MH_API_VERSION_NUMBER;
}

extern "C" const char* mh_api_version_string(void)
{
    return MH_API_VERSION_STRING;
}

class MH_PlayHead : public AudioPlayHead
{
public:
    // Transport state snapshot -- see transport_seqlock.h for the ordering.
    using State = minihost::TransportState;

    // Written by mh_set_sample_rate on a control thread while getPosition()
    // reads it on the audio thread.
    std::atomic<double> sampleRate{44100.0};

    void write(const State& s) { seqlock_.write(s); }
    State read() const         { return seqlock_.read(); }

    Optional<PositionInfo> getPosition() const override
    {
        State s = read();
        if (!s.hasTransport)
            return nullopt;

        const double sr = sampleRate.load(std::memory_order_relaxed);

        PositionInfo info;
        info.setBpm(s.bpm);
        info.setTimeSignature(TimeSignature{s.timeSigNum, s.timeSigDenom});
        info.setTimeInSamples(s.positionSamples);
        info.setTimeInSeconds(static_cast<double>(s.positionSamples) / sr);
        info.setPpqPosition(s.positionBeats);
        info.setIsPlaying(s.isPlaying);
        info.setIsRecording(s.isRecording);
        info.setIsLooping(s.isLooping);
        if (s.isLooping)
        {
            info.setLoopPoints(LoopPoints{
                static_cast<double>(s.loopStartSamples) / sr * (s.bpm / 60.0),
                static_cast<double>(s.loopEndSamples) / sr * (s.bpm / 60.0)
            });
        }
        return info;
    }

private:
    minihost::TransportSeqlock seqlock_;
};

struct MH_Plugin;

struct MH_Listener : public AudioProcessorListener
{
    MH_Plugin* owner = nullptr;

    std::atomic<MH_ChangeCallback> changeCb{nullptr};
    std::atomic<void*> changeUserData{nullptr};
    std::atomic<MH_ParamValueCallback> paramValueCb{nullptr};
    std::atomic<void*> paramValueUserData{nullptr};
    std::atomic<MH_ParamGestureCallback> paramGestureCb{nullptr};
    std::atomic<void*> paramGestureUserData{nullptr};

    void audioProcessorParameterChanged(AudioProcessor*, int paramIndex, float newValue) override
    {
        auto cb = paramValueCb.load(std::memory_order_acquire);
        if (cb)
            cb(owner, paramIndex, newValue, paramValueUserData.load(std::memory_order_relaxed));
    }

    void audioProcessorChanged(AudioProcessor*, const ChangeDetails& details) override
    {
        auto cb = changeCb.load(std::memory_order_acquire);
        if (!cb) return;

        int flags = 0;
        if (details.latencyChanged)            flags |= MH_CHANGE_LATENCY;
        if (details.parameterInfoChanged)      flags |= MH_CHANGE_PARAM_INFO;
        if (details.programChanged)            flags |= MH_CHANGE_PROGRAM;
        if (details.nonParameterStateChanged)  flags |= MH_CHANGE_NON_PARAM_STATE;

        if (flags != 0)
            cb(owner, flags, changeUserData.load(std::memory_order_relaxed));
    }

    void audioProcessorParameterChangeGestureBegin(AudioProcessor*, int paramIndex) override
    {
        auto cb = paramGestureCb.load(std::memory_order_acquire);
        if (cb)
            cb(owner, paramIndex, 1, paramGestureUserData.load(std::memory_order_relaxed));
    }

    void audioProcessorParameterChangeGestureEnd(AudioProcessor*, int paramIndex) override
    {
        auto cb = paramGestureCb.load(std::memory_order_acquire);
        if (cb)
            cb(owner, paramIndex, 0, paramGestureUserData.load(std::memory_order_relaxed));
    }
};

struct MH_Plugin
{
    // No persistent AudioPluginFormatManager here. The manager is only
    // needed during construction (to discover the plugin's
    // PluginDescription and instantiate it) and can be discarded
    // afterwards -- the AudioPluginInstance is self-contained. Open
    // paths construct a local manager (mh_open_ex) or reuse one
    // belonging to an MH_Session (mh_session_open).
    std::unique_ptr<AudioPluginInstance> inst;
    MH_PlayHead playHead;
    MH_Listener listener;

    double sampleRate = 0.0;
    int maxBlockSize = 0;
    // Channels of the MAIN input bus (bus 0) only -- this is what a caller
    // supplies as `inputs` to the process* functions, and what mh_get_info
    // reports as num_input_ch.
    int mainInCh = 0;
    int outCh = 0;
    int sidechainCh = 0;  // sidechain input channels (0 if none)
    // Read once at open, on the plugin thread: the query is thread-affine,
    // and mh_process_double needs it on the audio thread.
    bool supportsDouble = false;
    // Every input channel the instance actually has, summed across all enabled
    // buses (main + sidechain + any aux). Only used to size processBuf, which
    // must present the plugin with a full complement of channels.
    //
    // Keeping these separate is the whole point: JUCE's
    // getTotalNumInputChannels() already includes the sidechain bus, so using
    // it as "the caller's input width" both demanded oversized main buffers
    // and pushed the sidechain past the channels the plugin actually reads.
    int totalInCh = 0;
    std::string path;     // plugin file path passed to mh_open / mh_open_ex
    std::string lv2Bundle;  // key in Lv2OpenBundles while this instance is open

    // Single processing buffer sized to max(totalInCh, outCh) channels.
    // JUCE's processBlock contract requires the buffer to have enough channels
    // for both inputs and outputs; sizing to the max handles asymmetric layouts
    // (more inputs than outputs, or the reverse) and the sidechain case uniformly.
    // Inputs are copied in at the start; outputs are copied out at the end.
    AudioBuffer<float> processBuf;
    AudioBuffer<double> processBufD;   // mirror of processBuf for mh_process_double
    MidiBuffer midi;
    // The state mh_get_state_size serialised, handed out by the next
    // mh_get_state. Guarded by stateMutex.
    MemoryBlock stateSnapshot;
    bool haveStateSnapshot = false;

    // Output events the last mh_process_midi_io / mh_process_auto produced
    // past midi_out_capacity. Written and read on the audio thread.
    int midiOutDropped = 0;
    // SysEx the last process call dropped; see mh_get_sysex_dropped.
    int sysexDropped = 0;

    // Mutex for thread-safe access to plugin state from non-audio threads
    // Note: mh_process* functions do NOT lock (audio thread must not block)
    // Use this for param/state access from UI or control threads
    std::mutex stateMutex;

    MH_Plugin()
    {
        listener.owner = this;
    }
};

// Session owns one AudioPluginFormatManager and reuses it across calls.
// Protected by a mutex because JUCE's AudioPluginFormatManager is not
// internally thread-safe.
struct MH_Session
{
    std::mutex mtx;
    AudioPluginFormatManager fm;
    // LV2 bundle path -> (latest mtime, total size) when this world first read it.
    std::map<std::string, std::pair<int64, int64>> lv2Stamps;
};

static void setErr(char* buf, size_t n, const String& msg)
{
    if (buf == nullptr || n == 0) return;
    auto s = msg.toRawUTF8();
    std::snprintf(buf, n, "%s", s ? s : "Unknown error");
}

static bool findFirstTypeForFile(AudioPluginFormatManager& fm,
                                 const File& pluginFile,
                                 PluginDescription& outDesc,
                                 String& err)
{
    bool foundAny = false;

    for (int i = 0; i < fm.getNumFormats(); ++i)
    {
        auto* format = fm.getFormat(i);
        OwnedArray<PluginDescription> types;
        format->findAllTypesForFile(types, pluginFile.getFullPathName());

        if (types.size() > 0)
        {
            outDesc = *types[0]; // pick first
            foundAny = true;
            break;
        }
    }

    if (! foundAny)
        err = "No compatible plugin types found for file: " + pluginFile.getFullPathName();

    return foundAny;
}

static void tryConfigureBusesEx(AudioPluginInstance& inst, int reqIn, int reqOut, int reqSidechain)
{
    // Extended bus configuration with sidechain support
    inst.enableAllBuses();

    // Main buses (bus 0)
    if (inst.getBusCount(true) > 0)
    {
        if (reqIn > 0)
            inst.setChannelLayoutOfBus(true, 0, AudioChannelSet::canonicalChannelSet(reqIn));
    }

    if (inst.getBusCount(false) > 0)
    {
        if (reqOut > 0)
            inst.setChannelLayoutOfBus(false, 0, AudioChannelSet::canonicalChannelSet(reqOut));
    }

    // Sidechain bus (typically bus 1 for inputs)
    if (reqSidechain > 0 && inst.getBusCount(true) > 1)
    {
        auto* bus = inst.getBus(true, 1);
        if (bus != nullptr)
        {
            bus->enable(true);
            inst.setChannelLayoutOfBus(true, 1, AudioChannelSet::canonicalChannelSet(reqSidechain));
        }
    }

    // Apply combined layout
    auto layout = inst.getBusesLayout();
    inst.setBusesLayout(layout);
}

// Forward declaration -- mh_open delegates to mh_open_ex (defined below).
extern "C" MH_Plugin* mh_open_ex(const char* plugin_path,
                                 double sample_rate,
                                 int max_block_size,
                                 int main_in_ch,
                                 int main_out_ch,
                                 int sidechain_in_ch,
                                 char* err_buf,
                                 size_t err_buf_size);

extern "C" MH_Plugin* mh_open(const char* plugin_path,
                              double sample_rate,
                              int max_block_size,
                              int requested_in_ch,
                              int requested_out_ch,
                              char* err_buf,
                              size_t err_buf_size)
{
    return mh_open_ex(plugin_path, sample_rate, max_block_size,
                      requested_in_ch, requested_out_ch, /*sidechain_in_ch=*/0,
                      err_buf, err_buf_size);
}

// Open instances per LV2 bundle path, with the code stamp they loaded. dlopen
// of a path returns the image already loaded even if the file was replaced, so
// an open of a rebuilt bundle would run the old code while one is open.
struct Lv2OpenBundles
{
    struct Entry { std::pair<int64, int64> stamp; int open = 0; };
    std::mutex m;
    std::map<std::string, Entry> byPath;

    // Leaked: mh_close may run during static destruction.
    static Lv2OpenBundles& get() { static auto* r = new Lv2OpenBundles(); return *r; }
};

extern "C" void mh_close(MH_Plugin* p)
{
    if (! p) return;
    const std::string lv2Bundle = p->lv2Bundle;
    // Destruction is thread-affine to JUCE's message thread, same as
    // construction. Marshal there when enabled (inline no-op otherwise).
    MinihostMessageThread::instance().run([&]()
    {
        if (p->inst)
        {
            p->inst->removeListener(&p->listener);
            p->inst->releaseResources();
        }
        delete p;
    });
    // After the delete, which unloads the binary once no instance holds it.
    if (! lv2Bundle.empty())
    {
        auto& r = Lv2OpenBundles::get();
        std::lock_guard<std::mutex> lock(r.m);
        auto it = r.byPath.find(lv2Bundle);
        if (it != r.byPath.end() && --it->second.open <= 0)
            r.byPath.erase(it);
    }
}

extern "C" const char* mh_get_path(const MH_Plugin* p)
{
    if (!p) return "";
    return p->path.c_str();
}

extern "C" void* mh_get_juce_processor(MH_Plugin* p)
{
    if (!p || !p->inst) return nullptr;
    return static_cast<juce::AudioProcessor*>(p->inst.get());
}

extern "C" int mh_get_info(MH_Plugin* p, MH_Info* out_info)
{
    if (!p || !out_info || !p->inst) return 0;

    out_info->num_params      = (int) p->inst->getParameters().size();
    out_info->num_input_ch    = p->mainInCh;
    out_info->num_output_ch   = p->outCh;
    out_info->latency_samples = p->inst->getLatencySamples();
    out_info->accepts_midi    = p->inst->acceptsMidi() ? 1 : 0;
    out_info->produces_midi   = p->inst->producesMidi() ? 1 : 0;
    out_info->is_midi_effect  = p->inst->isMidiEffect() ? 1 : 0;
    out_info->supports_mpe    = p->inst->supportsMPE() ? 1 : 0;
    return 1;
}

// Build a short MIDI message of the correct length.
//
// MH_MidiEvent always carries three bytes, but not every status byte takes two
// data bytes: Program Change (0xC0) and Channel Pressure (0xD0) are two-byte
// messages, and System Real-Time (0xF8-0xFF) are one-byte. Feeding all three
// bytes to juce::MidiMessage's 3-byte constructor hard-codes size = 3 and trips
// its own jassert ("check that the length matches the data") in debug builds,
// while release builds put a malformed message into the MidiBuffer with a
// spurious trailing byte.
//
// getMessageLengthFromFirstByte asserts for anything that is not a valid short
// message (data bytes, SysEx start/end), so those are screened out first and
// left on the previous 3-byte path -- MH_MidiEvent cannot express SysEx anyway.
static MidiMessage makeShortMidiMessage(unsigned char status,
                                        unsigned char data1,
                                        unsigned char data2) noexcept
{
    if (status >= 0x80 && status != 0xF0 && status != 0xF7)
    {
        switch (MidiMessage::getMessageLengthFromFirstByte(status))
        {
            case 1:  return MidiMessage(status);
            case 2:  return MidiMessage(status, data1);
            default: break;
        }
    }
    return MidiMessage(status, data1, data2);
}

// Add a caller's event to the plugin's MidiBuffer. A SysEx event is resolved
// through the pool; one that cannot be is dropped and counted.
static void addInputEvent(MH_Plugin* p, const MH_MidiEvent& ev, int pos,
                          const MH_SysExPool* pool) noexcept
{
    if (ev.status == MH_MIDI_SYSEX)
    {
        const unsigned char* data = nullptr;
        int len = 0;
        if (pool && mh_sysex_pool_get(pool, mh_sysex_event_index(&ev), &data, &len))
            p->midi.addEvent(data, len, pos);
        else
            ++p->sysexDropped;
        return;
    }
    p->midi.addEvent(makeShortMidiMessage(ev.status, ev.data1, ev.data2), pos);
}

// Append one message from the plugin's MidiBuffer to the caller's array.
// SysEx goes into the pool; without a pool or room in it, it is dropped.
static void addOutputEvent(MH_Plugin* p, const MidiMessage& msg, int offset,
                           MH_MidiEvent* out, int capacity, int& idx,
                           MH_SysExPool* pool) noexcept
{
    const int size = msg.getRawDataSize();
    if (size < 1) return;
    if (idx >= capacity)
    {
        ++p->midiOutDropped;  // counted, not stored
        return;
    }
    const auto* data = msg.getRawData();
    if (data[0] == MH_MIDI_SYSEX)
    {
        const int index = pool ? mh_sysex_pool_add(pool, data, size) : -2;
        if (index < 0)
            ++p->sysexDropped;
        else
            out[idx++] = mh_sysex_event(offset, index);
        return;
    }
    out[idx].sample_offset = offset;
    out[idx].status = data[0];
    out[idx].data1 = size > 1 ? data[1] : 0;
    out[idx].data2 = size > 2 ? data[2] : 0;
    ++idx;
}

// Every float process entry point but mh_process_auto. A NULL sidechain_in
// feeds the sidechain silence.
static int processBlockImpl(MH_Plugin* p,
                            const float* const* inputs,
                            float* const* outputs,
                            const float* const* sidechain_in,
                            int nframes,
                            const MH_MidiEvent* midi_in,
                            int num_midi_in,
                            MH_MidiEvent* midi_out,
                            int midi_out_capacity,
                            int* num_midi_out,
                            MH_SysExPool* pool)
{
    if (!p || !p->inst) return 0;
    if (nframes < 0 || nframes > p->maxBlockSize) return 0;
    p->sysexDropped = 0;

    auto& buf = p->processBuf;
    const int totalCh = buf.getNumChannels();
    const size_t bytes = sizeof(float) * (size_t)nframes;

    // Match the buffer's reported sample count to nframes so processBlock
    // processes the right number of frames. avoidReallocating=true ensures no
    // heap activity as long as nframes <= maxBlockSize (already validated).
    buf.setSize(totalCh, nframes, false, false, true);

    // Copy main inputs into the first p->mainInCh channels of the combined
    // buffer; zero everything above (sidechain / aux slots, and output-only
    // channels when the plugin has more outputs than inputs). This gives the
    // plugin a full complement of valid channels, as JUCE requires -- and means
    // a plain process() on a sidechain-configured plugin feeds the sidechain
    // silence rather than reading past the caller's buffer.
    if (inputs)
    {
        for (int ch = 0; ch < p->mainInCh; ++ch)
            std::memcpy(buf.getWritePointer(ch), inputs[ch], bytes);
    }
    else
    {
        for (int ch = 0; ch < p->mainInCh; ++ch)
            std::memset(buf.getWritePointer(ch), 0, bytes);
    }
    int ch = p->mainInCh;
    if (sidechain_in)
    {
        for (; ch < p->mainInCh + p->sidechainCh; ++ch)
            std::memcpy(buf.getWritePointer(ch), sidechain_in[ch - p->mainInCh], bytes);
    }
    for (; ch < totalCh; ++ch)
        std::memset(buf.getWritePointer(ch), 0, bytes);

    // Build MIDI input buffer from events
    p->midi.clear();
    if (midi_in && num_midi_in > 0)
    {
        for (int i = 0; i < num_midi_in; ++i)
        {
            const auto& ev = midi_in[i];
            addInputEvent(p, ev, jlimit(0, nframes - 1, ev.sample_offset), pool);
        }
    }

    p->inst->processBlock(buf, p->midi);

    // Copy outputs back from the first p->outCh channels.
    if (outputs)
    {
        for (int ch = 0; ch < p->outCh; ++ch)
            std::memcpy(outputs[ch], buf.getReadPointer(ch), bytes);
    }

    // Extract MIDI output events
    if (num_midi_out)
        *num_midi_out = 0;
    p->midiOutDropped = 0;

    if (midi_out && midi_out_capacity > 0)
    {
        int outIdx = 0;
        for (const auto metadata : p->midi)
            addOutputEvent(p, metadata.getMessage(), metadata.samplePosition,
                           midi_out, midi_out_capacity, outIdx, pool);
        if (num_midi_out)
            *num_midi_out = outIdx;
    }

    return 1;
}

extern "C" int mh_process_midi_io(MH_Plugin* p,
                                  const float* const* inputs,
                                  float* const* outputs,
                                  int nframes,
                                  const MH_MidiEvent* midi_in,
                                  int num_midi_in,
                                  MH_MidiEvent* midi_out,
                                  int midi_out_capacity,
                                  int* num_midi_out)
{
    return processBlockImpl(p, inputs, outputs, nullptr, nframes,
                            midi_in, num_midi_in,
                            midi_out, midi_out_capacity, num_midi_out,
                            nullptr);
}

extern "C" int mh_process_midi(MH_Plugin* p,
                               const float* const* inputs,
                               float* const* outputs,
                               int nframes,
                               const MH_MidiEvent* midi_events,
                               int num_midi_events)
{
    return mh_process_midi_io(p, inputs, outputs, nframes,
                              midi_events, num_midi_events,
                              nullptr, 0, nullptr);
}

extern "C" int mh_process(MH_Plugin* p,
                          const float* const* inputs,
                          float* const* outputs,
                          int nframes)
{
    return mh_process_midi_io(p, inputs, outputs, nframes,
                              nullptr, 0, nullptr, 0, nullptr);
}

extern "C" int mh_get_num_params(MH_Plugin* p)
{
    if (!p || !p->inst) return 0;
    std::lock_guard<std::mutex> lock(p->stateMutex);
    return (int) p->inst->getParameters().size();
}

extern "C" float mh_get_param(MH_Plugin* p, int index)
{
    if (!p || !p->inst) return 0.0f;
    std::lock_guard<std::mutex> lock(p->stateMutex);
    auto& params = p->inst->getParameters();
    if (index < 0 || index >= params.size()) return 0.0f;
    return params.getUnchecked(index)->getValue();
}

extern "C" int mh_set_param(MH_Plugin* p, int index, float normalized_0_1)
{
    if (!p || !p->inst) return 0;
    // jlimit passes NaN through, and a plugin handed NaN may output NaN.
    if (!std::isfinite(normalized_0_1)) return 0;
    std::lock_guard<std::mutex> lock(p->stateMutex);
    auto& params = p->inst->getParameters();
    if (index < 0 || index >= params.size()) return 0;

    normalized_0_1 = jlimit(0.0f, 1.0f, normalized_0_1);
    params.getUnchecked(index)->setValueNotifyingHost(normalized_0_1);
    return 1;
}

// ---------------------------------------------------------------------------
// Parameter morphing (A/B interpolation over normalized parameter values)
// ---------------------------------------------------------------------------
//
// Composed from the public mh_get_param / mh_set_param / mh_get_num_params
// entry points, so each per-parameter access takes and releases the state
// mutex exactly as a direct call would (class-2 thread safety: safe to
// overlap mh_process). The lerp helpers are pure array math and touch no
// plugin state.

extern "C" int mh_morph_capture(MH_Plugin* p, float* out_values, int capacity)
{
    if (!p || !p->inst || !out_values) return -1;
    const int n = mh_get_num_params(p);
    if (capacity < n) return -1;
    for (int i = 0; i < n; ++i)
        out_values[i] = mh_get_param(p, i);
    return n;
}

extern "C" int mh_morph_apply(MH_Plugin* p, const float* values, int count)
{
    if (!p || !p->inst || !values) return 0;
    const int n = mh_get_num_params(p);
    if (count != n) return 0;
    // Checked up front so a bad snapshot is not half-applied.
    for (int i = 0; i < n; ++i)
        if (!std::isfinite(values[i])) return 0;
    for (int i = 0; i < n; ++i)
        mh_set_param(p, i, jlimit(0.0f, 1.0f, values[i]));
    return 1;
}

extern "C" int mh_morph_lerp(const float* a, const float* b, float* out,
                             int count, float t)
{
    if (!a || !b || !out || count < 0 || !std::isfinite(t)) return 0;
    for (int i = 0; i < count; ++i)
        if (!std::isfinite(a[i]) || !std::isfinite(b[i])) return 0;
    for (int i = 0; i < count; ++i)
        out[i] = jlimit(0.0f, 1.0f, a[i] + (b[i] - a[i]) * t);
    return 1;
}

extern "C" int mh_morph_lerp_per_param(const float* a, const float* b, float* out,
                                       int count, const float* t)
{
    if (!a || !b || !out || !t || count < 0) return 0;
    for (int i = 0; i < count; ++i)
        if (!std::isfinite(a[i]) || !std::isfinite(b[i]) || !std::isfinite(t[i]))
            return 0;
    for (int i = 0; i < count; ++i)
        out[i] = jlimit(0.0f, 1.0f, a[i] + (b[i] - a[i]) * t[i]);
    return 1;
}

extern "C" int mh_morph(MH_Plugin* p, const float* a, const float* b,
                        int count, float t)
{
    if (!p || !p->inst || !a || !b) return 0;
    const int n = mh_get_num_params(p);
    if (count != n) return 0;
    if (n == 0) return 1;  // nothing to morph
    std::vector<float> tmp((size_t) n);
    if (!mh_morph_lerp(a, b, tmp.data(), n, t)) return 0;
    return mh_morph_apply(p, tmp.data(), n);
}

extern "C" int mh_get_param_info(MH_Plugin* p, int index, MH_ParamInfo* out_info)
{
    if (!p || !p->inst || !out_info) return 0;
    int result = 0;
    MinihostMessageThread::instance().run([&]()
    {
    std::lock_guard<std::mutex> lock(p->stateMutex);
    auto& params = p->inst->getParameters();
    if (index < 0 || index >= params.size()) return;

    auto* param = params.getUnchecked(index);

    // Name
    auto name = param->getName(MH_PARAM_NAME_LEN - 1);
    std::snprintf(out_info->name, MH_PARAM_NAME_LEN, "%s", name.toRawUTF8());

    // Stable parameter ID (via HostedAudioProcessorParameter)
    auto* hosted = p->inst->getHostedParameter(index);
    if (hosted)
        std::snprintf(out_info->id, MH_PARAM_NAME_LEN, "%s", hosted->getParameterID().toRawUTF8());
    else
        out_info->id[0] = '\0';

    // Label (unit)
    auto label = param->getLabel();
    std::snprintf(out_info->label, MH_PARAM_NAME_LEN, "%s", label.toRawUTF8());

    // Current value as display string
    auto valueStr = param->getCurrentValueAsText();
    std::snprintf(out_info->current_value_str, MH_PARAM_NAME_LEN, "%s", valueStr.toRawUTF8());

    // Normalized range (always 0-1 for JUCE parameters)
    out_info->min_value = 0.0f;
    out_info->max_value = 1.0f;
    out_info->default_value = param->getDefaultValue();

    // Discrete/continuous info
    out_info->num_steps = param->isDiscrete() ? param->getNumSteps() : 0;
    out_info->is_automatable = param->isAutomatable() ? 1 : 0;
    out_info->is_boolean = param->isBoolean() ? 1 : 0;
    out_info->category = static_cast<int>(param->getCategory());

    result = 1;
    });
    return result;
}

static bool isLv2(const MH_Plugin* p)
{
    return p->inst->getPluginDescription().pluginFormatName == "LV2";
}

// JUCE's LV2 host queues setValue and writes it to the control port at the
// start of processBlock, but saves state from the ports. A zero-frame block
// (which LV2 requires plugins to accept) writes the queue out. Class-3
// callers only: it runs the plugin.
static void flushLv2Params(MH_Plugin* p)
{
    if (!isLv2(p)) return;
    AudioBuffer<float> none(p->processBuf.getArrayOfWritePointers(),
                            p->processBuf.getNumChannels(), 0);
    MidiBuffer midi;
    p->inst->processBlock(none, midi);
}

extern "C" int mh_get_state_size(MH_Plugin* p)
{
    if (!p || !p->inst) return 0;
    return runOnMsg([&]() -> int
    {
        // Kept for mh_get_state: callers ask for the size, then the data,
        // and serialising twice doubled the cost (megabytes, sometimes
        // seconds) and let the state change between the two, so the second
        // dump could outgrow the buffer sized by the first.
        std::lock_guard<std::mutex> lock(p->stateMutex);
        flushLv2Params(p);
        p->stateSnapshot.reset();
        p->inst->getStateInformation(p->stateSnapshot);
        p->haveStateSnapshot = true;
        return (int) p->stateSnapshot.getSize();
    });
}

extern "C" int mh_get_state(MH_Plugin* p, void* buffer, int buffer_size)
{
    if (!p || !p->inst || !buffer || buffer_size <= 0) return 0;
    return runOnMsg([&]() -> int
    {
        std::lock_guard<std::mutex> lock(p->stateMutex);
        MemoryBlock mb;
        if (p->haveStateSnapshot)
            mb.swapWith(p->stateSnapshot);
        else
        {
            flushLv2Params(p);
            p->inst->getStateInformation(mb);
        }
        p->haveStateSnapshot = false;

        if ((int) mb.getSize() > buffer_size)
            return 0;

        std::memcpy(buffer, mb.getData(), mb.getSize());
        return 1;
    });
}

// Did applying `data` visibly change anything about the plugin?
//
// JUCE's setStateInformation is void, so a plugin (or the format wrapper) that
// rejects a blob does so silently. juce::VST3PluginInstance, for instance,
// begins with `if (auto head = getXmlFromBinary(...))` and simply falls through
// when the data is not in its own container format -- so feeding it a raw VST3
// component chunk, or any unrelated bytes, is a no-op that used to be reported
// as success. Callers then believe a preset loaded when it did not.
//
// There is no format-agnostic way to ask "did you accept that?", so this
// observes instead: if nothing about the plugin moved, and the caller asked for
// something different from what was already loaded, the blob was ignored.
//
// Ordering is chosen so the cheap signal runs first: parameter values are a
// couple of atomic reads each, whereas serializing state can be megabytes on a
// sample library. The state comparison only runs when parameters alone cannot
// tell the two cases apart (a state that carries no parameter changes).
//
// False negatives (reporting success for a blob that was ignored) remain
// possible if a plugin's serialized state is non-deterministic. That is the
// safe direction: this never reports failure for a state that was applied.
static bool stateApplyWasObserved(MH_Plugin* p,
                                  const std::vector<float>& paramsBefore,
                                  const MemoryBlock& stateBefore,
                                  const void* data, int data_size)
{
    auto& params = p->inst->getParameters();
    const int n = params.size();
    if (n != (int) paramsBefore.size())
        return true;   // parameter list itself changed -- something happened
    for (int i = 0; i < n; ++i)
        if (params.getUnchecked(i)->getValue() != paramsBefore[(size_t) i])
            return true;

    MemoryBlock stateAfter;
    p->inst->getStateInformation(stateAfter);
    if (stateAfter != stateBefore)
        return true;

    // Nothing moved. That is only legitimate if the caller asked us to restore
    // the state the plugin was already in.
    return stateBefore.matches(data, (size_t) data_size);
}

extern "C" int mh_set_state(MH_Plugin* p, const void* data, int data_size)
{
    if (!p || !p->inst || !data || data_size <= 0) return 0;
    return runOnMsg([&]() -> int
    {
        std::lock_guard<std::mutex> lock(p->stateMutex);
        p->haveStateSnapshot = false;  // no longer the plugin's state
        p->stateSnapshot.reset();

        auto& params = p->inst->getParameters();
        std::vector<float> paramsBefore((size_t) params.size());
        for (int i = 0; i < params.size(); ++i)
            paramsBefore[(size_t) i] = params.getUnchecked(i)->getValue();
        MemoryBlock stateBefore;
        p->inst->getStateInformation(stateBefore);

        p->inst->setStateInformation(data, data_size);

        return stateApplyWasObserved(p, paramsBefore, stateBefore,
                                     data, data_size) ? 1 : 0;
    });
}

extern "C" int mh_set_transport(MH_Plugin* p, const MH_TransportInfo* transport)
{
    if (!p) return 0;

    if (!transport)
    {
        MH_PlayHead::State s;
        s.hasTransport = false;
        p->playHead.write(s);
        return 1;
    }

    // Handed to the plugin as-is: NaN tempo or position propagates into
    // every tempo-synced computation.
    if (!(std::isfinite(transport->bpm) && transport->bpm > 0.0)
        || !std::isfinite(transport->position_beats))
        return 0;

    MH_PlayHead::State s;
    s.hasTransport = true;
    s.bpm = transport->bpm;
    s.timeSigNum = transport->time_sig_numerator;
    s.timeSigDenom = transport->time_sig_denominator;
    s.positionSamples = transport->position_samples;
    s.positionBeats = transport->position_beats;
    s.isPlaying = transport->is_playing != 0;
    s.isRecording = transport->is_recording != 0;
    s.isLooping = transport->is_looping != 0;
    s.loopStartSamples = transport->loop_start_samples;
    s.loopEndSamples = transport->loop_end_samples;
    p->playHead.write(s);

    return 1;
}

extern "C" double mh_get_tail_seconds(MH_Plugin* p)
{
    if (!p || !p->inst) return 0.0;
    return runOnMsg([&]() -> double
    {
        std::lock_guard<std::mutex> lock(p->stateMutex);
        return p->inst->getTailLengthSeconds();
    });
}

extern "C" int mh_get_bypass(MH_Plugin* p)
{
    if (!p || !p->inst) return 0;
    std::lock_guard<std::mutex> lock(p->stateMutex);

    // Check if plugin has a bypass parameter
    auto* bypassParam = p->inst->getBypassParameter();
    if (bypassParam)
        return bypassParam->getValue() > 0.5f ? 1 : 0;

    return 0;
}

extern "C" int mh_set_bypass(MH_Plugin* p, int bypass)
{
    if (!p || !p->inst) return 0;
    std::lock_guard<std::mutex> lock(p->stateMutex);

    auto* bypassParam = p->inst->getBypassParameter();
    if (bypassParam)
    {
        bypassParam->setValueNotifyingHost(bypass ? 1.0f : 0.0f);
        return 1;
    }

    // Plugin doesn't support bypass parameter - could implement manual bypass here
    // by skipping processBlock, but that's host-level behavior
    return 0;
}

extern "C" int mh_get_latency_samples(MH_Plugin* p)
{
    if (!p || !p->inst) return 0;
    std::lock_guard<std::mutex> lock(p->stateMutex);
    return p->inst->getLatencySamples();
}

extern "C" int mh_get_latency_samples_rt(MH_Plugin* p)
{
    // No lock: JUCE stores the latency as a plain int, set on the message
    // thread. A torn read is not possible for an aligned int on the
    // supported platforms, and a stale one is corrected next block.
    if (!p || !p->inst) return 0;
    return p->inst->getLatencySamples();
}

extern "C" int mh_process_auto_pool(MH_Plugin* p,
                                    const float* const* inputs,
                                    float* const* outputs,
                                    int nframes,
                                    const MH_MidiEvent* midi_in,
                                    int num_midi_in,
                                    MH_MidiEvent* midi_out,
                                    int midi_out_capacity,
                                    int* num_midi_out,
                                    const MH_ParamChange* param_changes,
                                    int num_param_changes,
                                    MH_SysExPool* pool)
{
    if (!p || !p->inst) return 0;
    if (nframes < 0 || nframes > p->maxBlockSize) return 0;

    // Initialize MIDI output count
    if (num_midi_out)
        *num_midi_out = 0;
    int midi_out_idx = 0;
    p->midiOutDropped = 0;
    p->sysexDropped = 0;

    // If no param changes, just use regular processing
    if (!param_changes || num_param_changes <= 0)
    {
        return processBlockImpl(p, inputs, outputs, nullptr, nframes,
                                midi_in, num_midi_in,
                                midi_out, midi_out_capacity, num_midi_out, pool);
    }

    // Process in chunks, applying parameter changes at the right sample positions
    int current_sample = 0;
    int midi_idx = 0;
    int param_idx = 0;

    while (current_sample < nframes)
    {
        // Apply every parameter change due at or before current_sample,
        // advancing param_idx past them. This must happen BEFORE computing
        // the chunk boundary: otherwise a change due exactly at
        // current_sample (which is not > current_sample) fails to bound the
        // chunk, chunk_end jumps to nframes, and any later change in this
        // block is silently dropped.
        while (param_idx < num_param_changes &&
               param_changes[param_idx].sample_offset <= current_sample)
        {
            const auto& pc = param_changes[param_idx];
            mh_set_param_rt(p, pc.param_index, pc.value);
            ++param_idx;
        }

        // Chunk boundary = the next still-pending change, or end of buffer.
        int chunk_end = nframes;
        if (param_idx < num_param_changes)
        {
            int next_change = param_changes[param_idx].sample_offset;
            if (next_change > current_sample && next_change < chunk_end)
                chunk_end = next_change;
        }

        int chunk_size = chunk_end - current_sample;
        if (chunk_size <= 0)
            break;

        // Stage chunk inputs into the combined processBuf. Same pattern as
        // mh_process_midi_io: copy main inputs to the first mainInCh
        // channels, zero everything above them.
        auto& buf = p->processBuf;
        const int totalCh = buf.getNumChannels();
        const size_t chunk_bytes = sizeof(float) * (size_t)chunk_size;
        buf.setSize(totalCh, chunk_size, false, false, true);

        if (inputs)
        {
            for (int ch = 0; ch < p->mainInCh; ++ch)
                std::memcpy(buf.getWritePointer(ch),
                            inputs[ch] + current_sample, chunk_bytes);
        }
        else
        {
            for (int ch = 0; ch < p->mainInCh; ++ch)
                std::memset(buf.getWritePointer(ch), 0, chunk_bytes);
        }
        for (int ch = p->mainInCh; ch < totalCh; ++ch)
            std::memset(buf.getWritePointer(ch), 0, chunk_bytes);

        // Collect MIDI events for this chunk
        p->midi.clear();
        while (midi_idx < num_midi_in)
        {
            const auto& ev = midi_in[midi_idx];
            // Clamped as mh_process_midi_io does; unclamped, an offset past
            // the block matched no chunk and the event was dropped.
            const int at = jlimit(0, nframes - 1, ev.sample_offset);
            if (at >= chunk_end)
                break;
            if (at >= current_sample)
            {
                addInputEvent(p, ev, at - current_sample, pool);
            }
            ++midi_idx;
        }

        // Process this chunk
        p->inst->processBlock(buf, p->midi);

        // Copy outputs back into the caller's buffer at current_sample offset.
        if (outputs)
        {
            for (int ch = 0; ch < p->outCh; ++ch)
                std::memcpy(outputs[ch] + current_sample,
                            buf.getReadPointer(ch), chunk_bytes);
        }

        // Collect MIDI output from this chunk
        if (midi_out && midi_out_capacity > 0)
        {
            for (const auto metadata : p->midi)
                addOutputEvent(p, metadata.getMessage(),
                               metadata.samplePosition + current_sample,
                               midi_out, midi_out_capacity, midi_out_idx, pool);
        }

        current_sample = chunk_end;
    }

    // Changes at or past the block end were never applied: the loop stops at
    // nframes. They take effect now, so from the next block.
    for (; param_idx < num_param_changes; ++param_idx)
        mh_set_param_rt(p, param_changes[param_idx].param_index,
                        param_changes[param_idx].value);

    if (num_midi_out)
        *num_midi_out = midi_out_idx;

    return 1;
}

extern "C" int mh_process_auto(MH_Plugin* p,
                               const float* const* inputs,
                               float* const* outputs,
                               int nframes,
                               const MH_MidiEvent* midi_in,
                               int num_midi_in,
                               MH_MidiEvent* midi_out,
                               int midi_out_capacity,
                               int* num_midi_out,
                               const MH_ParamChange* param_changes,
                               int num_param_changes)
{
    return mh_process_auto_pool(p, inputs, outputs, nframes, midi_in, num_midi_in,
                                midi_out, midi_out_capacity, num_midi_out,
                                param_changes, num_param_changes,
                                nullptr);
}

extern "C" int mh_process_midi_io_pool(MH_Plugin* p,
                                       const float* const* inputs,
                                       float* const* outputs,
                                       int nframes,
                                       const MH_MidiEvent* midi_in,
                                       int num_midi_in,
                                       MH_MidiEvent* midi_out,
                                       int midi_out_capacity,
                                       int* num_midi_out,
                                       MH_SysExPool* pool)
{
    return processBlockImpl(p, inputs, outputs, nullptr, nframes,
                            midi_in, num_midi_in,
                            midi_out, midi_out_capacity, num_midi_out, pool);
}

extern "C" int mh_get_midi_out_dropped(MH_Plugin* p)
{
    return p ? p->midiOutDropped : 0;
}

extern "C" int mh_get_sysex_dropped(MH_Plugin* p)
{
    return p ? p->sysexDropped : 0;
}



extern "C" int mh_reset(MH_Plugin* p)
{
    if (!p || !p->inst) return 0;
    return runOnMsg([&]() -> int
    {
        std::lock_guard<std::mutex> lock(p->stateMutex);
        if (isLv2(p))
        {
            // JUCE's LV2 instance has no reset(). LV2 resets a plugin on
            // activate, which JUCE reaches only through prepareToPlay; it
            // carries state across from the ports, hence the flush.
            flushLv2Params(p);
            p->inst->releaseResources();
            p->inst->setRateAndBufferSizeDetails(p->sampleRate, p->maxBlockSize);
            p->inst->prepareToPlay(p->sampleRate, p->maxBlockSize);
        }
        else
            p->inst->reset();
        return 1;
    });
}

extern "C" int mh_set_non_realtime(MH_Plugin* p, int non_realtime)
{
    if (!p || !p->inst) return 0;
    return runOnMsg([&]() -> int
    {
        std::lock_guard<std::mutex> lock(p->stateMutex);
        p->inst->setNonRealtime(non_realtime != 0);
        return 1;
    });
}

// Populate a format manager with the supported plugin formats. Building the
// LV2 format costs about 23 ms (a lilv world, its spec bundles written to a
// temporary folder); the others cost nothing measurable. One-shot calls that
// cannot involve LV2 skip it. A shared LV2 format is not used: lilv ignores a
// second bundle declaring a plugin URI it already holds.
static void initFormatManager(AudioPluginFormatManager& fm, bool withLv2 = true)
{
    fm.addFormat(std::make_unique<VST3Format>());
   #if JUCE_MAC
    fm.addFormat(std::make_unique<AUFormat>());
   #endif
    // Before LV2: lilv prints errors for any bundle it is handed, and the
    // first format that recognises a file wins.
    fm.addFormat(minihost::clapfmt::createFormat());
   #if JUCE_PLUGINHOST_LV2
    if (withLv2)
        fm.addFormat(std::make_unique<LV2Format>());
   #else
    (void) withLv2;
   #endif
}

// JUCE's LV2PluginFormat::fileMightContainThisPluginType: a ".lv2" suffix or a
// URI scheme (RFC 3986: ALPHA *( ALPHA / DIGIT / "+" / "-" / "." ) ":"). An
// absolute path needs the suffix: JUCE reads "C:" in a Windows path as a scheme.
static bool mightBeLv2(const char* path)
{
    if (path == nullptr) return false;
    const String s = String::fromUTF8(path);
    if (s.endsWith(".lv2")) return true;
    if (File::isAbsolutePath(s)) return false;
    if (s.isEmpty() || ! CharacterFunctions::isLetter(s[0])) return false;
    for (int i = 1; i < s.length(); ++i)
    {
        const auto c = s[i];
        if (c == ':') return true;
        if (! (CharacterFunctions::isLetterOrDigit(c) || c == '+' || c == '-' || c == '.'))
            return false;
    }
    return false;
}

// Internal probe using an existing format manager (avoids recreating one per call).
static int probeOnThisThread(AudioPluginFormatManager& fm,
                             const char* plugin_path,
                             MH_PluginDesc* out_desc,
                             char* err_buf,
                             size_t err_buf_size)
{
    if (!plugin_path || plugin_path[0] == '\0')
    {
        setErr(err_buf, err_buf_size, "plugin_path is empty");
        return 0;
    }

    if (!out_desc)
    {
        setErr(err_buf, err_buf_size, "out_desc is null");
        return 0;
    }

    std::memset(out_desc, 0, sizeof(MH_PluginDesc));

    File f(String::fromUTF8(plugin_path));
    if (!f.exists())
    {
        setErr(err_buf, err_buf_size, "Plugin file does not exist: " + f.getFullPathName());
        return 0;
    }

    PluginDescription desc;
    bool found = false;
    String formatName;

    for (int i = 0; i < fm.getNumFormats(); ++i)
    {
        auto* format = fm.getFormat(i);
        OwnedArray<PluginDescription> types;
        format->findAllTypesForFile(types, f.getFullPathName());

        if (types.size() > 0)
        {
            desc = *types[0];
            formatName = format->getName();
            found = true;
            break;
        }
    }

    if (!found)
    {
        setErr(err_buf, err_buf_size, "No compatible plugin types found for file: " + f.getFullPathName());
        return 0;
    }

    std::snprintf(out_desc->name, sizeof(out_desc->name), "%s", desc.name.toRawUTF8());
    std::snprintf(out_desc->vendor, sizeof(out_desc->vendor), "%s", desc.manufacturerName.toRawUTF8());
    std::snprintf(out_desc->version, sizeof(out_desc->version), "%s", desc.version.toRawUTF8());
    std::snprintf(out_desc->format, sizeof(out_desc->format), "%s", formatName.toRawUTF8());

    std::snprintf(out_desc->unique_id, sizeof(out_desc->unique_id), "%08X", desc.uniqueId);

    // accepts_midi/produces_midi are a best-effort heuristic at probe time.
    // JUCE's PluginDescription does not expose dedicated MIDI-input/output
    // flags in this version, so the value is conservatively derived from
    // isInstrument (instruments accept MIDI). MIDI effects, MIDI generators,
    // and analyzer plugins are NOT correctly classified by this heuristic.
    // Callers needing authoritative values must call mh_open + mh_get_info,
    // which queries the instantiated plugin directly.
    out_desc->accepts_midi = desc.isInstrument ? 1 : 0;
    out_desc->produces_midi = 0;
    out_desc->num_inputs = desc.numInputChannels;
    out_desc->num_outputs = desc.numOutputChannels;

    return 1;
}

// Probing is thread-affine on macOS: AudioUnit instantiation, which is what
// findAllTypesForFile does to read a description, dispatches to the message
// thread and waits. Our message thread services its own task queue and does
// not pump JUCE's dispatch loop, so a probe issued from any other thread waits
// on a dispatch nothing will run -- a hang, not a slow path. Going through
// runOnMsg puts the probe on the message thread, where the dispatch is inline.
// Runs inline (as it always did) when no message thread is enabled, and when
// the caller is already on it.
static int probeWithFm(AudioPluginFormatManager& fm,
                       const char* plugin_path,
                       MH_PluginDesc* out_desc,
                       char* err_buf,
                       size_t err_buf_size)
{
    return runOnMsg([&]() -> int
    {
        return probeOnThisThread(fm, plugin_path, out_desc, err_buf, err_buf_size);
    });
}

// A format manager shared across calls (a session, or one scan) keeps one lilv
// world, and lilv ignores a second bundle declaring a plugin URI it already
// holds, so that bundle is not found. Retrying it in a private world finds it.
// Unloading the first bundle instead would let lilv repoint the plugin object
// that the first bundle's live instances use at the second bundle's binary.
static bool isLv2Bundle(const char* path)
{
    return path != nullptr && File(String::fromUTF8(path)).hasFileExtension(".lv2");
}

static std::pair<int64, int64> bundleStamp(const File& bundle)
{
    int64 latest = bundle.getLastModificationTime().toMilliseconds(), size = 0;
    for (const auto& e : RangedDirectoryIterator(bundle, true, "*", File::findFiles))
    {
        latest = jmax(latest, e.getModificationTime().toMilliseconds());
        size += e.getFileSize();
    }
    return { latest, size };
}

// The same over a bundle's non-ttl files: its code.
static std::pair<int64, int64> codeStamp(const File& bundle)
{
    int64 latest = 0, size = 0;
    for (const auto& e : RangedDirectoryIterator(bundle, true, "*", File::findFiles))
        if (! e.getFile().hasFileExtension(".ttl"))
        {
            latest = jmax(latest, e.getModificationTime().toMilliseconds());
            size += e.getFileSize();
        }
    return { latest, size };
}

// lilv reads a plugin's data once, and reloading its bundle adds triples to
// the old ones. A bundle changed since this world first read it goes private.
static bool sharedWorldMayServe(MH_Session& s, const char* path)
{
    if (! isLv2Bundle(path)) return true;
    const File bundle(String::fromUTF8(path));
    const auto now = bundleStamp(bundle);
    const auto [it, added] = s.lv2Stamps.emplace(bundle.getFullPathName().toStdString(), now);
    return added || it->second == now;
}

// Caller holds s.mtx.
static int probeWithSession(MH_Session& s,
                            const char* plugin_path,
                            MH_PluginDesc* out_desc,
                            char* err_buf,
                            size_t err_buf_size)
{
    if (sharedWorldMayServe(s, plugin_path)
        && probeWithFm(s.fm, plugin_path, out_desc, err_buf, err_buf_size))
        return 1;
    if (! isLv2Bundle(plugin_path))
        return 0;
    AudioPluginFormatManager own;
    initFormatManager(own);
    return probeWithFm(own, plugin_path, out_desc, err_buf, err_buf_size);
}

#if JUCE_PLUGINHOST_LV2
// Serves one-shot probes, opens and scans of LV2 bundles: building the LV2
// format costs about 23 ms. Sharing a world with live instances relies on the
// MINIHOST_LV2_KEEP_LOADED lilv patch (scripts/download_juce.py). Destroyed at
// exit, which deletes JUCE's temporary LV2 spec folder.
static MH_Session& sharedLv2Session()
{
    struct Shared : MH_Session { Shared() { initFormatManager(fm); } };
    static Shared s;
    return s;
}
#endif

extern "C" int mh_probe(const char* plugin_path,
                        MH_PluginDesc* out_desc,
                        char* err_buf,
                        size_t err_buf_size)
{
   #if JUCE_PLUGINHOST_LV2
    if (isLv2Bundle(plugin_path))
    {
        auto& s = sharedLv2Session();
        std::lock_guard<std::mutex> lock(s.mtx);
        return probeWithSession(s, plugin_path, out_desc, err_buf, err_buf_size);
    }
   #endif
    AudioPluginFormatManager fm;
    initFormatManager(fm, mightBeLv2(plugin_path));
    return probeWithFm(fm, plugin_path, out_desc, err_buf, err_buf_size);
}

static Array<File> findPluginFiles(const File& dir)
{
    Array<File> files;
    // A .vst3 is a bundle directory on macOS, but on Windows and Linux it is
    // very often a single shared library file -- searching only for
    // directories made every such plugin invisible to scanning.
    dir.findChildFiles(files, File::findFilesAndDirectories, true, "*.vst3");
   #if JUCE_MAC
    dir.findChildFiles(files, File::findDirectories, true, "*.component");
   #endif
   #if JUCE_PLUGINHOST_LV2
    dir.findChildFiles(files, File::findDirectories, true, "*.lv2");
   #endif
    // CLAP: a bundle directory on macOS, a single file elsewhere.
    dir.findChildFiles(files, File::findFilesAndDirectories, true, "*.clap");
    return files;
}

// Caller holds s.mtx.
static int probePluginFiles(MH_Session& s,
                            const Array<File>& files,
                            MH_ScanCallback callback,
                            void* user_data)
{
    int count = 0;
    for (const auto& pluginFile : files)
    {
        MH_PluginDesc desc;
        char errBuf[256];
        const auto path = pluginFile.getFullPathName();
        if (probeWithSession(s, path.toRawUTF8(), &desc, errBuf, sizeof(errBuf)))
        {
            std::snprintf(desc.path, sizeof(desc.path), "%s", path.toRawUTF8());
            callback(&desc, user_data);
            ++count;
        }
    }
    return count;
}

extern "C" int mh_param_to_text(MH_Plugin* p, int index, float value, char* buf, size_t buf_size)
{
    if (!p || !p->inst || !buf || buf_size == 0 || !std::isfinite(value)) return 0;
    return runOnMsg([&]() -> int
    {
        std::lock_guard<std::mutex> lock(p->stateMutex);
        auto& params = p->inst->getParameters();
        if (index < 0 || index >= params.size()) return 0;

        auto* param = params.getUnchecked(index);
        value = jlimit(0.0f, 1.0f, value);

        // getText returns the display string for a given normalized value.
        String text = param->getText(value, static_cast<int>(buf_size) - 1);
        std::snprintf(buf, buf_size, "%s", text.toRawUTF8());
        return 1;
    });
}

extern "C" int mh_param_from_text(MH_Plugin* p, int index, const char* text, float* out_value)
{
    if (!p || !p->inst || !text || !out_value) return 0;
    return runOnMsg([&]() -> int
    {
        std::lock_guard<std::mutex> lock(p->stateMutex);
        auto& params = p->inst->getParameters();
        if (index < 0 || index >= params.size()) return 0;

        auto* param = params.getUnchecked(index);
        // getValueForText converts display string to normalized value.
        float value = param->getValueForText(String::fromUTF8(text));
        if (!std::isfinite(value)) return 0;
        *out_value = jlimit(0.0f, 1.0f, value);
        return 1;
    });
}

extern "C" int mh_get_num_programs(MH_Plugin* p)
{
    if (!p || !p->inst) return 0;
    return runOnMsg([&]() -> int
    {
        std::lock_guard<std::mutex> lock(p->stateMutex);
        return p->inst->getNumPrograms();
    });
}

extern "C" int mh_get_program_name(MH_Plugin* p, int index, char* buf, size_t buf_size)
{
    if (!p || !p->inst || !buf || buf_size == 0) return 0;
    return runOnMsg([&]() -> int
    {
        std::lock_guard<std::mutex> lock(p->stateMutex);
        int numPrograms = p->inst->getNumPrograms();
        if (index < 0 || index >= numPrograms) return 0;

        String name = p->inst->getProgramName(index);
        std::snprintf(buf, buf_size, "%s", name.toRawUTF8());
        return 1;
    });
}

extern "C" int mh_get_program(MH_Plugin* p)
{
    if (!p || !p->inst) return -1;
    return runOnMsg([&]() -> int
    {
        std::lock_guard<std::mutex> lock(p->stateMutex);
        return p->inst->getCurrentProgram();
    });
}

extern "C" int mh_set_program(MH_Plugin* p, int index)
{
    if (!p || !p->inst) return 0;
    return runOnMsg([&]() -> int
    {
        std::lock_guard<std::mutex> lock(p->stateMutex);
        int numPrograms = p->inst->getNumPrograms();
        if (index < 0 || index >= numPrograms) return 0;

        p->inst->setCurrentProgram(index);
        return 1;
    });
}

extern "C" int mh_get_num_buses(MH_Plugin* p, int is_input)
{
    if (!p || !p->inst) return 0;
    std::lock_guard<std::mutex> lock(p->stateMutex);
    return p->inst->getBusCount(is_input != 0);
}

extern "C" int mh_get_bus_info(MH_Plugin* p, int is_input, int bus_index, MH_BusInfo* out_info)
{
    if (!p || !p->inst || !out_info) return 0;
    std::lock_guard<std::mutex> lock(p->stateMutex);

    bool input = (is_input != 0);
    int numBuses = p->inst->getBusCount(input);
    if (bus_index < 0 || bus_index >= numBuses) return 0;

    auto* bus = p->inst->getBus(input, bus_index);
    if (!bus) return 0;

    // Clear output struct
    std::memset(out_info, 0, sizeof(MH_BusInfo));

    // Bus name
    String name = bus->getName();
    std::snprintf(out_info->name, sizeof(out_info->name), "%s", name.toRawUTF8());

    // Channel count
    out_info->num_channels = bus->getNumberOfChannels();

    // Is main bus (bus 0 is typically the main bus)
    out_info->is_main = (bus_index == 0) ? 1 : 0;

    // Is enabled
    out_info->is_enabled = bus->isEnabled() ? 1 : 0;

    return 1;
}

// Instantiation + configuration shared by the path-based and
// descriptor-based open paths. `p` already has sampleRate/maxBlockSize/path
// set; `desc` is a fully-resolved PluginDescription (from a file scan or a
// deserialized descriptor). Consumes `p`: returns it released on success,
// nullptr (with `p` freed) on failure. Format-agnostic -- createPluginInstance
// does not consult a file path, so this works for AU descriptors as-is.
// Largest max_block_size accepted at open. Buffers are sized from it up
// front: 2**31-1 used to open and reserve about 34 GB. Matches the audio
// device's period limit.
static constexpr int kMaxBlockSizeLimit = 1 << 20;

// Every open path ends in finishPluginFromDesc, so the checks live there.
// A rate of 0 or NaN used to open and render NaN; a negative one rendered.
static bool checkOpenArgs(double sample_rate, int max_block_size,
                          char* err_buf, size_t err_buf_size)
{
    if (!(std::isfinite(sample_rate) && sample_rate > 0.0))
    {
        setErr(err_buf, err_buf_size,
               "sample_rate must be a finite number > 0, got " + String(sample_rate));
        return false;
    }
    if (max_block_size < 1 || max_block_size > kMaxBlockSizeLimit)
    {
        setErr(err_buf, err_buf_size,
               "max_block_size must be in [1, " + String(kMaxBlockSizeLimit)
               + "], got " + String(max_block_size));
        return false;
    }
    return true;
}

static MH_Plugin* finishPluginFromDesc(AudioPluginFormatManager& fm,
                                       const PluginDescription& desc,
                                       std::unique_ptr<MH_Plugin> p,
                                       double sample_rate,
                                       int max_block_size,
                                       int main_in_ch,
                                       int main_out_ch,
                                       int sidechain_in_ch,
                                       char* err_buf,
                                       size_t err_buf_size)
{
    if (!checkOpenArgs(sample_rate, max_block_size, err_buf, err_buf_size))
        return nullptr;

    String createErr;
    std::unique_ptr<AudioPluginInstance> inst(
        fm.createPluginInstance(desc, sample_rate, max_block_size, createErr)
    );

    if (! inst)
    {
        setErr(err_buf, err_buf_size, "createPluginInstance failed: " + createErr);
        return nullptr;
    }

    // Extended bus/channel layout with sidechain
    tryConfigureBusesEx(*inst, main_in_ch, main_out_ch, sidechain_in_ch);

    p->supportsDouble = inst->supportsDoublePrecisionProcessing();

    // Determine actual sidechain channels
    p->sidechainCh = 0;
    if (sidechain_in_ch > 0 && inst->getBusCount(true) > 1)
    {
        auto* scBus = inst->getBus(true, 1);
        if (scBus && scBus->isEnabled())
        {
            p->sidechainCh = scBus->getNumberOfChannels();
        }
    }

    inst->setRateAndBufferSizeDetails(sample_rate, max_block_size);
    inst->prepareToPlay(sample_rate, max_block_size);

    // Main bus only. tryConfigureBusesEx calls enableAllBuses(), so a plugin
    // with a sidechain or aux input bus reports more total input channels than
    // the caller is expected to supply; those extra channels are fed silence by
    // the process* functions, and filled by mh_process_sidechain.
    int mainIn = 0;
    if (inst->getBusCount(true) > 0)
    {
        if (auto* mainBus = inst->getBus(true, 0))
            mainIn = mainBus->isEnabled() ? mainBus->getNumberOfChannels() : 0;
    }
    p->mainInCh  = jmax(0, mainIn);
    p->totalInCh = jmax(0, inst->getTotalNumInputChannels());
    p->outCh     = jmax(0, inst->getTotalNumOutputChannels());

    int totalProcessCh = jmax(1, jmax(p->totalInCh, p->outCh));
    p->processBuf.setSize(totalProcessCh, max_block_size, false, false, true);
    p->processBufD.setSize(totalProcessCh, max_block_size, false, false, true);

    p->playHead.sampleRate = sample_rate;
    inst->setPlayHead(&p->playHead);

    p->inst = std::move(inst);
    p->inst->addListener(&p->listener);
    return p.release();
}

// Descriptor-based construction core. Deserializes a PluginDescription from
// its XML (JUCE createXml() form) and instantiates it -- no file path
// required, so AudioUnits (identified only by an AU id) load through here.
static MH_Plugin* createPluginFromDescXml_impl(AudioPluginFormatManager& fm,
                                      const char* pd_xml,
                                      double sample_rate,
                                      int max_block_size,
                                      int main_in_ch,
                                      int main_out_ch,
                                      int sidechain_in_ch,
                                      char* err_buf,
                                      size_t err_buf_size)
{
    if (pd_xml == nullptr || pd_xml[0] == '\0')
    {
        setErr(err_buf, err_buf_size, "descriptor XML is empty");
        return nullptr;
    }

    std::unique_ptr<XmlElement> xml(juce::parseXML(String::fromUTF8(pd_xml)).release());
    if (xml == nullptr)
    {
        setErr(err_buf, err_buf_size, "descriptor XML parse failed");
        return nullptr;
    }

    PluginDescription desc;
    if (! desc.loadFromXml(*xml))
    {
        setErr(err_buf, err_buf_size, "descriptor loadFromXml failed");
        return nullptr;
    }

    std::unique_ptr<MH_Plugin> p(new MH_Plugin());
    p->sampleRate = sample_rate;
    p->maxBlockSize = max_block_size;
    p->path = desc.fileOrIdentifier.toStdString();  // for mh_get_path continuity

    return finishPluginFromDesc(fm, desc, std::move(p), sample_rate,
                                max_block_size, main_in_ch, main_out_ch,
                                sidechain_in_ch, err_buf, err_buf_size);
}

// Plugin-construction core. Takes an already-initialized format manager
// (caller's responsibility) so a session can pass its shared manager.
static MH_Plugin* createPluginWithFm_impl(AudioPluginFormatManager& fm,
                                      const char* plugin_path,
                                      double sample_rate,
                                      int max_block_size,
                                      int main_in_ch,
                                      int main_out_ch,
                                      int sidechain_in_ch,
                                      char* err_buf,
                                      size_t err_buf_size)
{
    if (plugin_path == nullptr || plugin_path[0] == '\0')
    {
        setErr(err_buf, err_buf_size, "plugin_path is empty");
        return nullptr;
    }

    std::unique_ptr<MH_Plugin> p(new MH_Plugin());
    p->sampleRate = sample_rate;
    p->maxBlockSize = max_block_size;
    p->path = plugin_path;

    File f(String::fromUTF8(plugin_path));
    if (! f.exists())
    {
        setErr(err_buf, err_buf_size, "Plugin file does not exist: " + f.getFullPathName());
        return nullptr;
    }

    PluginDescription desc;
    String err;
    if (! findFirstTypeForFile(fm, f, desc, err))
    {
        setErr(err_buf, err_buf_size, err);
        return nullptr;
    }

    return finishPluginFromDesc(fm, desc, std::move(p), sample_rate,
                                max_block_size, main_in_ch, main_out_ch,
                                sidechain_in_ch, err_buf, err_buf_size);
}

// Thread-marshaling wrapper: run construction on the JUCE plugin thread when
// enabled, else inline on the caller's thread (default when disabled).
static MH_Plugin* createPluginWithFm(AudioPluginFormatManager& fm,
                                     const char* plugin_path,
                                     double sample_rate,
                                     int max_block_size,
                                     int main_in_ch,
                                     int main_out_ch,
                                     int sidechain_in_ch,
                                     char* err_buf,
                                     size_t err_buf_size)
{
    // Lazily bring up the plugin thread on the first *real* load, but only if
    // the plugin actually exists. This keeps a process that never
    // successfully loads a plugin -- e.g. CI, or an app probing a bad path --
    // from ever creating the JUCE MessageManager (which otherwise leaves a
    // thread + MessageManager alive that deadlocks process exit on Linux).
    // A nonexistent path then fails fast, inline, exactly as before.
    const bool pluginExists =
        plugin_path && plugin_path[0] != '\0'
        && juce::File(juce::String::fromUTF8(plugin_path)).exists();
    if (pluginExists)
        MinihostMessageThread::instance().init();

    MH_Plugin* result = nullptr;
    MinihostMessageThread::instance().run([&]()
    {
        result = createPluginWithFm_impl(fm, plugin_path, sample_rate,
                                         max_block_size, main_in_ch, main_out_ch,
                                         sidechain_in_ch, err_buf, err_buf_size);
    });
    return result;
}

static MH_Plugin* openWithSessionOrOwn(MH_Session& s,
                                       const char* plugin_path,
                                       double sample_rate,
                                       int max_block_size,
                                       int main_in_ch,
                                       int main_out_ch,
                                       int sidechain_in_ch,
                                       char* err_buf,
                                       size_t err_buf_size)
{
    if (sharedWorldMayServe(s, plugin_path))
        if (auto* p = createPluginWithFm(s.fm, plugin_path, sample_rate, max_block_size,
                                         main_in_ch, main_out_ch, sidechain_in_ch,
                                         err_buf, err_buf_size))
            return p;
    if (! isLv2Bundle(plugin_path))
        return nullptr;
    // The instance keeps its private world alive.
    AudioPluginFormatManager own;
    initFormatManager(own);
    return createPluginWithFm(own, plugin_path, sample_rate, max_block_size,
                              main_in_ch, main_out_ch, sidechain_in_ch,
                              err_buf, err_buf_size);
}

// Caller holds s.mtx. See probeWithSession and Lv2OpenBundles.
static MH_Plugin* openWithSession(MH_Session& s,
                                  const char* plugin_path,
                                  double sample_rate,
                                  int max_block_size,
                                  int main_in_ch,
                                  int main_out_ch,
                                  int sidechain_in_ch,
                                  char* err_buf,
                                  size_t err_buf_size)
{
    std::string key;
    std::pair<int64, int64> stamp;
    if (isLv2Bundle(plugin_path))
    {
        const File bundle(String::fromUTF8(plugin_path));
        key = bundle.getFullPathName().toStdString();
        stamp = codeStamp(bundle);
        auto& r = Lv2OpenBundles::get();
        std::lock_guard<std::mutex> lock(r.m);
        const auto it = r.byPath.find(key);
        if (it != r.byPath.end() && it->second.stamp != stamp)
        {
            setErr(err_buf, err_buf_size,
                   "LV2 binary changed while " + String(it->second.open)
                   + " instance(s) from this bundle are open; close them first, or the"
                     " old code would run: " + String::fromUTF8(plugin_path));
            return nullptr;
        }
    }
    auto* p = openWithSessionOrOwn(s, plugin_path, sample_rate, max_block_size,
                                   main_in_ch, main_out_ch, sidechain_in_ch,
                                   err_buf, err_buf_size);
    if (p != nullptr && ! key.empty())
    {
        auto& r = Lv2OpenBundles::get();
        std::lock_guard<std::mutex> lock(r.m);
        auto& e = r.byPath[key];
        if (e.open == 0) e.stamp = stamp;
        ++e.open;
        p->lv2Bundle = key;
    }
    return p;
}

extern "C" MH_Plugin* mh_open_ex(const char* plugin_path,
                                 double sample_rate,
                                 int max_block_size,
                                 int main_in_ch,
                                 int main_out_ch,
                                 int sidechain_in_ch,
                                 char* err_buf,
                                 size_t err_buf_size)
{
   #if JUCE_PLUGINHOST_LV2
    if (isLv2Bundle(plugin_path))
    {
        auto& s = sharedLv2Session();
        std::lock_guard<std::mutex> lock(s.mtx);
        return openWithSession(s, plugin_path, sample_rate, max_block_size,
                               main_in_ch, main_out_ch, sidechain_in_ch,
                               err_buf, err_buf_size);
    }
   #endif
    // Non-session entry point: build a one-shot format manager local
    // to this call. Callers wanting to amortize the registration cost
    // across many loads should use mh_session_open instead.
    AudioPluginFormatManager fm;
    initFormatManager(fm, mightBeLv2(plugin_path));
    return createPluginWithFm(fm, plugin_path, sample_rate, max_block_size,
                               main_in_ch, main_out_ch, sidechain_in_ch,
                               err_buf, err_buf_size);
}

// Descriptor-based thread-marshaling wrapper. Unlike the path-based wrapper,
// there is no file to test for existence, and AU instantiation genuinely
// needs the JUCE message thread, so always bring it up before constructing.
static MH_Plugin* createPluginFromDescWithFm(AudioPluginFormatManager& fm,
                                             const char* pd_xml,
                                             double sample_rate,
                                             int max_block_size,
                                             int main_in_ch,
                                             int main_out_ch,
                                             int sidechain_in_ch,
                                             char* err_buf,
                                             size_t err_buf_size)
{
    MinihostMessageThread::instance().init();

    MH_Plugin* result = nullptr;
    MinihostMessageThread::instance().run([&]()
    {
        result = createPluginFromDescXml_impl(fm, pd_xml, sample_rate,
                                              max_block_size, main_in_ch,
                                              main_out_ch, sidechain_in_ch,
                                              err_buf, err_buf_size);
    });
    return result;
}

extern "C" MH_Plugin* mh_open_desc(const char* pd_xml,
                                   double sample_rate,
                                   int max_block_size,
                                   int requested_in_ch,
                                   int requested_out_ch,
                                   char* err_buf,
                                   size_t err_buf_size)
{
    // One-shot format manager local to this call (mirrors mh_open_ex). A
    // descriptor that does not parse keeps LV2; the open reports the error.
    bool withLv2 = true;
    if (pd_xml != nullptr)
        if (auto xml = juce::parseXML(String::fromUTF8(pd_xml)))
        {
            PluginDescription d;
            if (d.loadFromXml(*xml))
                withLv2 = d.pluginFormatName == "LV2";
        }
    AudioPluginFormatManager fm;
    initFormatManager(fm, withLv2);
    return createPluginFromDescWithFm(fm, pd_xml, sample_rate, max_block_size,
                                      requested_in_ch, requested_out_ch,
                                      /*sidechain_in_ch=*/0,
                                      err_buf, err_buf_size);
}

extern "C" int mh_process_sidechain(MH_Plugin* p,
                                    const float* const* main_in,
                                    float* const* main_out,
                                    const float* const* sidechain_in,
                                    int nframes)
{
    return processBlockImpl(p, main_in, main_out, sidechain_in, nframes,
                            nullptr, 0, nullptr, 0, nullptr, nullptr);
}

extern "C" int mh_process_sidechain_midi_io(MH_Plugin* p,
                                            const float* const* main_in,
                                            float* const* main_out,
                                            const float* const* sidechain_in,
                                            int nframes,
                                            const MH_MidiEvent* midi_in,
                                            int num_midi_in,
                                            MH_MidiEvent* midi_out,
                                            int midi_out_capacity,
                                            int* num_midi_out)
{
    return processBlockImpl(p, main_in, main_out, sidechain_in, nframes,
                            midi_in, num_midi_in,
                            midi_out, midi_out_capacity, num_midi_out,
                            nullptr);
}

extern "C" int mh_process_sidechain_midi_io_pool(MH_Plugin* p,
                                                 const float* const* main_in,
                                                 float* const* main_out,
                                                 const float* const* sidechain_in,
                                                 int nframes,
                                                 const MH_MidiEvent* midi_in,
                                                 int num_midi_in,
                                                 MH_MidiEvent* midi_out,
                                                 int midi_out_capacity,
                                                 int* num_midi_out,
                                                 MH_SysExPool* pool)
{
    return processBlockImpl(p, main_in, main_out, sidechain_in, nframes,
                            midi_in, num_midi_in,
                            midi_out, midi_out_capacity, num_midi_out, pool);
}

extern "C" int mh_get_sidechain_channels(MH_Plugin* p)
{
    if (!p) return 0;
    return p->sidechainCh;
}

extern "C" int mh_check_buses_layout(MH_Plugin* p,
                                     const int* input_channels, int num_input_buses,
                                     const int* output_channels, int num_output_buses)
{
    if (!p || !p->inst) return 0;
    std::lock_guard<std::mutex> lock(p->stateMutex);

    AudioProcessor::BusesLayout layout;

    for (int i = 0; i < num_input_buses; ++i)
    {
        int ch = (input_channels && i < num_input_buses) ? input_channels[i] : 0;
        layout.inputBuses.add(AudioChannelSet::canonicalChannelSet(ch));
    }

    for (int i = 0; i < num_output_buses; ++i)
    {
        int ch = (output_channels && i < num_output_buses) ? output_channels[i] : 0;
        layout.outputBuses.add(AudioChannelSet::canonicalChannelSet(ch));
    }

    return p->inst->checkBusesLayoutSupported(layout) ? 1 : 0;
}

extern "C" int mh_set_change_callback(MH_Plugin* p, MH_ChangeCallback cb, void* user_data)
{
    if (!p) return 0;
    p->listener.changeUserData.store(user_data, std::memory_order_relaxed);
    p->listener.changeCb.store(cb, std::memory_order_release);
    return 1;
}

extern "C" int mh_set_param_rt(MH_Plugin* p, int index, float normalized_0_1)
{
    if (!p || !p->inst) return 0;
    if (!std::isfinite(normalized_0_1)) return 0;
    auto& params = p->inst->getParameters();
    if (index < 0 || index >= params.size()) return 0;

    // setValue() only: setValueNotifyingHost() additionally takes JUCE's
    // listenerLock and runs every listener inline, which on the audio thread
    // means blocking behind control-thread work and arbitrary plugin code.
    const float value = jlimit(0.0f, 1.0f, normalized_0_1);
    params.getUnchecked(index)->setValue(value);

    // Deliver our own value callback anyway -- two atomic loads and a call
    // into a caller that is documented as audio-thread-safe. Skipping JUCE's
    // dispatch must not mean a host that registered a callback stops seeing
    // automation; only the plugin's own listeners are bypassed.
    if (auto cb = p->listener.paramValueCb.load(std::memory_order_acquire))
        cb(p, index, value,
           p->listener.paramValueUserData.load(std::memory_order_relaxed));
    return 1;
}
extern "C" int mh_set_param_value_callback(MH_Plugin* p, MH_ParamValueCallback cb, void* user_data)
{
    if (!p) return 0;
    p->listener.paramValueUserData.store(user_data, std::memory_order_relaxed);
    p->listener.paramValueCb.store(cb, std::memory_order_release);
    return 1;
}

extern "C" int mh_set_param_gesture_callback(MH_Plugin* p, MH_ParamGestureCallback cb, void* user_data)
{
    if (!p) return 0;
    p->listener.paramGestureUserData.store(user_data, std::memory_order_relaxed);
    p->listener.paramGestureCb.store(cb, std::memory_order_release);
    return 1;
}

extern "C" int mh_begin_param_gesture(MH_Plugin* p, int index)
{
    if (!p || !p->inst) return 0;
    std::lock_guard<std::mutex> lock(p->stateMutex);
    auto& params = p->inst->getParameters();
    if (index < 0 || index >= params.size()) return 0;
    params.getUnchecked(index)->beginChangeGesture();
    return 1;
}

extern "C" int mh_end_param_gesture(MH_Plugin* p, int index)
{
    if (!p || !p->inst) return 0;
    std::lock_guard<std::mutex> lock(p->stateMutex);
    auto& params = p->inst->getParameters();
    if (index < 0 || index >= params.size()) return 0;
    params.getUnchecked(index)->endChangeGesture();
    return 1;
}

extern "C" int mh_get_program_state_size(MH_Plugin* p)
{
    if (!p || !p->inst) return 0;
    return runOnMsg([&]() -> int
    {
        std::lock_guard<std::mutex> lock(p->stateMutex);
        flushLv2Params(p);
        MemoryBlock mb;
        p->inst->getCurrentProgramStateInformation(mb);
        return (int) mb.getSize();
    });
}

extern "C" int mh_get_program_state(MH_Plugin* p, void* buffer, int buffer_size)
{
    if (!p || !p->inst || !buffer || buffer_size <= 0) return 0;
    return runOnMsg([&]() -> int
    {
        std::lock_guard<std::mutex> lock(p->stateMutex);
        flushLv2Params(p);
        MemoryBlock mb;
        p->inst->getCurrentProgramStateInformation(mb);

        if ((int) mb.getSize() > buffer_size)
            return 0;

        std::memcpy(buffer, mb.getData(), mb.getSize());
        return 1;
    });
}

extern "C" int mh_set_program_state(MH_Plugin* p, const void* data, int data_size)
{
    if (!p || !p->inst || !data || data_size <= 0) return 0;
    return runOnMsg([&]() -> int
    {
        std::lock_guard<std::mutex> lock(p->stateMutex);

        // Same silent-rejection problem as mh_set_state; same observation.
        auto& params = p->inst->getParameters();
        std::vector<float> paramsBefore((size_t) params.size());
        for (int i = 0; i < params.size(); ++i)
            paramsBefore[(size_t) i] = params.getUnchecked(i)->getValue();
        MemoryBlock stateBefore;
        p->inst->getCurrentProgramStateInformation(stateBefore);

        p->inst->setCurrentProgramStateInformation(data, data_size);

        auto& paramsNow = p->inst->getParameters();
        if (paramsNow.size() != (int) paramsBefore.size())
            return 1;
        for (int i = 0; i < paramsNow.size(); ++i)
            if (paramsNow.getUnchecked(i)->getValue() != paramsBefore[(size_t) i])
                return 1;

        MemoryBlock stateAfter;
        p->inst->getCurrentProgramStateInformation(stateAfter);
        if (stateAfter != stateBefore)
            return 1;
        return stateBefore.matches(data, (size_t) data_size) ? 1 : 0;
    });
}

extern "C" int mh_set_sample_rate(MH_Plugin* p, double new_sample_rate)
{
    if (!p || !p->inst) return 0;
    // Reject obviously invalid rates up front; common SR range is 8000-384000.
    // We don't enforce a hard upper bound (some plugins support 768 kHz) but
    // negative/zero/NaN/inf must fail fast.
    if (!(std::isfinite(new_sample_rate) && new_sample_rate > 0.0)) return 0;

    return runOnMsg([&]() -> int
    {
    std::lock_guard<std::mutex> lock(p->stateMutex);

    // Save current state (both blob and individual param values as fallback)
    MemoryBlock stateData;
    p->inst->getStateInformation(stateData);

    auto& params = p->inst->getParameters();
    std::vector<float> paramValues(params.size());
    for (int i = 0; i < (int)params.size(); ++i)
        paramValues[i] = params[i]->getValue();

    // Release current resources
    p->inst->releaseResources();

    // Update sample rate
    p->sampleRate = new_sample_rate;
    p->playHead.sampleRate = new_sample_rate;

    // Re-prepare with new sample rate
    p->inst->setRateAndBufferSizeDetails(new_sample_rate, p->maxBlockSize);
    p->inst->prepareToPlay(new_sample_rate, p->maxBlockSize);

    // Verify the plugin actually accepted the rate. JUCE's prepareToPlay is
    // void, so detection is via getSampleRate() reflecting back. If the
    // plugin internally clamped or ignored the request, fail loudly so the
    // caller doesn't silently process at the wrong rate.
    double actual = p->inst->getSampleRate();
    if (std::abs(actual - new_sample_rate) > 0.5)
    {
        // Best-effort recovery: re-prepare at whatever the plugin reports,
        // and roll back our own bookkeeping so subsequent process calls
        // match reality.
        p->sampleRate = actual;
        p->playHead.sampleRate = actual;
        return 0;
    }

    // Restore state from blob
    if (stateData.getSize() > 0)
    {
        p->inst->setStateInformation(stateData.getData(), static_cast<int>(stateData.getSize()));
    }

    // Fix up any parameters that the state blob didn't restore correctly
    for (int i = 0; i < (int)params.size(); ++i)
    {
        float current = params[i]->getValue();
        float diff = current - paramValues[i];
        if (diff > 1e-6f || diff < -1e-6f)
            params[i]->setValueNotifyingHost(paramValues[i]);
    }

    return 1;
    });
}

extern "C" double mh_get_sample_rate(MH_Plugin* p)
{
    if (!p) return 0.0;
    return p->sampleRate;
}

extern "C" int mh_get_max_block_size(MH_Plugin* p)
{
    if (!p) return 0;
    return p->maxBlockSize;
}

extern "C" int mh_scan_directory(const char* directory_path,
                                 MH_ScanCallback callback,
                                 void* user_data)
{
    if (!directory_path || directory_path[0] == '\0' || !callback)
        return -1;

    File dir(String::fromUTF8(directory_path));
    if (!dir.exists() || !dir.isDirectory())
        return -1;

    // The shared LV2 world if there is an LV2 bundle to probe, else a
    // format manager without LV2 for this scan.
    const auto files = findPluginFiles(dir);
   #if JUCE_PLUGINHOST_LV2
    if (std::any_of(files.begin(), files.end(),
                    [](const File& f) { return f.hasFileExtension(".lv2"); }))
    {
        auto& s = sharedLv2Session();
        std::lock_guard<std::mutex> lock(s.mtx);
        return probePluginFiles(s, files, callback, user_data);
    }
   #endif
    MH_Session local;
    initFormatManager(local.fm, false);
    return probePluginFiles(local, files, callback, user_data);
}

extern "C" int mh_supports_double(MH_Plugin* p)
{
    if (!p || !p->inst) return 0;
    return p->supportsDouble ? 1 : 0;
}

extern "C" int mh_get_processing_precision(MH_Plugin* p)
{
    if (!p || !p->inst) return MH_PRECISION_SINGLE;
    return p->inst->getProcessingPrecision() == AudioProcessor::doublePrecision
        ? MH_PRECISION_DOUBLE : MH_PRECISION_SINGLE;
}

extern "C" int mh_set_processing_precision(MH_Plugin* p, int precision)
{
    if (!p || !p->inst) return 0;
    if (precision != MH_PRECISION_SINGLE && precision != MH_PRECISION_DOUBLE) return 0;

    return runOnMsg([&]() -> int
    {
    // Double precision requires plugin support
    if (precision == MH_PRECISION_DOUBLE && !p->supportsDouble)
        return 0;

    std::lock_guard<std::mutex> lock(p->stateMutex);

    auto newPrecision = (precision == MH_PRECISION_DOUBLE)
        ? AudioProcessor::doublePrecision
        : AudioProcessor::singlePrecision;

    // Skip if already at the requested precision
    if (p->inst->getProcessingPrecision() == newPrecision)
        return 1;

    // Save state, release, set precision, re-prepare, restore state
    MemoryBlock stateData;
    p->inst->getStateInformation(stateData);

    p->inst->releaseResources();
    p->inst->setProcessingPrecision(newPrecision);
    p->inst->setRateAndBufferSizeDetails(p->sampleRate, p->maxBlockSize);
    p->inst->prepareToPlay(p->sampleRate, p->maxBlockSize);

    // Verify the plugin actually switched precision. setProcessingPrecision
    // is a request, not a guarantee -- some plugins decline doublePrecision
    // even after supportsDoublePrecisionProcessing() returns true (e.g.,
    // when an internal DSP unit only has a float code path). Surface the
    // mismatch instead of silently processing at the wrong precision.
    if (p->inst->getProcessingPrecision() != newPrecision)
    {
        // Plugin is now in some other (its preferred) precision; restore
        // state so we leave it consistent before returning failure.
        if (stateData.getSize() > 0)
            p->inst->setStateInformation(stateData.getData(), static_cast<int>(stateData.getSize()));
        return 0;
    }

    if (stateData.getSize() > 0)
        p->inst->setStateInformation(stateData.getData(), static_cast<int>(stateData.getSize()));

    return 1;
    });
}

extern "C" int mh_set_track_properties(MH_Plugin* p, const char* name,
                                       int has_colour, unsigned int colour_argb)
{
    if (!p || !p->inst) return 0;
    // Thread-affine. A JUCE-built VST3 defers updateTrackProperties to
    // MessageManager::callAsync when the caller is not the message thread,
    // capturing the AudioProcessor* raw; the deferred call then runs after
    // mh_close has destroyed it. On the message thread the wrapper takes its
    // synchronous branch instead.
    return runOnMsg([&]() -> int
    {
    std::lock_guard<std::mutex> lock(p->stateMutex);

    AudioProcessor::TrackProperties props;

    if (name)
        props.name = String::fromUTF8(name);
    // else props.name stays as nullopt (cleared)

    if (has_colour)
        props.colourARGB = colour_argb;
    // else props.colourARGB stays as nullopt (cleared)

    p->inst->updateTrackProperties(props);
    return 1;
    });
}

extern "C" int mh_process_double(MH_Plugin* p,
                                 const double* const* inputs,
                                 double* const* outputs,
                                 int nframes)
{
    if (!p || !p->inst) return 0;
    if (nframes < 0 || nframes > p->maxBlockSize) return 0;

    // Both branches use persistent buffers (sized once in mh_open_ex) to
    // avoid heap allocation on the audio thread. setSize with
    // avoidReallocating=true updates the reported sample count without
    // reallocating because nframes <= maxBlockSize is already validated.
    if (p->supportsDouble)
    {
        auto& buf = p->processBufD;
        const int totalCh = buf.getNumChannels();
        const size_t bytes = sizeof(double) * (size_t)nframes;
        buf.setSize(totalCh, nframes, false, false, true);

        if (inputs)
        {
            for (int ch = 0; ch < p->mainInCh; ++ch)
                std::memcpy(buf.getWritePointer(ch), inputs[ch], bytes);
        }
        else
        {
            for (int ch = 0; ch < p->mainInCh; ++ch)
                std::memset(buf.getWritePointer(ch), 0, bytes);
        }
        for (int ch = p->mainInCh; ch < totalCh; ++ch)
            std::memset(buf.getWritePointer(ch), 0, bytes);

        p->midi.clear();
        p->inst->processBlock(buf, p->midi);

        if (outputs)
        {
            for (int ch = 0; ch < p->outCh; ++ch)
                std::memcpy(outputs[ch], buf.getReadPointer(ch), bytes);
        }
    }
    else
    {
        // Plugin only supports float; convert double <-> float through the
        // existing float processBuf.
        auto& buf = p->processBuf;
        const int totalCh = buf.getNumChannels();
        buf.setSize(totalCh, nframes, false, false, true);

        if (inputs)
        {
            for (int ch = 0; ch < p->mainInCh; ++ch)
            {
                auto* dest = buf.getWritePointer(ch);
                const double* src = inputs[ch];
                for (int i = 0; i < nframes; ++i)
                    dest[i] = static_cast<float>(src[i]);
            }
        }
        else
        {
            for (int ch = 0; ch < p->mainInCh; ++ch)
                std::memset(buf.getWritePointer(ch), 0,
                            sizeof(float) * (size_t)nframes);
        }
        for (int ch = p->mainInCh; ch < totalCh; ++ch)
            std::memset(buf.getWritePointer(ch), 0,
                        sizeof(float) * (size_t)nframes);

        p->midi.clear();
        p->inst->processBlock(buf, p->midi);

        if (outputs)
        {
            for (int ch = 0; ch < p->outCh; ++ch)
            {
                const auto* src = buf.getReadPointer(ch);
                double* dest = outputs[ch];
                for (int i = 0; i < nframes; ++i)
                    dest[i] = static_cast<double>(src[i]);
            }
        }
    }

    return 1;
}

extern "C" int mh_open_async(const char* plugin_path,
                             double sample_rate,
                             int max_block_size,
                             int requested_in_ch,
                             int requested_out_ch,
                             MH_LoadCallback callback,
                             void* user_data)
{
    if (!plugin_path || plugin_path[0] == '\0' || !callback)
        return 0;

    // Copy parameters for the thread
    std::string path(plugin_path);

    // Launch loading thread (detached - it manages its own lifetime)
    std::thread loadThread([=]() {
        char errBuf[1024] = {0};
        MH_Plugin* plugin = mh_open(path.c_str(), sample_rate, max_block_size,
                                     requested_in_ch, requested_out_ch,
                                     errBuf, sizeof(errBuf));

        if (plugin)
        {
            callback(plugin, nullptr, user_data);
        }
        else
        {
            callback(nullptr, errBuf, user_data);
        }
    });

    loadThread.detach();
    return 1;
}

// ---------------------------------------------------------------------------
// Session entry points
// ---------------------------------------------------------------------------

// Internal: factored out of mh_scan_directory so the session variant
// can pass its own format manager.
static int scanDirectoryWithSession(MH_Session& s,
                                const char* directory_path,
                                MH_ScanCallback callback,
                                void* user_data)
{
    if (!directory_path || directory_path[0] == '\0' || !callback)
        return -1;

    File dir(String::fromUTF8(directory_path));
    if (!dir.exists() || !dir.isDirectory())
        return -1;

    return probePluginFiles(s, findPluginFiles(dir), callback, user_data);
}

extern "C" MH_Session* mh_session_create(char* err_buf, size_t err_buf_size)
{
    try
    {
        std::unique_ptr<MH_Session> s(new MH_Session());
        initFormatManager(s->fm);
        return s.release();
    }
    catch (const std::exception& e)
    {
        setErr(err_buf, err_buf_size,
               String("mh_session_create failed: ") + e.what());
        return nullptr;
    }
}

extern "C" void mh_session_close(MH_Session* session)
{
    // Plugins previously created via this session do not reference
    // the format manager (the AudioPluginInstance is self-contained
    // post-creation), so closing the session is safe even while
    // plugins remain in use.
    if (session) delete session;
}

extern "C" MH_Plugin* mh_session_open(MH_Session* session,
                                       const char* plugin_path,
                                       double sample_rate,
                                       int max_block_size,
                                       int main_in_ch,
                                       int main_out_ch,
                                       int sidechain_in_ch,
                                       char* err_buf,
                                       size_t err_buf_size)
{
    if (!session)
    {
        setErr(err_buf, err_buf_size, "session is null");
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(session->mtx);
    return openWithSession(*session, plugin_path, sample_rate, max_block_size,
                           main_in_ch, main_out_ch, sidechain_in_ch,
                           err_buf, err_buf_size);
}

extern "C" MH_Plugin* mh_session_open_desc(MH_Session* session,
                                           const char* pd_xml,
                                           double sample_rate,
                                           int max_block_size,
                                           int requested_in_ch,
                                           int requested_out_ch,
                                           char* err_buf,
                                           size_t err_buf_size)
{
    if (!session)
    {
        setErr(err_buf, err_buf_size, "session is null");
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(session->mtx);
    return createPluginFromDescWithFm(session->fm, pd_xml,
                                      sample_rate, max_block_size,
                                      requested_in_ch, requested_out_ch,
                                      /*sidechain_in_ch=*/0,
                                      err_buf, err_buf_size);
}

extern "C" int mh_session_probe(MH_Session* session,
                                 const char* plugin_path,
                                 MH_PluginDesc* out_desc,
                                 char* err_buf,
                                 size_t err_buf_size)
{
    if (!session)
    {
        setErr(err_buf, err_buf_size, "session is null");
        return 0;
    }
    std::lock_guard<std::mutex> lock(session->mtx);
    return probeWithSession(*session, plugin_path, out_desc,
                            err_buf, err_buf_size);
}

extern "C" int mh_session_scan_directory(MH_Session* session,
                                          const char* directory_path,
                                          MH_ScanCallback callback,
                                          void* user_data)
{
    if (!session) return -1;
    std::lock_guard<std::mutex> lock(session->mtx);
    return scanDirectoryWithSession(*session, directory_path, callback, user_data);
}


// ---------------------------------------------------------------------------
// Standard MIDI file reading
// ---------------------------------------------------------------------------

// out_pool NULL: SysEx is skipped (mh_midi_file_load).
static int midiFileLoadImpl(const char* path,
                            double sample_rate,
                            MH_MidiEvent** out_events,
                            int* out_count,
                            double* out_duration_seconds,
                            MH_SysExPool** out_pool,
                            char* err_buf,
                            size_t err_buf_size)
{
    auto fail = [&](const char* msg) {
        if (err_buf && err_buf_size) std::snprintf(err_buf, err_buf_size, "%s", msg);
        return 0;
    };

    if (out_events) *out_events = nullptr;
    if (out_count) *out_count = 0;
    if (out_duration_seconds) *out_duration_seconds = 0.0;
    if (out_pool) *out_pool = nullptr;

    if (path == nullptr || out_events == nullptr || out_count == nullptr)
        return fail("path, out_events and out_count are required");
    if (!(sample_rate > 0.0))
        return fail("sample_rate must be positive");

    juce::File file(juce::String::fromUTF8(path));
    if (!file.existsAsFile())
        return fail("MIDI file not found");

    juce::FileInputStream stream(file);
    if (!stream.openedOk())
        return fail("could not open MIDI file");

    juce::MidiFile midi;
    if (!midi.readFrom(stream))
        return fail("could not parse MIDI file");

    // Convert ticks to seconds using the file's own tempo map, then merge
    // every track into one stream. Meta events carry no MH_MidiEvent
    // representation and are dropped by the isMetaEvent check below.
    midi.convertTimestampTicksToSeconds();

    juce::MidiMessageSequence merged;
    for (int track = 0; track < midi.getNumTracks(); ++track)
        merged.addSequence(*midi.getTrack(track), 0.0);
    merged.updateMatchedPairs();
    merged.sort();

    std::vector<MH_MidiEvent> events;
    events.reserve(static_cast<size_t>(merged.getNumEvents()));
    double last_seconds = 0.0;
    // SysEx bodies in file order; event i's index is its position here.
    std::vector<const MidiMessage*> sysex;
    size_t sysex_bytes = 0;

    for (int i = 0; i < merged.getNumEvents(); ++i)
    {
        const auto& message = merged.getEventPointer(i)->message;
        if (message.isMetaEvent())
            continue;

        const double seconds = message.getTimeStamp();
        if (seconds > last_seconds) last_seconds = seconds;

        const auto* data = message.getRawData();
        const int size = message.getRawDataSize();
        if (size < 1) continue;

        const int offset = static_cast<int>(seconds * sample_rate);
        // A SysEx message would otherwise become a truncated 3-byte event.
        // An F7 escape packet (a SysEx continuation) is not supported.
        if (data[0] == 0xF0 || data[0] == 0xF7)
        {
            if (out_pool == nullptr || data[0] == 0xF7)
                continue;
            if ((int) sysex.size() >= MH_SYSEX_MAX_MESSAGES)
                return fail("MIDI file has more SysEx messages than a pool holds");
            events.push_back(mh_sysex_event(offset, (int) sysex.size()));
            sysex.push_back(&message);
            sysex_bytes += (size_t) size;
            continue;
        }

        MH_MidiEvent ev;
        ev.sample_offset = offset;
        ev.status = data[0];
        ev.data1 = size > 1 ? data[1] : 0;
        ev.data2 = size > 2 ? data[2] : 0;
        events.push_back(ev);
    }

    if (out_duration_seconds) *out_duration_seconds = last_seconds;

    if (events.empty())
        return 1;   // parsed fine, nothing playable in it

    MH_SysExPool* pool = nullptr;
    if (! sysex.empty())
    {
        pool = mh_sysex_pool_create((int) sysex.size(),
                                    (int) std::min<size_t>(sysex_bytes, INT_MAX));
        if (pool == nullptr)
            return fail("out of memory");
        for (const auto* m : sysex)
        {
            if (mh_sysex_pool_add(pool, m->getRawData(), m->getRawDataSize()) < 0)
            {
                mh_sysex_pool_free(pool);
                return fail("MIDI file has a malformed SysEx message");
            }
        }
    }

    auto* buffer = static_cast<MH_MidiEvent*>(
        std::malloc(sizeof(MH_MidiEvent) * events.size()));
    if (buffer == nullptr)
    {
        mh_sysex_pool_free(pool);
        return fail("out of memory");
    }

    std::memcpy(buffer, events.data(), sizeof(MH_MidiEvent) * events.size());
    *out_events = buffer;
    *out_count = static_cast<int>(events.size());
    if (out_pool) *out_pool = pool;
    return 1;
}

extern "C" int mh_midi_file_load(const char* path,
                                  double sample_rate,
                                  MH_MidiEvent** out_events,
                                  int* out_count,
                                  double* out_duration_seconds,
                                  char* err_buf,
                                  size_t err_buf_size)
{
    return midiFileLoadImpl(path, sample_rate, out_events, out_count,
                            out_duration_seconds, nullptr, err_buf, err_buf_size);
}

extern "C" int mh_midi_file_load_sysex(const char* path,
                                        double sample_rate,
                                        MH_MidiEvent** out_events,
                                        int* out_count,
                                        double* out_duration_seconds,
                                        MH_SysExPool** out_pool,
                                        char* err_buf,
                                        size_t err_buf_size)
{
    if (out_pool == nullptr)
    {
        if (err_buf && err_buf_size)
            std::snprintf(err_buf, err_buf_size, "%s", "out_pool is required");
        return 0;
    }
    return midiFileLoadImpl(path, sample_rate, out_events, out_count,
                            out_duration_seconds, out_pool, err_buf, err_buf_size);
}

extern "C" void mh_midi_file_free(MH_MidiEvent* events)
{
    std::free(events);
}

// ---------------------------------------------------------------------------
// Plugin locations and the shared scan cache
// ---------------------------------------------------------------------------
//
// The on-disk format is the one minihost.plugincache (Python) writes, so a
// scan from either front-end serves the other:
//
//   { "schema": 1,
//     "entries": { "<abs path>": { "status": "ok" | "error",
//                                  "desc": { name, vendor, format, ... },
//                                  "fp":   { "mtime": <double>, "size": <int> },
//                                  "error": "<message>" } } }

static constexpr int kPluginCacheSchema = 1;

// Canonical install locations, most specific first. Missing ones are
// skipped by the enumerator, so callers see only what exists here.
static juce::StringArray defaultPluginDirs()
{
    juce::StringArray dirs;
    const auto home = juce::File::getSpecialLocation(juce::File::userHomeDirectory);

   #if JUCE_MAC
    dirs.add("/Library/Audio/Plug-Ins/VST3");
    dirs.add("/Library/Audio/Plug-Ins/Components");
    dirs.add("/Library/Audio/Plug-Ins/CLAP");
    dirs.add(home.getChildFile("Library/Audio/Plug-Ins/VST3").getFullPathName());
    dirs.add(home.getChildFile("Library/Audio/Plug-Ins/Components").getFullPathName());
    dirs.add(home.getChildFile("Library/Audio/Plug-Ins/CLAP").getFullPathName());
   #elif JUCE_WINDOWS
    dirs.add("C:\\Program Files\\Common Files\\VST3");
    dirs.add("C:\\Program Files (x86)\\Common Files\\VST3");
    dirs.add("C:\\Program Files\\Common Files\\CLAP");
   #else
    dirs.add("/usr/lib/vst3");
    dirs.add("/usr/local/lib/vst3");
    dirs.add(home.getChildFile(".vst3").getFullPathName());
    dirs.add("/usr/lib/clap");
    dirs.add(home.getChildFile(".clap").getFullPathName());
   #endif

    juce::StringArray existing;
    for (const auto& d : dirs)
        if (juce::File(d).isDirectory())
            existing.add(d);
    return existing;
}

extern "C" int mh_get_default_plugin_dir(int index, char* buf, size_t buf_size)
{
    if (buf == nullptr || buf_size == 0 || index < 0) return 0;
    const auto dirs = defaultPluginDirs();
    if (index >= dirs.size()) return 0;
    std::snprintf(buf, buf_size, "%s", dirs[index].toRawUTF8());
    return 1;
}

static juce::File pluginCacheFile()
{
    if (const char* env = std::getenv("MINIHOST_CACHE_DIR"))
        if (env[0] != '\0')
            return juce::File(juce::String::fromUTF8(env)).getChildFile("plugins.json");

    const auto home = juce::File::getSpecialLocation(juce::File::userHomeDirectory);
   #if JUCE_MAC
    return home.getChildFile("Library/Caches/minihost/plugins.json");
   #elif JUCE_WINDOWS
    const char* local = std::getenv("LOCALAPPDATA");
    const juce::File base = (local != nullptr && local[0] != '\0')
        ? juce::File(juce::String::fromUTF8(local))
        : home.getChildFile("AppData/Local");
    return base.getChildFile("minihost/Cache/plugins.json");
   #else
    const char* xdg = std::getenv("XDG_CACHE_HOME");
    const juce::File base = (xdg != nullptr && xdg[0] != '\0')
        ? juce::File(juce::String::fromUTF8(xdg))
        : home.getChildFile(".cache");
    return base.getChildFile("minihost/plugins.json");
   #endif
}

extern "C" int mh_plugin_cache_path(char* buf, size_t buf_size)
{
    if (buf == nullptr || buf_size == 0) return 0;
    std::snprintf(buf, buf_size, "%s", pluginCacheFile().getFullPathName().toRawUTF8());
    return 1;
}

static juce::var loadPluginCache()
{
    const auto file = pluginCacheFile();
    if (!file.existsAsFile()) return juce::var();
    const auto doc = juce::JSON::parse(file.loadFileAsString());
    if (!doc.isObject()) return juce::var();
    if ((int) doc.getProperty("schema", juce::var(0)) != kPluginCacheSchema)
        return juce::var();
    return doc;
}

// Plugin bundles/binaries are leaves: matching one stops the descent.
static bool isPluginPath(const juce::File& f)
{
    static const char* exts[] = { ".vst3", ".component", ".lv2", ".vst",
                                  ".clap", ".dll", ".so" };
    const auto name = f.getFileName().toLowerCase();
    for (const char* e : exts)
        if (name.endsWith(e)) return true;
    return false;
}

static void discoverPlugins(const juce::File& dir, juce::StringArray& out, int depth = 0)
{
    if (depth > 8 || !dir.isDirectory()) return;
    for (const auto& entry : juce::RangedDirectoryIterator(
             dir, false, "*", juce::File::findFilesAndDirectories))
    {
        const auto f = entry.getFile();
        if (isPluginPath(f))
            out.add(f.getFullPathName());
        else if (f.isDirectory())
            discoverPlugins(f, out, depth + 1);
    }
}

// What probing one plugin produced, however it was probed. The supervised
// path adds two outcomes the in-process path cannot report, because in
// process they are not outcomes at all -- they end the scan.
struct ProbeOutcome
{
    enum class Status { ok, error, timeout, crash };
    Status status = Status::error;
    MH_PluginDesc desc{};
    juce::String error;

    const char* statusName() const
    {
        switch (status)
        {
            case Status::ok:      return "ok";
            case Status::timeout: return "timeout";
            case Status::crash:   return "crash";
            case Status::error:   break;
        }
        return "error";
    }
};

using ProbeFn = std::function<ProbeOutcome(const juce::String& path)>;

static ProbeOutcome probeInThisProcess(const juce::String& path)
{
    ProbeOutcome out;
    char err[512] = {0};
    const bool ok = mh_probe(path.toRawUTF8(), &out.desc, err, sizeof(err)) != 0;
    out.status = ok ? ProbeOutcome::Status::ok : ProbeOutcome::Status::error;
    if (!ok) out.error = juce::String::fromUTF8(err);
    return out;
}

// The scan itself, independent of how a plugin gets probed.
static int scanIntoCache(const char* const* dirs, int num_dirs, int refresh,
                         const ProbeFn& probeOne,
                         MH_ScanCallback progress, void* user_data,
                         char* err_buf, size_t err_buf_size)
{
    juce::StringArray roots;
    if (dirs == nullptr || num_dirs <= 0)
    {
        roots = defaultPluginDirs();
        if (roots.isEmpty())
        {
            if (err_buf && err_buf_size)
                std::snprintf(err_buf, err_buf_size,
                              "no plugin directories found for this platform");
            return -1;
        }
    }
    else
    {
        for (int i = 0; i < num_dirs; ++i)
            if (dirs[i] != nullptr) roots.add(juce::String::fromUTF8(dirs[i]));
    }

    juce::StringArray paths;
    for (const auto& root : roots)
        discoverPlugins(juce::File(root), paths);
    paths.removeDuplicates(false);

    // Start from the existing cache so unchanged plugins are not re-probed,
    // and so a scan of one directory does not discard entries from another.
    const auto existing = loadPluginCache();
    // Held as a var for the whole scan: juce::var takes ownership of a
    // DynamicObject, so handing the raw pointer to each flush would let the
    // first flush's temporary document free the map the loop is still
    // filling. Keeping one reference here outlives every flush.
    juce::var entries_var(new juce::DynamicObject());
    auto* entries = entries_var.getDynamicObject();
    if (auto* obj = existing.getDynamicObject())
        if (const auto prev = obj->getProperty("entries"); prev.isObject())
            for (const auto& kv : prev.getDynamicObject()->getProperties())
                entries->setProperty(kv.name, kv.value);

    // Probing loads each plugin in this process, and a plugin can take the
    // process down -- some call exit() from a failed init or licence check.
    // Writing the cache only at the end would lose an entire scan to one
    // such plugin, so flush periodically: a re-run then skips everything
    // already recorded (fingerprints match) and carries on from there.
    auto flush = [&]() {
        auto* doc = new juce::DynamicObject();
        doc->setProperty("schema", kPluginCacheSchema);
        doc->setProperty("entries", entries_var);   // shares, does not adopt
        const auto out = pluginCacheFile();
        out.getParentDirectory().createDirectory();
        const auto tmp = out.getSiblingFile(out.getFileName() + ".tmp");
        return tmp.replaceWithText(juce::JSON::toString(juce::var(doc), false) + "\n")
            && tmp.moveFileTo(out);
    };
    constexpr int kFlushEvery = 16;

    int cached = 0;
    int since_flush = 0;
    for (const auto& path : paths)
    {
        const juce::File file(path);
        const double mtime = file.getLastModificationTime().toMilliseconds() / 1000.0;
        const auto size = (juce::int64) file.getSize();

        const juce::Identifier key(path);
        bool fresh = false;
        if (!refresh)
        {
            const auto prev = entries->getProperty(key);
            if (const auto* prev_obj = prev.getDynamicObject())
            {
                const auto fp = prev_obj->getProperty("fp");
                if (const auto* fp_obj = fp.getDynamicObject())
                {
                    const double prev_mtime = fp_obj->getProperty("mtime");
                    const juce::int64 prev_size = (juce::int64) fp_obj->getProperty("size");
                    fresh = prev_size == size && std::abs(prev_mtime - mtime) < 1.0;
                }
            }
        }

        if (!fresh)
        {
            const auto outcome = probeOne(path);
            const auto& desc = outcome.desc;
            const bool ok = outcome.status == ProbeOutcome::Status::ok;

            auto* fp = new juce::DynamicObject();
            fp->setProperty("mtime", mtime);
            fp->setProperty("size", (juce::int64) size);

            auto* d = new juce::DynamicObject();
            d->setProperty("path", path);
            if (ok)
            {
                d->setProperty("name", juce::String::fromUTF8(desc.name));
                d->setProperty("vendor", juce::String::fromUTF8(desc.vendor));
                d->setProperty("version", juce::String::fromUTF8(desc.version));
                d->setProperty("format", juce::String::fromUTF8(desc.format));
                d->setProperty("unique_id", juce::String::fromUTF8(desc.unique_id));
                d->setProperty("num_inputs", desc.num_inputs);
                d->setProperty("num_outputs", desc.num_outputs);
                d->setProperty("accepts_midi", desc.accepts_midi != 0);
                d->setProperty("produces_midi", desc.produces_midi != 0);
            }

            auto* entry = new juce::DynamicObject();
            entry->setProperty("status", outcome.statusName());
            entry->setProperty("desc", juce::var(d));
            entry->setProperty("fp", juce::var(fp));
            if (!ok) entry->setProperty("error", outcome.error);
            entries->setProperty(key, juce::var(entry));

            if (ok && progress != nullptr) progress(&desc, user_data);

            if (++since_flush >= kFlushEvery)
            {
                flush();
                since_flush = 0;
            }
        }
        ++cached;
    }

    if (!flush())
    {
        if (err_buf && err_buf_size)
            std::snprintf(err_buf, err_buf_size, "could not write %s",
                          pluginCacheFile().getFullPathName().toRawUTF8());
        return -1;
    }
    return cached;
}

extern "C" int mh_plugin_cache_scan(const char* const* dirs, int num_dirs, int refresh,
                                     MH_ScanCallback progress, void* user_data,
                                     char* err_buf, size_t err_buf_size)
{
    return scanIntoCache(dirs, num_dirs, refresh, probeInThisProcess,
                         progress, user_data, err_buf, err_buf_size);
}

// ---------------------------------------------------------------------------
// Supervised scanning
// ---------------------------------------------------------------------------
//
// The worker writes its answer between sentinels because a plugin writes to
// stdout too -- several print pages of their own diagnostics while loading --
// so the payload has to be findable in the middle of that noise rather than
// assumed to be the whole of it.
static const char* const kProbeBegin = MH_SCAN_WORKER_BEGIN;
static const char* const kProbeEnd   = MH_SCAN_WORKER_END;

static constexpr int kDefaultProbeTimeoutMs = 60000;

// Read a child's stdout to EOF, with a deadline. Reading is done on a thread
// because the read blocks and a hung plugin produces no output at all, so
// there is nothing to time out on in the reading itself; killing the child is
// what ends the read (the pipe closes and the read returns 0).
static bool readChildWithDeadline(juce::ChildProcess& proc, int timeout_ms,
                                  juce::String& text_out)
{
    juce::MemoryOutputStream collected;
    std::atomic<bool> finished{false};

    std::thread reader([&]()
    {
        char buf[4096];
        for (;;)
        {
            const int n = proc.readProcessOutput(buf, (int) sizeof(buf));
            if (n <= 0) break;
            collected.write(buf, (size_t) n);
        }
        finished.store(true);
    });

    const auto deadline = juce::Time::getMillisecondCounter()
                          + (juce::uint32) juce::jmax(1, timeout_ms);
    bool timed_out = false;
    while (! finished.load())
    {
        if (juce::Time::getMillisecondCounter() >= deadline)
        {
            timed_out = true;
            proc.kill();
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    reader.join();
    text_out = collected.toString();
    return ! timed_out;
}

static ProbeOutcome probeInChildProcess(const juce::StringArray& worker_prefix,
                                        const juce::String& path,
                                        int timeout_ms)
{
    ProbeOutcome out;

    juce::StringArray args(worker_prefix);
    args.add(MH_SCAN_WORKER_FLAG);
    args.add(path);

    juce::ChildProcess proc;
    if (! proc.start(args, juce::ChildProcess::wantStdOut))
    {
        out.status = ProbeOutcome::Status::crash;
        out.error = "could not start scan worker: " + worker_prefix.joinIntoString(" ");
        return out;
    }

    juce::String text;
    const bool completed = readChildWithDeadline(proc, timeout_ms, text);

    const auto begin = text.indexOf(kProbeBegin);
    const auto end   = text.indexOf(kProbeEnd);
    if (begin >= 0 && end > begin)
    {
        const auto json = text.substring(begin + (int) std::strlen(kProbeBegin), end);
        const auto parsed = juce::JSON::parse(json);
        if (auto* obj = parsed.getDynamicObject())
        {
            if ((bool) obj->getProperty("ok"))
            {
                out.status = ProbeOutcome::Status::ok;
                auto copy = [&](const char* prop, char* dest, size_t n)
                {
                    const auto s = obj->getProperty(prop).toString();
                    std::snprintf(dest, n, "%s", s.toRawUTF8());
                };
                copy("name", out.desc.name, sizeof(out.desc.name));
                copy("vendor", out.desc.vendor, sizeof(out.desc.vendor));
                copy("version", out.desc.version, sizeof(out.desc.version));
                copy("format", out.desc.format, sizeof(out.desc.format));
                copy("unique_id", out.desc.unique_id, sizeof(out.desc.unique_id));
                std::snprintf(out.desc.path, sizeof(out.desc.path), "%s",
                              path.toRawUTF8());
                out.desc.num_inputs = (int) obj->getProperty("num_inputs");
                out.desc.num_outputs = (int) obj->getProperty("num_outputs");
                out.desc.accepts_midi = (bool) obj->getProperty("accepts_midi") ? 1 : 0;
                out.desc.produces_midi = (bool) obj->getProperty("produces_midi") ? 1 : 0;
            }
            else
            {
                out.status = ProbeOutcome::Status::error;
                out.error = obj->getProperty("error").toString();
            }
            return out;
        }
    }

    // No answer. Either it never finished, or it died before writing one.
    if (! completed)
    {
        out.status = ProbeOutcome::Status::timeout;
        out.error = "plugin did not finish probing within "
                    + juce::String(timeout_ms) + " ms";
    }
    else
    {
        // The child died before answering. Its exit code is reported only
        // when it carries information: a plugin that aborts or segfaults is
        // killed by a signal, and JUCE reports that as 0, so printing "exit
        // code 0" next to "crash" would just be confusing.
        const auto code = (int) proc.getExitCode();
        out.status = ProbeOutcome::Status::crash;
        out.error = code != 0
                        ? "scan worker died probing this plugin (exit code "
                              + juce::String(code) + ")"
                        : juce::String("scan worker died probing this plugin");
    }
    return out;
}

// The command to spawn per plugin, minus the flag and path.
static juce::StringArray resolveWorkerArgv(const char* const* worker_argv,
                                           int worker_argc)
{
    if (const auto* env = std::getenv("MINIHOST_SCAN_WORKER"))
    {
        if (env[0] != '\0')
        {
            // Quote-aware, because the obvious worker path on Windows is
            // "C:\Program Files\...". JUCE leaves the quotes on the token,
            // so they come off here. Backslashes are not escapes to this
            // tokeniser, which is what a Windows path needs.
            auto args = juce::StringArray::fromTokens(juce::String::fromUTF8(env),
                                                      " ", "\"'");
            args.removeEmptyStrings();
            for (auto& a : args)
                a = a.unquoted();
            return args;
        }
    }

    juce::StringArray args;
    if (worker_argv != nullptr && worker_argc > 0)
    {
        for (int i = 0; i < worker_argc; ++i)
            if (worker_argv[i] != nullptr)
                args.add(juce::String::fromUTF8(worker_argv[i]));
    }

    if (args.isEmpty())
        args.add(juce::File::getSpecialLocation(juce::File::currentExecutableFile)
                     .getFullPathName());
    return args;
}

extern "C" int mh_plugin_cache_scan_supervised(const char* const* dirs, int num_dirs,
                                               int refresh,
                                               const char* const* worker_argv,
                                               int worker_argc, int timeout_ms,
                                               MH_ScanCallback progress, void* user_data,
                                               char* err_buf, size_t err_buf_size)
{
    const auto prefix = resolveWorkerArgv(worker_argv, worker_argc);
    if (prefix.isEmpty())
    {
        if (err_buf && err_buf_size)
            std::snprintf(err_buf, err_buf_size, "no scan worker command");
        return -1;
    }

    int timeout = timeout_ms > 0 ? timeout_ms : kDefaultProbeTimeoutMs;
    if (const auto* env = std::getenv("MINIHOST_SCAN_TIMEOUT_MS"))
        if (const int parsed = std::atoi(env); parsed > 0)
            timeout = parsed;
    return scanIntoCache(dirs, num_dirs, refresh,
                         [&](const juce::String& path)
                         {
                             return probeInChildProcess(prefix, path, timeout);
                         },
                         progress, user_data, err_buf, err_buf_size);
}

extern "C" int mh_plugin_scan_worker_main(int argc, char** argv)
{
    if (argv == nullptr) return 0;

    for (int i = 1; i < argc; ++i)
    {
        if (argv[i] == nullptr || std::strcmp(argv[i], MH_SCAN_WORKER_FLAG) != 0)
            continue;

        const char* path = (i + 1 < argc) ? argv[i + 1] : nullptr;

        MH_PluginDesc desc;
        std::memset(&desc, 0, sizeof(desc));
        char err[512] = {0};
        const bool ok = path != nullptr
                        && mh_probe(path, &desc, err, sizeof(err)) != 0;

        auto* d = new juce::DynamicObject();
        d->setProperty("ok", ok);
        if (ok)
        {
            d->setProperty("name", juce::String::fromUTF8(desc.name));
            d->setProperty("vendor", juce::String::fromUTF8(desc.vendor));
            d->setProperty("version", juce::String::fromUTF8(desc.version));
            d->setProperty("format", juce::String::fromUTF8(desc.format));
            d->setProperty("unique_id", juce::String::fromUTF8(desc.unique_id));
            d->setProperty("num_inputs", desc.num_inputs);
            d->setProperty("num_outputs", desc.num_outputs);
            d->setProperty("accepts_midi", desc.accepts_midi != 0);
            d->setProperty("produces_midi", desc.produces_midi != 0);
        }
        else
        {
            d->setProperty("error", path == nullptr
                                        ? juce::String("no plugin path given")
                                        : juce::String::fromUTF8(err));
        }

        const auto json = juce::JSON::toString(juce::var(d), true);
        std::printf("\n%s%s%s\n", kProbeBegin, json.toRawUTF8(), kProbeEnd);
        std::fflush(stdout);
        return 1;
    }

    return 0;
}

// One cached plugin considered for name resolution.
struct CacheCandidate
{
    juce::String path;
    juce::String name;     // lower case
    juce::String format;   // lower case, as probed ("vst3", "audiounit", ...)
};

// User-supplied format spellings normalised to what mh_probe reports.
static juce::String normaliseFormat(const juce::String& raw)
{
    const auto f = raw.trim().toLowerCase();
    if (f == "au" || f == "component" || f == "audiounit") return "audiounit";
    if (f == "vst3") return "vst3";
    if (f == "clap") return "clap";
    return f;
}

// Name matching: case-insensitive, whole name first; substring only when
// the caller opts in. Entries that failed to probe are skipped -- a plugin
// that would not probe cannot be loaded by name either.
static juce::Array<CacheCandidate> cacheMatches(const juce::String& name,
                                                 const juce::String& format,
                                                 bool allow_substring)
{
    juce::Array<CacheCandidate> exact, partial;
    const auto doc = loadPluginCache();
    auto* obj = doc.getDynamicObject();
    if (obj == nullptr) return exact;
    const auto entries = obj->getProperty("entries");
    auto* entry_obj = entries.getDynamicObject();
    if (entry_obj == nullptr) return exact;

    const auto needle = name.trim().toLowerCase();
    const auto want_format = normaliseFormat(format);

    for (const auto& kv : entry_obj->getProperties())
    {
        auto* entry = kv.value.getDynamicObject();
        if (entry == nullptr) continue;
        if (entry->getProperty("status").toString() != "ok") continue;
        auto* d = entry->getProperty("desc").getDynamicObject();
        if (d == nullptr) continue;

        CacheCandidate c;
        c.path = d->getProperty("path").toString();
        c.name = d->getProperty("name").toString().toLowerCase();
        c.format = d->getProperty("format").toString().toLowerCase();
        if (c.name.isEmpty() || c.path.isEmpty()) continue;

        // An explicit format filters the candidate set outright.
        if (want_format.isNotEmpty() && c.format != want_format) continue;

        if (c.name == needle) exact.add(c);
        else if (allow_substring && c.name.contains(needle)) partial.add(c);
    }

    auto& matches = exact.isEmpty() ? partial : exact;

    // The same plugin in two formats is one plugin as far as the user is
    // concerned, so collapse rather than refuse: prefer the format asked
    // for, else VST3, else AudioUnit, else CLAP.
    if (matches.size() > 1)
    {
        bool same_name = true;
        for (const auto& c : matches)
            if (c.name != matches.getReference(0).name) { same_name = false; break; }

        if (same_name)
        {
            const juce::String order[] = { want_format, "vst3", "audiounit", "clap" };
            for (const auto& want : order)
            {
                if (want.isEmpty()) continue;
                for (const auto& c : matches)
                    if (c.format == want)
                    {
                        juce::Array<CacheCandidate> one;
                        one.add(c);
                        return one;
                    }
            }
            juce::Array<CacheCandidate> one;
            one.add(matches.getReference(0));
            return one;
        }
    }
    return matches;
}

extern "C" int mh_plugin_cache_lookup(const char* name, const char* format,
                                       int allow_substring,
                                       char* out_path, size_t out_size)
{
    if (name == nullptr || out_path == nullptr || out_size == 0) return 0;
    const auto matches = cacheMatches(juce::String::fromUTF8(name),
                                      format ? juce::String::fromUTF8(format) : juce::String(),
                                      allow_substring != 0);
    if (matches.isEmpty()) return 0;
    std::snprintf(out_path, out_size, "%s", matches.getReference(0).path.toRawUTF8());
    return matches.size();
}

extern "C" int mh_plugin_cache_match(const char* name, const char* format,
                                      int allow_substring, int index,
                                      char* out_path, size_t out_size)
{
    if (name == nullptr || out_path == nullptr || out_size == 0 || index < 0) return 0;
    const auto matches = cacheMatches(juce::String::fromUTF8(name),
                                      format ? juce::String::fromUTF8(format) : juce::String(),
                                      allow_substring != 0);
    if (index >= matches.size()) return 0;
    std::snprintf(out_path, out_size, "%s", matches.getReference(index).path.toRawUTF8());
    return 1;
}
