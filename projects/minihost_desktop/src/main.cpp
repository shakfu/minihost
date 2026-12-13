// minihost_desktop
//
// Three modes, selected on the command line:
//
//   minihost_desktop
//       App shell: empty MainWindow with File > Open Plugin / Quit.
//       Editor windows are opened on demand via the file chooser; each
//       loads its own MH_Plugin and is independently closeable.
//
//   minihost_desktop <project.json>
//       App shell with the project open.
//
//   minihost_desktop <plugin_path> [output.wav]
//       Interactive single-plugin shortcut: opens an EditorWindow on
//       the supplied plugin (no MainWindow). The window has a
//       "Render 5s" button that writes a WAV.
//
//   minihost_desktop --auto-render <plugin_path> [output.wav]
//       Renders once at startup and quits. Exit 0 on success.
//
//   minihost_desktop --probe [--iterations=N] <plugin_path> [output.wav]
//       Phase 0 lifetime/locking probe. Opens the editor, runs N
//       (default 10) consecutive 5 s renders on a worker, and
//       concurrently tweaks random parameters at ~60 Hz from the
//       message thread + at high rate from a worker thread. A
//       watchdog kills the process if the probe exceeds an upper
//       time bound. Exit 0 on clean completion.
//
//   minihost_desktop --render-project=<project.json> [--render-tail=<s>]
//                    [--render-midi-log]
//       Headless render. Same code path as File > Render but with no
//       window; prints progress to stderr and exits with the render's
//       success/failure status. --render-tail extends the render.
//       --render-midi-log writes events reaching midi_output nodes to
//       <project>.render-midi.txt next to the first output sink.
//
//   minihost_desktop --live-selftest=<project.json> [--live-loop]
//       Headless LiveEngine self-test with no audio device. Plays the
//       transport twice for the project length, calling the device
//       callback directly, so file outputs are recorded and the device
//       output is captured to <project>.device.wav next to the first
//       output sink. --live-loop turns
//       Loop on and plays one take of 2.5 project lengths. Checks the
//       recording state queries. Events reaching midi_output nodes are
//       written to <project>.midi.txt (next to the sink) as
//       "frame status data1 data2". --live-reseed adds 1 to every
//       sequencer's seed halfway through the first take. If plugins
//       lacked probe data, the project with it filled in is saved as
//       <project>.probed.json. --live-callback=<n> sets the device
//       callback size. --live-device-input=<wav> feeds the file to the
//       device_input nodes and sets the take length to its length.
//       --live-midi-in=<file> feeds each line, a message in hex, through
//       the MIDI input callback before the first callback. In <project>.midi.txt
//       a SysEx event is "frame sysex <hex>".
//       --live-restart plays the second take right after Stop, with no
//       callback between them. Prints "protect_mutes=<n>", the chunks a
//       protected device_output muted. Writes what midi_monitor nodes
//       queued to <project>.monitor.txt ("id frame status data1 data2",
//       then "id total n") and, per scope, "id bins bin_frames min max" to
//       <project>.scope.txt. Driven by tests/test_desktop_live.py.
//
//   minihost_desktop --live-state-selftest=<project.json>
//       Headless check that a parameter written to a running plugin is
//       captured into the document (captureLiveState) and that the live
//       topology fingerprint ignores layout and plugin state. Saves the
//       captured project as <project>.captured.json beside the first
//       output sink. Driven by tests/test_desktop_live_state.py.
//
//   minihost_desktop --live-failure-selftest=<project.json>
//       Headless check of a failed render while recording: the engine
//       stops, outputs silence, reports the failure once, keeps its
//       plugins for state capture, and finalizes the take. Driven by
//       tests/test_desktop_live_failure.py.
//
//   minihost_desktop --live-transport-selftest=<project.json>
//       Headless check that the beat position given to plugins stays
//       position_samples * bpm after a mid-play tempo change, the grid the
//       sequencer and metronome use, and that a restart after a graph edit
//       keeps the playhead and loop region. Driven by tests/test_desktop_live.py.
//
//   minihost_desktop --recorder-selftest=<dir>
//       Drives TakeRecorder through a full FIFO without the writer thread
//       and checks the files in <dir>: drops hit every output, become
//       silence in order, and the take keeps its length. Driven by
//       tests/test_desktop_recorder.py.
//
//   minihost_desktop --save-roundtrip=<project.json>
//       Headless parse + re-save to <input>.resaved.json. Exercises the
//       C++ project writer against the Python parser without UI input.
//
//   minihost_desktop --note-entry-selftest
//       Feeds MIDI bytes through LiveEngine's input callback and checks
//       which reach the grid's note entry. Exit 0 on success. Driven by
//       tests/test_desktop_step_grid.py.
//
//   minihost_desktop --ab-selftest
//       Checks the A/B Compare null test and switching (ab_compare.h).
//       Exit 0 on success. Driven by tests/test_desktop_ab.py.
//
//   minihost_desktop --canvas-script=<script.json>
//       Headless canvas edits. The script is
//       {"project": path, "ops": [...], "save": path}, paths relative to
//       the script. Loads the project into a CanvasComponent, applies each
//       op through CanvasComponent::applyScriptOp (see canvas.h), saves
//       the result, and prints {"results": [{"ok", "error", "warnings"}]}
//       to stdout. Two ops are handled here: "snapshot" writes the canvas
//       (and, with "panel": true, the properties panel) to a PNG, and
//       {"op":"panel"[,"field":k,"value":v]} lists the selected node's
//       panel fields and sets one through the panel. Exit 1 if an op is malformed or load/save fails.
//       Driven by tests/test_desktop_canvas.py.
//
//   minihost_desktop --undo-selftest=<project.json>
//       Headless undo/redo self-test over the loaded document. Asserts
//       the UndoHistory contract (snapshot/undo/redo/redo-clear) via the
//       production serializer. Exit 0 on success, 1 on any broken
//       invariant. Driven by tests/test_desktop_undo.py.
//
//   minihost_desktop --autosave-selftest=<project.json>
//       Headless self-test of the crash-recovery sidecar lifecycle
//       (write snapshot + meta, read back, clear) through the production
//       save/parse paths. Uses MINIHOST_DESKTOP_SETTINGS_DIR for a
//       hermetic sidecar location. Exit 0 on success, 1 on any broken
//       invariant. Driven by tests/test_desktop_autosave.py.
//
//   minihost_desktop --editor-sync-selftest=<plugin.vst3>
//       Opens a plugin editor window and checks when closing it saves state
//       and when it asks to Save. Needs a display. Exit 0 on success, 1 on
//       a broken invariant, 2 on a missing path. Driven by
//       tests/test_desktop_editor_sync.py.
//
//   minihost_desktop --plugin-browser-selftest
//       GUI self-test of the Plugin Browser dialog's lifetime: open it,
//       re-request it while open (must reuse, not stack a second window),
//       dismiss it the way the close button does, and reopen it. The
//       reopen is the step that used to segfault -- launchAsync() enters
//       the modal state with deleteWhenDismissed=true, so the window frees
//       itself on dismissal and any owning pointer left dangling. Needs an
//       X display (run under xvfb on headless Linux). Exit 0 on success, 1
//       on any broken invariant. Driven by
//       tests/test_desktop_pluginbrowser.py.
//
//   minihost_desktop --scan-plugins[=<dir1;dir2>] [--scan-out=<file.xml>]
//                     [--scan-format=<VST3|AudioUnit|LV2|CLAP>] [--scan-oop]
//       (--scan-oop routes each probe through a disposable child process for
//       crash containment -- the same path the interactive GUI scan uses.)
//       Headless in-process plugin scan. Registers the host formats and
//       scans the given directories (default: each format's standard
//       locations), merging the results into the KnownPluginList at
//       <file.xml> (default: known_plugins.xml next to the desktop
//       settings). --scan-format restricts to one format (AudioUnit ignores
//       the directory list and enumerates all system AUs, so a hermetic
//       single-dir scan should pass --scan-format=VST3). Prints per-format
//       found/failed counts. Exit 0 on a completed scan, 1 if the list
//       cannot be written, 2 for an unknown --scan-format. Driven by
//       tests/test_desktop_pluginscan.py.
//
// Note on long options: JUCE's ArgumentList only matches "--opt=value"
// form for long options (the space-separated form parses as two
// separate args). All long options here use the "=" form.
//
// Default output path is /tmp/minihost_smoke.wav.

#include <juce_gui_basics/juce_gui_basics.h>
#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_audio_utils/juce_audio_utils.h>

#include "minihost.h"
#include "minihost_vstpreset.h"
#include "minihost_audiofile.h"
#include "minihost_midi.h"
#include "minihost_version.h"
#include "ab_window.h"
#include "canvas.h"
#include "properties_panel.h"
#include "live.h"
#include "plugin_scanner.h"
#include "project.h"
#include "status_bar.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

namespace minihost_desktop {

namespace {
constexpr double  kSampleRate = 48000.0;
constexpr int     kBlockSize  = 512;
constexpr int     kChannels   = 2;
constexpr double  kRenderSec  = 5.0;
constexpr double  kNoteOffSec = 4.0;
constexpr const char* kDefaultOut = "/tmp/minihost_smoke.wav";

// How often the autosave timer fires (message thread). Bounds a crash's
// blast radius to at most this much unsaved canvas editing.
constexpr int     kAutosaveIntervalMs = 5000;

// A juce::Timer that forwards each tick to a std::function. Used for the
// autosave heartbeat (JUCE ships no lambda-timer of its own).
class CallbackTimer : public juce::Timer
{
public:
    explicit CallbackTimer(std::function<void()> fn) : fn_(std::move(fn)) {}
    void timerCallback() override { if (fn_) fn_(); }
private:
    std::function<void()> fn_;
};
} // namespace

// Per-window mode. The smoke / probe / auto-render bits drive
// EditorWindow's startup-time behaviour; they're meaningful in
// "single-plugin shortcut" mode but unused for editors opened from
// the MainWindow menu.
enum class EditorMode { Interactive, AutoRenderAndQuit, ProbeAndQuit };

struct EditorOptions {
    juce::String plugin_path;
    juce::String descriptor_xml;   // AU: open via mh_open_desc when set
    juce::String output_path;
    EditorMode   mode        = EditorMode::Interactive;
    int          probe_iters = 10;

    // Optional toolbar override. If toolbar_label is set, EditorWindow
    // shows that button instead of the default "Render 5s -> ...".
    // toolbar_action runs on click (message thread) and receives the
    // window's own plugin.
    juce::String                    toolbar_label;
    std::function<void(MH_Plugin*)> toolbar_action;

    // false: the plugin belongs to the running LiveEngine. The window
    // shows its editor and never closes it; the owner must close the
    // window before the engine stops. node_id names the project node.
    bool         owns_plugin = true;
    juce::String node_id;
    // Runs mh_get_state / mh_set_state calls. Set for a live plugin, where
    // they must not overlap the audio callback.
    std::function<void(const std::function<void()>&)> state_guard;
};

class EditorWindow;  // fwd
class DesktopApplication;  // fwd

// -------------------------------------------------------------------- //
// Render path                                                          //
// -------------------------------------------------------------------- //

static bool renderToFile(MH_Plugin* plugin, const juce::String& outPath,
                         juce::String& error)
{
    const int totalFrames = (int) (kRenderSec * kSampleRate);
    const int noteOffFrame = (int) (kNoteOffSec * kSampleRate);

    std::vector<float> inL(kBlockSize, 0.0f), inR(kBlockSize, 0.0f);
    std::vector<float> outL(kBlockSize, 0.0f), outR(kBlockSize, 0.0f);
    const float* inputs[2]  = { inL.data(), inR.data() };
    float*       outputs[2] = { outL.data(), outR.data() };

    std::vector<float> interleaved((size_t) totalFrames * (size_t) kChannels,
                                   0.0f);

    int frame = 0;
    bool noteOnSent = false;
    bool noteOffSent = false;

    while (frame < totalFrames)
    {
        const int n = std::min(kBlockSize, totalFrames - frame);

        std::vector<MH_MidiEvent> events;
        if (!noteOnSent)
        {
            MH_MidiEvent ev{};
            ev.sample_offset = 0;
            ev.status        = 0x90;
            ev.data1         = 60;
            ev.data2         = 100;
            events.push_back(ev);
            noteOnSent = true;
        }
        if (!noteOffSent && frame + n > noteOffFrame)
        {
            MH_MidiEvent ev{};
            ev.sample_offset = std::max(0, noteOffFrame - frame);
            ev.status        = 0x80;
            ev.data1         = 60;
            ev.data2         = 0;
            events.push_back(ev);
            noteOffSent = true;
        }

        const int ok = mh_process_midi(plugin, inputs, outputs, n,
                                       events.empty() ? nullptr
                                                      : events.data(),
                                       (int) events.size());
        if (!ok)
        {
            error = "mh_process_midi failed at frame "
                  + juce::String(frame);
            return false;
        }

        for (int i = 0; i < n; ++i)
        {
            interleaved[(size_t)(frame + i) * 2 + 0] = outL[i];
            interleaved[(size_t)(frame + i) * 2 + 1] = outR[i];
        }
        frame += n;
    }

    char err[256] = {0};
    const int wrote = mh_audio_write(outPath.toRawUTF8(),
                                     interleaved.data(),
                                     (unsigned) kChannels,
                                     (unsigned) totalFrames,
                                     (unsigned) kSampleRate,
                                     /*bit_depth=*/24,
                                     err, sizeof(err));
    if (!wrote)
    {
        error = juce::String("mh_audio_write failed: ")
              + juce::String(static_cast<const char*>(err));
        return false;
    }
    return true;
}

class ParamTweakTimer : public juce::Timer
{
public:
    ParamTweakTimer(MH_Plugin* plugin, int numParams)
        : plugin_(plugin), numParams_(numParams) {}

    void timerCallback() override
    {
        if (numParams_ <= 0) return;
        const int idx = rng_.nextInt(numParams_);
        const float val = rng_.nextFloat();
        mh_set_param(plugin_, idx, val);
        ++tweakCount_;
    }

    int tweakCount() const noexcept { return tweakCount_; }

private:
    MH_Plugin*    plugin_;
    int           numParams_;
    juce::Random  rng_;
    int           tweakCount_ = 0;
};

static void startWatchdog(int seconds)
{
    std::thread([seconds] {
        std::this_thread::sleep_for(std::chrono::seconds(seconds));
        std::fprintf(stderr,
            "watchdog: probe exceeded %d seconds, forcing exit\n",
            seconds);
        std::_Exit(2);
    }).detach();
}

// -------------------------------------------------------------------- //
// EditorWindow                                                         //
// -------------------------------------------------------------------- //

// Owns one MH_Plugin instance and its JUCE editor. closeButtonPressed
// invokes `on_close_` so the owner (DesktopApplication or whoever
// constructed it) can drop the unique_ptr and trigger destruction.
class EditorWindow : public juce::DocumentWindow,
                     private juce::AudioProcessorListener
{
public:
    EditorWindow(EditorOptions opts,
                 MH_Plugin* plugin,
                 juce::AudioProcessor* proc,
                 std::function<void(EditorWindow*)> on_close)
        : juce::DocumentWindow(juce::String("minihost: ")
                               + juce::File(opts.plugin_path).getFileName()
                               + (opts.owns_plugin ? "" : " (live)"),
                               juce::Colours::darkgrey,
                               juce::DocumentWindow::closeButton),
          opts_(std::move(opts)),
          plugin_(plugin),
          proc_(proc),
          on_close_(std::move(on_close))
    {
        setUsingNativeTitleBar(true);

        auto* container = new juce::Component();
        container->setName("container");

        if (auto* editor = proc->createEditorIfNeeded())
        {
            editor_.reset(editor);
            container->addAndMakeVisible(editor);
            editor->setTopLeftPosition(0, kToolbarHeight);
        }
        else
        {
            auto* msg = new juce::Label({},
                "Plugin has no editor (hasEditor=false).");
            msg->setJustificationType(juce::Justification::centred);
            msg->setSize(420, 80);
            msg->setTopLeftPosition(0, kToolbarHeight);
            container->addAndMakeVisible(msg);
            placeholder_.reset(msg);
        }

        // Registered after the editor exists, so its construction does not
        // count as an edit. Live editors sync via captureLiveState instead.
        if (opts_.owns_plugin) proc_->addListener(this);

        if (opts_.toolbar_label.isNotEmpty() && opts_.toolbar_action)
        {
            renderBtn_.setButtonText(opts_.toolbar_label);
            renderBtn_.onClick = [this] {
                if (opts_.toolbar_action)
                    runStateCall([this] { opts_.toolbar_action(plugin_); });
            };
        }
        else
        {
            renderBtn_.setButtonText("Render 5s -> " + opts_.output_path);
            renderBtn_.onClick = [this] {
                triggerRender(/*quitWhenDone=*/false);
            };
        }
        renderBtn_.setBounds(8, 6, 300, kToolbarHeight - 12);
        container->addAndMakeVisible(renderBtn_);

        // Factory programs. A plugin's own editor usually offers no way
        // to step through the programs the host can see, so the host
        // lists them when there is more than one to choose from.
        const int numPrograms = mh_get_num_programs(plugin_);
        if (numPrograms > 1)
        {
            for (int i = 0; i < numPrograms; ++i)
            {
                char name[256] = {0};
                mh_get_program_name(plugin_, i, name, sizeof(name));
                juce::String label = juce::String(i) + ": "
                    + juce::String(name).trim();
                if (label.isEmpty()) label = juce::String(i);
                programBox_.addItem(label, i + 1);   // id 0 is reserved
            }
            programBox_.setSelectedId(mh_get_program(plugin_) + 1,
                                      juce::dontSendNotification);
            // mh_set_program and mh_set_bypass may overlap processing
            // (class 2 in minihost.h), so neither goes through runStateCall.
            programBox_.onChange = [this] {
                const int index = programBox_.getSelectedId() - 1;
                if (index >= 0) { mh_set_program(plugin_, index); markTouched(); }
            };
            programBox_.setBounds(316, 6, 220, kToolbarHeight - 12);
            container->addAndMakeVisible(programBox_);
        }

        // Bypass. mh_set_bypass drives the plugin's own bypass parameter
        // when it publishes one, so this matches what a DAW's bypass does
        // rather than merely muting the node.
        bypassBtn_.setButtonText("Bypass");
        bypassBtn_.setToggleState(mh_get_bypass(plugin_) != 0,
                                  juce::dontSendNotification);
        bypassBtn_.onClick = [this] {
            mh_set_bypass(plugin_, bypassBtn_.getToggleState() ? 1 : 0);
            markTouched();
        };
        bypassBtn_.setBounds(numPrograms > 1 ? 544 : 316, 6, 90, kToolbarHeight - 12);
        container->addAndMakeVisible(bypassBtn_);

        // .vstpreset import/export. The plugin's own editor saves in
        // whatever private format it likes; this is the interchange
        // format other hosts read, and the app could neither write nor
        // load one.
        const int presetX = (numPrograms > 1 ? 544 : 316) + 96;
        loadPresetBtn_.setButtonText("Load preset");
        loadPresetBtn_.onClick = [this] { loadVstPreset(); };
        loadPresetBtn_.setBounds(presetX, 6, 110, kToolbarHeight - 12);
        container->addAndMakeVisible(loadPresetBtn_);

        savePresetBtn_.setButtonText("Save preset");
        savePresetBtn_.onClick = [this] { saveVstPreset(); };
        savePresetBtn_.setBounds(presetX + 116, 6, 110, kToolbarHeight - 12);
        container->addAndMakeVisible(savePresetBtn_);

        const int editorW = editor_ ? editor_->getWidth()  : 480;
        const int editorH = editor_ ? editor_->getHeight() : 100;
        container->setSize(std::max(editorW, 900),
                           editorH + kToolbarHeight);

        setContentOwned(container, /*resizeToFit=*/true);
        centreWithSize(getWidth(), getHeight());
        setVisible(true);

        if (opts_.mode == EditorMode::AutoRenderAndQuit)
        {
            juce::Component::SafePointer<EditorWindow> self(this);
            juce::Timer::callAfterDelay(250, [self] {
                if (self) self->triggerRender(/*quitWhenDone=*/true);
            });
        }
        else if (opts_.mode == EditorMode::ProbeAndQuit)
        {
            juce::Component::SafePointer<EditorWindow> self(this);
            juce::Timer::callAfterDelay(250, [self] {
                if (self) self->startProbe();
            });
        }
    }

    ~EditorWindow() override
    {
        if (tweaker_) tweaker_->stopTimer();
        // The render/probe thread uses plugin_, which is closed below.
        // It joins workerTweaker_ itself, so join it first.
        closing_.store(true);
        workerTweakStop_.store(true);
        if (worker_.joinable())
            worker_.join();
        if (workerTweaker_.joinable())
            workerTweaker_.join();
        if (opts_.owns_plugin && proc_ != nullptr) proc_->removeListener(this);
        editor_.reset();
        if (plugin_ && opts_.owns_plugin)
            mh_close(plugin_);
        plugin_ = nullptr;
    }

    void closeButtonPressed() override
    {
        // Notify the owner. If we're in an exit-on-completion mode the
        // owner will request app quit; otherwise it just deletes us.
        if (on_close_) on_close_(this);
    }

    MH_Plugin* plugin() noexcept { return plugin_; }
    const EditorOptions& options() const noexcept { return opts_; }
    // The node was renamed; capture and sync follow it.
    void setNodeId(const juce::String& id) { opts_.node_id = id; }

    // Encoded plugin state at the last point the document was known to
    // match it (open, capture, sync). Setting it also clears touched().
    const juce::String& stateBaseline() const noexcept { return state_baseline_; }
    void setStateBaseline(juce::String s)
    {
        state_baseline_ = std::move(s);
        touched_.store(false, std::memory_order_relaxed);
    }

    // True once the plugin or this window reported an edit since the last
    // baseline: a parameter change, a program change, non-parameter state,
    // or a preset load.
    bool touched() const noexcept { return touched_.load(std::memory_order_relaxed); }

    // False when two encodes with no edit between them differed at open.
    // Such a plugin's state blob cannot show whether it was edited.
    bool stateStable() const noexcept { return state_stable_; }
    void setStateStable(bool b) noexcept { state_stable_ = b; }

private:
    static constexpr int kToolbarHeight = 32;

    void markTouched() noexcept { touched_.store(true, std::memory_order_relaxed); }

    // May run on any thread, including one the plugin owns.
    void audioProcessorParameterChanged(juce::AudioProcessor*, int, float) override
    { markTouched(); }
    void audioProcessorChanged(juce::AudioProcessor*,
                               const ChangeDetails& d) override
    {
        // Latency and parameter-info updates are not edits.
        if (d.programChanged || d.nonParameterStateChanged) markTouched();
    }

    void runStateCall(const std::function<void()>& fn)
    {
        if (opts_.state_guard) opts_.state_guard(fn);
        else                   fn();
    }

    void triggerRender(bool quitWhenDone)
    {
        if (renderBusy_.exchange(true)) return;
        renderBtn_.setEnabled(false);
        renderBtn_.setButtonText("Rendering...");

        if (worker_.joinable()) worker_.join();  // the previous render, done
        juce::Component::SafePointer<EditorWindow> self(this);
        worker_ = std::thread([this, self, quitWhenDone] {
            juce::String error;
            const bool ok = renderToFile(plugin_, opts_.output_path, error);
            juce::MessageManager::callAsync(
                [self, ok, error, quitWhenDone] {
                if (self == nullptr) return;
                auto& w = *self;
                w.renderBusy_.store(false);
                w.renderBtn_.setEnabled(true);
                w.renderBtn_.setButtonText(ok
                    ? juce::String("Rendered -> " + w.opts_.output_path)
                    : juce::String("Render failed: " + error));
                if (quitWhenDone)
                {
                    auto* app = juce::JUCEApplication::getInstance();
                    if (app)
                    {
                        app->setApplicationReturnValue(ok ? 0 : 1);
                        app->systemRequestedQuit();
                    }
                }
            });
        });
    }

    // Toggles the editor (close then re-create) every kEditorToggleMs
    // during a probe run. Exercises the ctor/dtor path while audio is
    // rendering on the worker.
    void toggleEditorOnce()
    {
        if (proc_ == nullptr) return;
        editor_.reset();
        if (auto* nestedContent = dynamic_cast<juce::Component*>(getContentComponent()))
        {
            if (auto* e = proc_->createEditorIfNeeded())
            {
                editor_.reset(e);
                nestedContent->addAndMakeVisible(e);
                e->setTopLeftPosition(0, kToolbarHeight);
            }
        }
        repaint();
    }

    // Load a .vstpreset and push its component chunk into the plugin.
    // The class_id in the file is not checked against the plugin: hosts
    // differ on how strict to be, and a mismatched chunk simply fails to
    // apply, which is reported rather than guessed at.
    void loadVstPreset()
    {
        preset_chooser_ = std::make_unique<juce::FileChooser>(
            "Load .vstpreset", juce::File(), "*.vstpreset");
        preset_chooser_->launchAsync(
            juce::FileBrowserComponent::openMode
                | juce::FileBrowserComponent::canSelectFiles,
            [this](const juce::FileChooser& fc) {
                const auto file = fc.getResult();
                if (file == juce::File()) return;

                MH_VstPreset preset;
                std::memset(&preset, 0, sizeof(preset));
                char err[512] = {0};
                if (!mh_vstpreset_read(file.getFullPathName().toRawUTF8(),
                                       &preset, err, sizeof(err)))
                {
                    showPresetMessage("Could not read preset", err);
                    return;
                }
                bool ok = false;
                runStateCall([&] {
                    ok = preset.component_state != nullptr
                      && mh_set_state(plugin_, preset.component_state,
                                      preset.component_size) != 0;
                });
                mh_vstpreset_free(&preset);

                if (!ok)
                {
                    showPresetMessage("Could not apply preset",
                                      "the plugin rejected the state chunk "
                                      "(most often it belongs to a different plugin)");
                    return;
                }
                markTouched();
                // The plugin may have jumped to another program.
                if (programBox_.getNumItems() > 0)
                    programBox_.setSelectedId(mh_get_program(plugin_) + 1,
                                              juce::dontSendNotification);
            });
    }

    // Save the plugin's current state as a .vstpreset. The class ID is
    // read from the VST3 bundle's moduleinfo.json; AudioUnits have none,
    // so the export is offered only where it can produce a valid file.
    void saveVstPreset()
    {
        char class_id[64] = {0};
        char err[512] = {0};
        if (!mh_vstpreset_read_class_id_from_bundle(
                opts_.plugin_path.toRawUTF8(), class_id, err, sizeof(err)))
        {
            showPresetMessage("Cannot write a .vstpreset for this plugin",
                              juce::String(err)
                              + "\n\n.vstpreset carries a VST3 class ID; "
                                "AudioUnits and plugins without a readable "
                                "moduleinfo.json have none.");
            return;
        }

        preset_chooser_ = std::make_unique<juce::FileChooser>(
            "Save .vstpreset",
            juce::File::getSpecialLocation(juce::File::userHomeDirectory)
                .getChildFile(juce::File(opts_.plugin_path).getFileNameWithoutExtension()
                              + ".vstpreset"),
            "*.vstpreset");
        const juce::String cid(class_id);
        preset_chooser_->launchAsync(
            juce::FileBrowserComponent::saveMode
                | juce::FileBrowserComponent::canSelectFiles
                | juce::FileBrowserComponent::warnAboutOverwriting,
            [this, cid](const juce::FileChooser& fc) {
                const auto file = fc.getResult();
                if (file == juce::File()) return;

                int size = 0;
                bool read_ok = false;
                std::vector<char> state;
                runStateCall([&] {
                    size = mh_get_state_size(plugin_);
                    if (size <= 0) return;
                    state.resize(static_cast<size_t>(size));
                    read_ok = mh_get_state(plugin_, state.data(), size) != 0;
                });
                if (size <= 0)
                {
                    showPresetMessage("Nothing to save",
                                      "the plugin reports no state");
                    return;
                }
                if (!read_ok)
                {
                    showPresetMessage("Could not read plugin state", "");
                    return;
                }
                char werr[512] = {0};
                if (!mh_vstpreset_write(file.getFullPathName().toRawUTF8(),
                                        cid.toRawUTF8(), state.data(), size,
                                        nullptr, 0, werr, sizeof(werr)))
                {
                    showPresetMessage("Could not write preset", werr);
                }
            });
    }

    void showPresetMessage(const juce::String& title, const juce::String& detail)
    {
        juce::NativeMessageBox::showMessageBoxAsync(
            juce::MessageBoxIconType::WarningIcon, title, detail, this);
    }

    void startProbe()
    {
        const int numParams = mh_get_num_params(plugin_);
        std::fprintf(stderr,
            "probe: %d iterations, %d parameters\n",
            opts_.probe_iters, numParams);

        // Editor open/close toggler every 250 ms during the probe.
        // juce::Timer wraps a lambda for cleanup parity with
        // tweaker_.
        class EditorToggleTimer : public juce::Timer {
        public:
            EditorToggleTimer(EditorWindow* w) : w_(w) {}
            void timerCallback() override { if (w_) w_->toggleEditorOnce(); }
        private:
            EditorWindow* w_;
        };
        editor_toggler_ = std::make_unique<EditorToggleTimer>(this);
        editor_toggler_->startTimer(250);

        tweaker_ = std::make_unique<ParamTweakTimer>(plugin_, numParams);
        tweaker_->startTimer(16);

        workerTweakStop_.store(false);
        workerTweaker_ = std::thread([this, numParams] {
            juce::Random rng;
            while (!workerTweakStop_.load(std::memory_order_relaxed))
            {
                if (numParams > 0)
                {
                    mh_set_param(plugin_,
                                 rng.nextInt(numParams),
                                 rng.nextFloat());
                    ++workerTweakCount_;
                }
                std::this_thread::sleep_for(
                    std::chrono::microseconds(100));
            }
        });

        renderBtn_.setEnabled(false);
        renderBtn_.setButtonText("Probing...");

        if (worker_.joinable()) worker_.join();
        juce::Component::SafePointer<EditorWindow> self(this);
        worker_ = std::thread([this, self] {
            int completed = 0;
            bool ok = true;
            juce::String error;
            for (int i = 0; i < opts_.probe_iters && !closing_.load(); ++i)
            {
                std::fprintf(stderr,
                    "probe: iter %d / %d starting\n",
                    i + 1, opts_.probe_iters);
                if (!renderToFile(plugin_, opts_.output_path, error))
                {
                    ok = false;
                    break;
                }
                ++completed;
            }

            workerTweakStop_.store(true);
            if (workerTweaker_.joinable())
                workerTweaker_.join();

            juce::MessageManager::callAsync(
                [self, ok, error, completed] {
                if (self == nullptr) return;
                auto& w = *self;
                int editorWrites = 0;
                if (w.tweaker_)
                {
                    editorWrites = w.tweaker_->tweakCount();
                    w.tweaker_->stopTimer();
                }
                if (w.editor_toggler_)
                {
                    w.editor_toggler_->stopTimer();
                    w.editor_toggler_.reset();
                }
                std::fprintf(stderr,
                    "probe: %d iterations completed, "
                    "%d editor-thread writes, "
                    "%d worker-thread writes\n",
                    completed, editorWrites, w.workerTweakCount_.load());
                w.renderBtn_.setEnabled(true);
                w.renderBtn_.setButtonText(ok
                    ? juce::String("Probe OK")
                    : juce::String("Probe failed: " + error));
                auto* app = juce::JUCEApplication::getInstance();
                if (app)
                {
                    app->setApplicationReturnValue(ok ? 0 : 1);
                    app->systemRequestedQuit();
                }
            });
        });
    }

public:
    // The plugin's own editor, not the "no editor" placeholder.
    bool hasPluginEditor() const { return editor_ != nullptr; }

private:
    EditorOptions                               opts_;
    MH_Plugin*                                  plugin_ = nullptr;
    juce::AudioProcessor*                       proc_   = nullptr;
    std::function<void(EditorWindow*)>          on_close_;
    juce::String                                state_baseline_;
    std::atomic<bool>                           touched_{false};
    bool                                        state_stable_ = true;
    std::unique_ptr<juce::AudioProcessorEditor> editor_;
    std::unique_ptr<juce::Component>            placeholder_;
    juce::TextButton                            renderBtn_;
    juce::ComboBox                              programBox_;
    juce::ToggleButton                          bypassBtn_;
    juce::TextButton                            loadPresetBtn_;
    juce::TextButton                            savePresetBtn_;
    std::unique_ptr<juce::FileChooser>          preset_chooser_;
    std::atomic<bool>                           renderBusy_{ false };
    std::unique_ptr<ParamTweakTimer>            tweaker_;
    std::unique_ptr<juce::Timer>                editor_toggler_;
    std::thread                                 workerTweaker_;
    std::atomic<bool>                           workerTweakStop_{ true };
    std::atomic<int>                            workerTweakCount_{ 0 };
    std::thread                                 worker_;   // render or probe
    std::atomic<bool>                           closing_{ false };
};

// -------------------------------------------------------------------- //
// Plugin loading helper -- shared by MainWindow's File > Open Plugin   //
// and by the command-line single-plugin shortcut.                      //
// -------------------------------------------------------------------- //

struct LoadedPlugin {
    MH_Plugin*            plugin = nullptr;
    juce::AudioProcessor* proc   = nullptr;
    juce::String          error;
};

// Load a plugin for a standalone editor. When descriptor_xml is non-empty it
// opens via mh_open_desc (AudioUnits, which have no file path); otherwise by
// path via mh_open.
static LoadedPlugin loadPlugin(const juce::String& path,
                               const juce::String& descriptor_xml = {})
{
    LoadedPlugin out;
    char err[512] = {0};
    out.plugin = descriptor_xml.isNotEmpty()
        ? mh_open_desc(descriptor_xml.toRawUTF8(), kSampleRate, kBlockSize,
                       kChannels, kChannels, err, sizeof(err))
        : mh_open(path.toRawUTF8(), kSampleRate, kBlockSize,
                  kChannels, kChannels, err, sizeof(err));
    if (!out.plugin)
    {
        out.error = juce::String(descriptor_xml.isNotEmpty()
                                     ? "mh_open_desc failed: "
                                     : "mh_open failed: ")
                  + juce::String(static_cast<const char*>(err));
        return out;
    }
    out.proc = static_cast<juce::AudioProcessor*>(
        mh_get_juce_processor(out.plugin));
    if (!out.proc)
    {
        mh_close(out.plugin);
        out.plugin = nullptr;
        out.error = "mh_get_juce_processor returned NULL";
    }
    return out;
}

// -------------------------------------------------------------------- //
// MainWindow                                                           //
// -------------------------------------------------------------------- //

// Empty shell with a File menu. closing it quits the app. Holds no
// plugin state itself -- plugin editors live in their own DocumentWindows.
class MainWindow : public juce::DocumentWindow,
                   public juce::MenuBarModel
{
public:
    MainWindow(std::function<void(juce::String)> on_open_plugin,
               std::function<void(juce::String)> on_open_project,
               std::function<void(juce::String)> on_render_project,
               std::function<void()>             on_save_project,
               std::function<void()>             on_save_project_as,
               std::function<void()>             on_new_project,
               std::function<void(int)>          on_open_canvas_plugin_editor,
               std::function<void()>             on_audio_settings,
               std::function<void()>             on_midi_input,
               std::function<void()>             on_start_live,
               std::function<void()>             on_stop_live,
               std::function<void()>             on_transport_play,
               std::function<void()>             on_transport_stop,
               std::function<void()>             on_set_bpm,
               std::function<void()>             on_set_loop)
        : juce::DocumentWindow("minihost",
                               juce::Colours::darkgrey,
                               juce::DocumentWindow::allButtons),
          on_open_plugin_(std::move(on_open_plugin)),
          on_open_project_(std::move(on_open_project)),
          on_render_project_(std::move(on_render_project)),
          on_save_project_(std::move(on_save_project)),
          on_save_project_as_(std::move(on_save_project_as)),
          on_new_project_(std::move(on_new_project)),
          on_open_canvas_plugin_editor_(std::move(on_open_canvas_plugin_editor)),
          on_audio_settings_(std::move(on_audio_settings)),
          on_midi_input_(std::move(on_midi_input)),
          on_start_live_(std::move(on_start_live)),
          on_stop_live_(std::move(on_stop_live)),
          on_transport_play_(std::move(on_transport_play)),
          on_transport_stop_(std::move(on_transport_stop)),
          on_set_bpm_(std::move(on_set_bpm)),
          on_set_loop_(std::move(on_set_loop))
    {
        setUsingNativeTitleBar(true);
        setResizable(/*shouldBeResizable=*/true,
                     /*useBottomRightCornerResizer=*/false);
       #if JUCE_MAC
        juce::MenuBarModel::setMacMainMenu(this);
       #else
        setMenuBar(this);
       #endif

        welcomeLabel_.setText(
            "No project loaded.\n\n"
            "File > New Project        start an empty canvas.\n"
            "File > Open Project...    load an existing project.json.\n"
            "File > Open Plugin...     host a single plugin's editor.\n"
            "File > Render Project File...  render a project.json to disk.\n\n"
            "Once a project is open, right-click the canvas to add nodes;\n"
            "drag from an output port to an input port to connect them.\n"
            "Cmd+R renders it. Audio > Start Live, then Transport: Play\n"
            "plays it and records its output nodes.",
            juce::dontSendNotification);
        welcomeLabel_.setJustificationType(juce::Justification::centred);
        welcomeLabel_.setColour(juce::Label::textColourId,
                                juce::Colours::lightgrey);

        // setContentNonOwned: welcomeLabel_ is a MEMBER, not a heap
        // allocation, so we must keep ownership. setContentOwned would
        // make JUCE call `delete &welcomeLabel_` when the content
        // swaps (e.g. on Open Project / New Project), corrupting the
        // heap.
        setContentNonOwned(&welcomeLabel_, /*resizeToFit=*/false);
        setResizeLimits(640, 400, 16384, 16384);
        // 80% of the display, so a 5-column graph fits on a laptop.
        // A saved size replaces this (restoreWindowStateFromString).
        const auto area = workArea();
        centreWithSize(juce::jlimit(960, 1600, area.getWidth()  * 4 / 5),
                       juce::jlimit(600, 1000, area.getHeight() * 4 / 5));
        setVisible(true);
    }

    // Swap the content area to the canvas displaying `doc`. `doc` must
    // outlive the MainWindow's display of it; we keep a copy in
    // current_doc_ to guarantee that. An empty `project_path`
    // signals an untitled (in-memory only) project.
    void showProject(project::ProjectDocument doc,
                     const juce::File& project_path)
    {
        current_doc_     = std::make_unique<project::ProjectDocument>(std::move(doc));
        current_project_ = project_path;
        has_open_project_ = true;

        if (!canvas_)
        {
            canvas_ = std::make_unique<CanvasComponent>();
            canvas_->setOnOpenPluginEditor(
                [this](int plugin_index) {
                    if (on_open_canvas_plugin_editor_)
                        on_open_canvas_plugin_editor_(plugin_index);
                });
            // Refresh the Edit menu's Undo/Redo enabled state whenever
            // the document is edited or an undo/redo is applied, and
            // notify the app (drives the autosave dirty flag).
            canvas_->setOnDocumentEdited([this]() {
                menuItemsChanged();
                if (on_doc_edited_external_) on_doc_edited_external_();
            });
            if (on_add_plugin_requested_)
                canvas_->setOnAddPluginRequested(on_add_plugin_requested_);
            canvas_->setOnPlayFile(on_play_file_);
            canvas_->setOnStopFile(on_stop_file_);
            canvas_->setOnNodeRenamed(on_node_renamed_);
            status_bar_ = std::make_unique<StatusBar>(
                status_actions_, live_engine_getter_, *canvas_);
            // Notes played on the MIDI input enter steps in the grid.
            note_entry_timer_ = std::make_unique<CallbackTimer>([this] {
                auto* e = live_engine_getter_ ? live_engine_getter_() : nullptr;
                int note = 0, velocity = 0;
                while (e != nullptr && e->popNoteEntry(note, velocity))
                    if (canvas_ != nullptr) canvas_->gridNoteIn(note, velocity);
            });
            note_entry_timer_->startTimerHz(60);
            properties_panel_ = std::make_unique<PropertiesPanel>(*canvas_);
            properties_panel_->setExtraRows(extra_rows_);
            canvas_->setOnSelectionChanged([this]() {
                properties_panel_->refresh();
                menuItemsChanged();
            });
            canvas_->setOnShowProperties([this]() {
                setPropertiesPanelVisible(true);
                properties_panel_->focusFirstField();
            });
            canvas_->setOnOpenProjectFile([this](const juce::File& f) {
                if (on_open_project_) on_open_project_(f.getFullPathName());
            });
            canvas_->setPluginListProvider(plugin_list_);
            project_view_.addAndMakeVisible(canvas_.get());
            project_view_.addAndMakeVisible(status_bar_.get());
            project_view_.addAndMakeVisible(properties_panel_.get());
            project_view_.canvas = canvas_.get();
            project_view_.status = status_bar_.get();
            project_view_.panel  = properties_panel_.get();
        }
        canvas_->setDocument(current_doc_.get());
        canvas_->setProjectDirectory(project_path == juce::File()
                                         ? juce::File()
                                         : project_path.getParentDirectory());
        // setContentNonOwned releases the previous content (welcomeLabel)
        // without deleting it (we still own it).
        setContentNonOwned(&project_view_, /*resizeToFit=*/false);
        setName("minihost: "
                + (project_path == juce::File()
                       ? juce::String("(untitled)")
                       : project_path.getFileName()));
        if (project_path != juce::File()) addRecent(project_path);
        project_view_.resized();
        properties_panel_->refresh();
        menuItemsChanged();
    }

    // The display's usable area (no menu bar or dock) under the window.
    juce::Rectangle<int> workArea() const
    {
        if (const auto* d = juce::Desktop::getInstance().getDisplays()
                                .getDisplayForRect(getScreenBounds()))
            return d->userArea;
        return { 0, 0, 1280, 800 };
    }

    void setPropertiesPanelVisible(bool v)
    {
        project_view_.show_panel = v;
        project_view_.resized();
        menuItemsChanged();
    }

    // The app's scanned plugin list (quick-add) and plugin panel rows.
    void setPluginListProvider(CanvasComponent::PluginListFn fn)
    {
        plugin_list_ = std::move(fn);
        if (canvas_) canvas_->setPluginListProvider(plugin_list_);
    }
    void setPropertiesExtraRows(PropertiesPanel::ExtraRowsFn fn)
    {
        extra_rows_ = std::move(fn);
        if (properties_panel_) properties_panel_->setExtraRows(extra_rows_);
    }
    PropertiesPanel* propertiesPanel() noexcept { return properties_panel_.get(); }

    void setOnAbCompare(std::function<void()> cb) { on_ab_compare_ = std::move(cb); }

    // File > New from Template opens one of these as an untitled project.
    void setOnOpenTemplate(std::function<void(const juce::File&)> cb)
    { on_open_template_ = std::move(cb); }

    // Recently opened projects, kept in `store` (one path per line).
    void setRecentFilesStore(const juce::File& store)
    {
        recent_store_ = store;
        recent_.setMaxNumberOfItems(10);
        recent_.restoreFromString(store.loadFileAsString());
    }
    void addRecent(const juce::File& f)
    {
        recent_.addFile(f);
        if (recent_store_ != juce::File())
        {
            recent_store_.getParentDirectory().createDirectory();
            recent_store_.replaceWithText(recent_.toString());
        }
    }

    // Example projects shipped beside the app: Resources/examples in the
    // macOS bundle, examples/ next to the executable elsewhere.
    static juce::Array<juce::File> templateFiles()
    {
        const auto exe = juce::File::getSpecialLocation(juce::File::currentExecutableFile);
       #if JUCE_MAC
        const auto dir = exe.getParentDirectory().getSiblingFile("Resources").getChildFile("examples");
       #else
        const auto dir = exe.getParentDirectory().getChildFile("examples");
       #endif
        auto files = dir.findChildFiles(juce::File::findFiles, false, "*.json");
        files.sort();
        return files;
    }

    // "08_parallel_fx" -> "Parallel fx"
    static juce::String templateName(const juce::File& f)
    {
        auto s = f.getFileNameWithoutExtension()
                     .trimCharactersAtStart("0123456789").trimCharactersAtStart("_")
                     .replaceCharacter('_', ' ');
        return s.substring(0, 1).toUpperCase() + s.substring(1);
    }

    // Called after Save As assigns a path to a previously-untitled
    // document. Updates the stored path + window title without
    // touching the canvas state.
    void retitleAfterSaveAs(const juce::File& project_path)
    {
        current_project_ = project_path;
        addRecent(project_path);
        if (canvas_) canvas_->setProjectDirectory(project_path.getParentDirectory());
        setName("minihost: " + project_path.getFileName());
        menuItemsChanged();
    }

    project::ProjectDocument* currentDocument() noexcept
    { return current_doc_.get(); }
    const juce::File& currentProjectPath() const noexcept
    { return current_project_; }
    CanvasComponent* canvas() noexcept { return canvas_.get(); }

    // Plugin-library callbacks are set after construction (the ctor
    // already carries many positional callbacks; setters keep the new
    // ones from adding to that list). Both may be null.
    void setOnPluginBrowser(std::function<void()> cb)
    { on_plugin_browser_ = std::move(cb); }
    void setOnAddLibraryPlugin(std::function<void()> cb)
    { on_add_library_plugin_ = std::move(cb); }

    // Canvas "Add Plugin..." delegates here (app shows its shared picker).
    // Stored so it can be attached to the canvas whenever it is created.
    void setOnAddPluginRequested(std::function<void()> cb)
    {
        on_add_plugin_requested_ = std::move(cb);
        if (canvas_)
            canvas_->setOnAddPluginRequested(on_add_plugin_requested_);
    }
    // File > Render (Cmd+R): renders the open document, saved or not.
    void setOnRenderOpenProject(std::function<void()> cb)
    { on_render_open_project_ = std::move(cb); }
    void renderOpenProject()
    { if (has_open_project_ && on_render_open_project_) on_render_open_project_(); }

    // Status bar buttons and engine access. Set before the first
    // showProject().
    void setStatusBar(StatusBar::Actions actions,
                      std::function<LiveEngine*()> engine)
    {
        status_actions_     = std::move(actions);
        live_engine_getter_ = std::move(engine);
    }
    void setOnToggleLoop(std::function<void()> cb)
    { on_toggle_loop_ = std::move(cb); }
    void setLooping(bool on) { looping_ = on; menuItemsChanged(); }

    void setOnToggleApplyEditsLive(std::function<void()> cb)
    { on_toggle_apply_edits_live_ = std::move(cb); }
    void setApplyEditsLive(bool on)
    { apply_edits_live_ = on; menuItemsChanged(); }

    // Node "Play File" / "Stop File" and Audio > Stop File Playback.
    // Set before the first showProject().
    void setOnPlayFile(std::function<void(const juce::File&)> cb)
    { on_play_file_ = std::move(cb); }
    void setOnStopFile(std::function<void()> cb)
    { on_stop_file_ = std::move(cb); }

    // File > Open Plugin... delegates here when set (app shows its shared
    // picker, then hosts the pick in a standalone EditorWindow). When
    // unset, showOpenPluginChooser's raw file chooser is used as a fallback.
    void setOnRequestOpenPlugin(std::function<void()> cb)
    { on_request_open_plugin_ = std::move(cb); }

    // Fired (in addition to the internal menu refresh) whenever a canvas
    // edit / undo / redo mutates the document. The app uses it to mark the
    // working document dirty for autosave.
    void setOnDocumentEditedExternal(std::function<void()> cb)
    { on_doc_edited_external_ = std::move(cb); }
    void setOnNodeRenamed(CanvasComponent::RenamedCb cb)
    {
        on_node_renamed_ = std::move(cb);
        if (canvas_) canvas_->setOnNodeRenamed(on_node_renamed_);
    }

    ~MainWindow() override
    {
       #if JUCE_MAC
        juce::MenuBarModel::setMacMainMenu(nullptr);
       #else
        setMenuBar(nullptr);
       #endif
    }

    void closeButtonPressed() override
    {
        if (auto* app = juce::JUCEApplication::getInstance())
            app->systemRequestedQuit();
    }

    // Unhandled keys bubble up from the canvas.
    bool keyPressed(const juce::KeyPress& key) override
    {
        if (key.getModifiers().isCommandDown()
            && (key.getKeyCode() == 'R' || key.getKeyCode() == 'r'))
        {
            renderOpenProject();
            return true;
        }
        return juce::DocumentWindow::keyPressed(key);
    }

    // ----- juce::MenuBarModel ----- //
    juce::StringArray getMenuBarNames() override
    {
        return { "File", "Edit", "View", "Plugins", "Audio", "Help" };
    }

    juce::PopupMenu getMenuForIndex(int /*topLevelMenuIndex*/,
                                    const juce::String& menuName) override
    {
        juce::PopupMenu m;
        if (menuName == "File")
        {
            m.addItem(kMenuNewProject,    "New Project");
            juce::PopupMenu templates;
            const auto tfiles = templateFiles();
            for (int i = 0; i < tfiles.size(); ++i)
                templates.addItem(kMenuTemplateBase + i, templateName(tfiles[i]));
            m.addSubMenu("New from Template", templates, !tfiles.isEmpty());
            m.addItem(kMenuOpenProject,   "Open Project...");
            juce::PopupMenu recent;
            recent_.createPopupMenuItems(recent, kMenuRecentBase,
                                         /*showFullPaths=*/false, /*dontAddNonExistentFiles=*/true);
            if (recent_.getNumFiles() > 0)
            {
                recent.addSeparator();
                recent.addItem(kMenuClearRecent, "Clear Menu");
            }
            m.addSubMenu("Open Recent", recent, recent_.getNumFiles() > 0);
            m.addItem(kMenuSaveProject,   "Save Project",
                      /*isActive=*/has_open_project_);
            m.addItem(kMenuSaveProjectAs, "Save Project As...",
                      /*isActive=*/has_open_project_);
            m.addSeparator();
            m.addItem(kMenuRender,        "Render...    Cmd+R",
                      /*isActive=*/has_open_project_);
            m.addItem(kMenuRenderProject, "Render Project File...");
            m.addSeparator();
            m.addItem(kMenuOpenPlugin,    "Open Plugin...");
            m.addSeparator();
            m.addItem(kMenuQuit, "Quit");
        }
        else if (menuName == "Edit")
        {
            const bool can_undo = canvas_ != nullptr && canvas_->canUndo();
            const bool can_redo = canvas_ != nullptr && canvas_->canRedo();
            const bool sel = canvas_ != nullptr && canvas_->hasSelection();
            m.addItem(kMenuUndo, "Undo    Cmd+Z",       /*isActive=*/can_undo);
            m.addItem(kMenuRedo, "Redo    Cmd+Shift+Z", /*isActive=*/can_redo);
            m.addSeparator();
            m.addItem(kMenuCut,       "Cut          Cmd+X", sel);
            m.addItem(kMenuCopy,      "Copy         Cmd+C", sel);
            m.addItem(kMenuPaste,     "Paste        Cmd+V", canvas_ != nullptr && canvas_->canPaste());
            m.addItem(kMenuDuplicate, "Duplicate    Cmd+D", sel);
            m.addItem(kMenuDelete,    "Delete       Delete", sel);
            m.addItem(kMenuSelectAll, "Select All   Cmd+A", canvas_ != nullptr);
            m.addSeparator();
            m.addItem(kMenuQuickAdd,  "Add Node...  Cmd+K", has_open_project_);
            m.addItem(kMenuSaveChain, "Save Selection as Chain...  Cmd+G", sel);
        }
        else if (menuName == "View")
        {
            const bool on = canvas_ != nullptr && has_open_project_;
            m.addItem(kMenuZoomIn,     "Zoom In          Cmd+=", on);
            m.addItem(kMenuZoomOut,    "Zoom Out         Cmd+-", on);
            m.addItem(kMenuActualSize, "Actual Size      Cmd+1", on);
            m.addItem(kMenuFit,        "Fit to Window    Cmd+0", on);
            m.addSeparator();
            m.addItem(kMenuShowPanel, "Properties Panel", on, project_view_.show_panel);
        }
        else if (menuName == "Plugins")
        {
            m.addItem(kMenuPluginBrowser, "Plugin Browser / Scan...");
            m.addItem(kMenuAddLibraryPlugin, "Add Plugin from Library...",
                      /*isActive=*/has_open_project_);
        }
        else if (menuName == "Audio")
        {
            m.addItem(kMenuAudioSettings, "Audio Device Settings...");
            m.addItem(kMenuMidiInput,     "MIDI Input...");
            m.addSeparator();
            m.addItem(kMenuStartLive,
                      live_running_ ? "Restart Live"
                                    : "Start Live",
                      /*isActive=*/has_open_project_);
            m.addItem(kMenuStopLive, "Stop Live",
                      /*isActive=*/live_running_);
            m.addSeparator();
            m.addItem(kMenuTransportPlay, "Transport: Play (records outputs)",
                      /*isActive=*/has_open_project_);
            m.addItem(kMenuTransportStop, "Transport: Stop",
                      /*isActive=*/live_running_);
            m.addItem(kMenuSetBpm, "Set BPM...",
                      /*isActive=*/has_open_project_);
            m.addItem(kMenuSetLoop, "Set Loop Region...",
                      /*isActive=*/live_running_);
            m.addItem(kMenuLoop, "Loop", /*isEnabled=*/true, /*isTicked=*/looping_);
            m.addSeparator();
            m.addItem(kMenuApplyEditsLive, "Apply Edits While Live",
                      /*isEnabled=*/true, /*isTicked=*/apply_edits_live_);
            m.addSeparator();
            m.addItem(kMenuStopFile, "Stop File Playback");
            m.addItem(kMenuAbCompare, "A/B Compare...", has_open_project_);
        }
        else if (menuName == "Help")
        {
            m.addItem(kMenuAbout, "About minihost");
        }
        return m;
    }

    void menuItemSelected(int menuItemID, int /*topLevelMenuIndex*/) override
    {
        if (menuItemID >= kMenuRecentBase && menuItemID < kMenuRecentBase + 100)
        {
            const auto f = recent_.getFile(menuItemID - kMenuRecentBase);
            if (on_open_project_) on_open_project_(f.getFullPathName());
            return;
        }
        if (menuItemID >= kMenuTemplateBase && menuItemID < kMenuTemplateBase + 1000)
        {
            const auto files = templateFiles();
            const int i = menuItemID - kMenuTemplateBase;
            if (i < files.size() && on_open_template_) on_open_template_(files[i]);
            return;
        }
        auto* c = canvas_.get();
        switch (menuItemID)
        {
        case kMenuOpenPlugin:
            if (on_request_open_plugin_) on_request_open_plugin_();
            else                         showOpenPluginChooser();
            break;
        case kMenuOpenProject:   showOpenProjectChooser(); break;
        case kMenuNewProject:
            if (on_new_project_) on_new_project_();
            break;
        case kMenuSaveProject:
            if (on_save_project_) on_save_project_();
            break;
        case kMenuSaveProjectAs:
            if (on_save_project_as_) on_save_project_as_();
            break;
        case kMenuRenderProject: showRenderProjectChooser(); break;
        case kMenuRender:
            renderOpenProject();
            break;
        case kMenuStopFile: if (on_stop_file_) on_stop_file_(); break;
        case kMenuAbCompare: if (on_ab_compare_) on_ab_compare_(); break;
        case kMenuLoop: if (on_toggle_loop_) on_toggle_loop_(); break;
        case kMenuApplyEditsLive:
            if (on_toggle_apply_edits_live_) on_toggle_apply_edits_live_();
            break;
        case kMenuUndo: if (canvas_ != nullptr) canvas_->undo(); break;
        case kMenuRedo: if (canvas_ != nullptr) canvas_->redo(); break;
        case kMenuCut:        if (c) c->cutSelection();       break;
        case kMenuCopy:       if (c) c->copySelection();      break;
        case kMenuPaste:      if (c) c->paste();              break;
        case kMenuDuplicate:  if (c) c->duplicateSelection(); break;
        case kMenuSaveChain:  if (c) c->promptSaveAsChain(); break;
        case kMenuDelete:     if (c) c->deleteSelection();    break;
        case kMenuSelectAll:  if (c) c->selectAll();          break;
        case kMenuQuickAdd:   if (c) c->showQuickAdd();       break;
        case kMenuZoomIn:     if (c) c->zoomBy(1.25f);        break;
        case kMenuZoomOut:    if (c) c->zoomBy(1.0f / 1.25f); break;
        case kMenuActualSize: if (c) c->resetZoom();          break;
        case kMenuFit:        if (c) c->fitToView();          break;
        case kMenuShowPanel:  setPropertiesPanelVisible(!project_view_.show_panel); break;
        case kMenuClearRecent:
            recent_.clear();
            if (recent_store_ != juce::File()) recent_store_.replaceWithText({});
            break;
        case kMenuPluginBrowser:
            if (on_plugin_browser_) on_plugin_browser_(); break;
        case kMenuAddLibraryPlugin:
            if (on_add_library_plugin_) on_add_library_plugin_(); break;
        case kMenuAudioSettings: if (on_audio_settings_) on_audio_settings_(); break;
        case kMenuMidiInput:     if (on_midi_input_)     on_midi_input_();     break;
        case kMenuStartLive:     if (on_start_live_)     on_start_live_();     break;
        case kMenuStopLive:      if (on_stop_live_)      on_stop_live_();      break;
        case kMenuTransportPlay: if (on_transport_play_) on_transport_play_(); break;
        case kMenuTransportStop: if (on_transport_stop_) on_transport_stop_(); break;
        case kMenuSetBpm:        if (on_set_bpm_)        on_set_bpm_();        break;
        case kMenuSetLoop:       if (on_set_loop_)       on_set_loop_();       break;
        case kMenuQuit:
            if (auto* app = juce::JUCEApplication::getInstance())
                app->systemRequestedQuit();
            break;
        case kMenuAbout: showAboutDialog(); break;
        default: break;
        }
    }

private:
    enum MenuId {
        kMenuOpenPlugin = 1,
        kMenuNewProject,
        kMenuOpenProject,
        kMenuSaveProject,
        kMenuSaveProjectAs,
        kMenuRenderProject,
        kMenuUndo,
        kMenuRedo,
        kMenuPluginBrowser,
        kMenuAddLibraryPlugin,
        kMenuAudioSettings,
        kMenuMidiInput,
        kMenuStartLive,
        kMenuStopLive,
        kMenuTransportPlay,
        kMenuTransportStop,
        kMenuSetBpm,
        kMenuSetLoop,
        kMenuQuit,
        kMenuAbout,
        kMenuRender,
        kMenuStopFile,
        kMenuLoop,
        kMenuApplyEditsLive,
        kMenuCut,
        kMenuCopy,
        kMenuPaste,
        kMenuDuplicate,
        kMenuDelete,
        kMenuSelectAll,
        kMenuQuickAdd,
        kMenuSaveChain,
        kMenuZoomIn,
        kMenuZoomOut,
        kMenuActualSize,
        kMenuFit,
        kMenuShowPanel,
        kMenuClearRecent,
        kMenuAbCompare,
        kMenuRecentBase   = 1000,
        kMenuTemplateBase = 2000,
    };

    // Canvas and properties panel above, status bar below.
    struct ProjectView : juce::Component
    {
        juce::Component* canvas = nullptr;
        juce::Component* status = nullptr;
        juce::Component* panel  = nullptr;
        bool             show_panel = true;
        void resized() override
        {
            if (canvas == nullptr) return;
            auto r = getLocalBounds();
            status->setBounds(r.removeFromBottom(StatusBar::kHeight));
            panel->setVisible(show_panel);
            if (show_panel) panel->setBounds(r.removeFromRight(PropertiesPanel::kWidth));
            canvas->setBounds(r);
        }
    };

    void showOpenPluginChooser()
    {
        chooser_ = std::make_unique<juce::FileChooser>(
            "Choose a plugin",
            juce::File("/Library/Audio/Plug-Ins"),
            "*.vst3;*.component;*.lv2;*.clap");

        const int flags = juce::FileBrowserComponent::openMode
                        | juce::FileBrowserComponent::canSelectFiles
                        | juce::FileBrowserComponent::canSelectDirectories;
        chooser_->launchAsync(flags,
            [this](const juce::FileChooser& fc) {
                const auto file = fc.getResult();
                if (file == juce::File()) return;
                if (on_open_plugin_) on_open_plugin_(file.getFullPathName());
            });
    }

    void showOpenProjectChooser()
    {
        chooser_ = std::make_unique<juce::FileChooser>(
            "Choose a project JSON file",
            juce::File(),
            "*.json");
        const int flags = juce::FileBrowserComponent::openMode
                        | juce::FileBrowserComponent::canSelectFiles;
        chooser_->launchAsync(flags,
            [this](const juce::FileChooser& fc) {
                const auto file = fc.getResult();
                if (file == juce::File()) return;
                if (on_open_project_) on_open_project_(file.getFullPathName());
            });
    }

    void showRenderProjectChooser()
    {
        chooser_ = std::make_unique<juce::FileChooser>(
            "Choose a project JSON file",
            juce::File(),
            "*.json");
        const int flags = juce::FileBrowserComponent::openMode
                        | juce::FileBrowserComponent::canSelectFiles;
        chooser_->launchAsync(flags,
            [this](const juce::FileChooser& fc) {
                const auto file = fc.getResult();
                if (file == juce::File()) return;
                if (on_render_project_) on_render_project_(file.getFullPathName());
            });
    }

    void showAboutDialog()
    {
        juce::AlertWindow::showMessageBoxAsync(
            juce::AlertWindow::InfoIcon,
            "minihost",
            "minihost desktop (Phase 1 shell)\n\n"
            "File > Open Plugin... hosts a single plugin in its own window.\n"
            "Right-click the canvas > Add Plugin... adds one to the graph.\n"
            "Both show your scanned plugin library (with a Browse-to-file "
            "fallback); populate it via Plugins > Plugin Browser / Scan...\n\n"
            "Note: plugins run in-process, so a misbehaving plugin can crash "
            "the app and lose unsaved edits. Your work is autosaved every few "
            "seconds; after an unclean exit minihost offers to recover it on "
            "the next launch. Save often (Cmd/Ctrl+S).");
    }

    std::function<void(juce::String)>  on_open_plugin_;
    std::function<void(juce::String)>  on_open_project_;
    std::function<void(juce::String)>  on_render_project_;
    std::function<void()>              on_save_project_;
    std::function<void()>              on_save_project_as_;
    std::function<void()>              on_new_project_;
    std::function<void(int)>           on_open_canvas_plugin_editor_;
    std::function<void()>              on_audio_settings_;
    std::function<void()>              on_midi_input_;
    std::function<void()>              on_start_live_;
    std::function<void()>              on_stop_live_;
    std::function<void()>              on_transport_play_;
    std::function<void()>              on_transport_stop_;
    std::function<void()>              on_set_bpm_;
    std::function<void()>              on_set_loop_;
    std::function<void()>              on_plugin_browser_;
    std::function<void()>              on_add_library_plugin_;
    std::function<void()>              on_add_plugin_requested_;
    std::function<void()>              on_request_open_plugin_;
    std::function<void()>              on_doc_edited_external_;
    CanvasComponent::RenamedCb         on_node_renamed_;
    std::function<void()>              on_render_open_project_;
    std::function<void(const juce::File&)> on_play_file_;
    std::function<void()>              on_stop_file_;
    juce::Label                        welcomeLabel_;
    std::unique_ptr<juce::FileChooser> chooser_;
    juce::TooltipWindow                tooltip_window_;  // shows canvas pin and button tooltips
    std::unique_ptr<CanvasComponent>   canvas_;
    std::unique_ptr<StatusBar>         status_bar_;
    std::unique_ptr<CallbackTimer>     note_entry_timer_;   // after canvas_: stops first
    std::unique_ptr<PropertiesPanel>   properties_panel_;  // after canvas_: it refers to it
    ProjectView                        project_view_;
    CanvasComponent::PluginListFn      plugin_list_;
    PropertiesPanel::ExtraRowsFn       extra_rows_;
    std::function<void(const juce::File&)> on_open_template_;
    std::function<void()>              on_ab_compare_;
    juce::RecentlyOpenedFilesList      recent_;
    juce::File                         recent_store_;
    StatusBar::Actions                 status_actions_;
    std::function<LiveEngine*()>       live_engine_getter_;
    std::function<void()>              on_toggle_loop_;
    bool                               looping_ = false;
    std::function<void()>              on_toggle_apply_edits_live_;
    bool                               apply_edits_live_ = true;
    std::unique_ptr<project::ProjectDocument> current_doc_;
    juce::File                         current_project_;
    bool                               has_open_project_ = false;

public:
    bool                               live_running_     = false;
    void setLiveRunning(bool r) { live_running_ = r; menuItemsChanged(); }
};

// -------------------------------------------------------------------- //
// ProjectRenderJob: juce::ThreadWithProgressWindow wrapping the C++   //
// project renderer. Modal progress bar with a Cancel button; the      //
// thread sets the cancel flag on cancellation.                         //
// -------------------------------------------------------------------- //

// Self-deleting render job. Construct on the heap; call launchThread()
// to spawn the worker and show the modal progress window. When the
// thread finishes, threadComplete fires on the message thread, posts
// a success/failure alert, and deletes the job.
class ProjectRenderJob : public juce::ThreadWithProgressWindow
{
public:
    // `done`, when set, replaces the success alert and is called with
    // whether the sinks were written; a failure still shows an alert.
    static void launch(project::ProjectDocument doc,
                       const juce::String& title,
                       project::RenderOptions options = {},
                       std::function<void(bool)> done = {})
    {
        // Lifetime: deletes itself in threadComplete(), or in cancelAll().
        auto* job = new ProjectRenderJob(std::move(doc), title, options);
        job->done_ = std::move(done);
        job->launchThread();
    }

    // Stops every running render and waits for it. Called from shutdown():
    // a render left running would keep calling plugins during teardown. A
    // cancelled render writes no sinks.
    static void cancelAll()
    {
        const auto jobs = running();
        for (auto* job : jobs)
        {
            job->signalThreadShouldExit();
            job->waitForThreadToExit(-1);
            delete job;
        }
    }

    ~ProjectRenderJob() override { running().removeFirstMatchingValue(this); }

    void run() override
    {
        try {
            auto loaded = project::loadProject(doc_);
            setStatusMessage("Rendering...");

            std::atomic<bool> cancel{ false };
            juce::String err;
            const bool ok = project::renderProject(
                *loaded, cancel,
                [this, &cancel](int done, int total) {
                    if (threadShouldExit()) cancel.store(true);
                    setProgress(total > 0
                                ? (double) done / (double) total
                                : 0.0);
                },
                err, options_);
            if (!ok)
            {
                error_ = (err == "cancelled")
                       ? juce::String("Render cancelled.") : err;
                return;
            }
            for (const auto& on : loaded->doc.outputs)
                written_sinks_.emplace_back(on.id, on.sink);
            succeeded_ = true;
        } catch (const std::exception& e) {
            error_ = juce::String(e.what());
        }
    }

    void threadComplete(bool /*userPressedCancel*/) override
    {
        if (done_) done_(succeeded_);
        if (succeeded_ && !done_)
        {
            juce::String body = "Rendered:\n";
            for (const auto& kv : written_sinks_)
                body += "  " + kv.first + "  ->  "
                     + kv.second.getFullPathName() + "\n";
            juce::AlertWindow::showMessageBoxAsync(
                juce::AlertWindow::InfoIcon,
                "Render complete", body);
        }
        else if (!succeeded_)
        {
            juce::AlertWindow::showMessageBoxAsync(
                juce::AlertWindow::WarningIcon,
                "Render failed",
                error_);
        }
        delete this;
    }

private:
    ProjectRenderJob(project::ProjectDocument doc,
                     const juce::String& title,
                     project::RenderOptions options)
        : juce::ThreadWithProgressWindow(
              juce::String("Rendering ") + title,
              /*hasProgressBar=*/true,
              /*hasCancelButton=*/true),
          doc_(std::move(doc)),
          options_(options)
    {
        setStatusMessage("Loading project...");
        running().add(this);
    }

    // Message thread only.
    static juce::Array<ProjectRenderJob*>& running()
    {
        static juce::Array<ProjectRenderJob*> jobs;
        return jobs;
    }

    project::ProjectDocument doc_;
    project::RenderOptions  options_;
    bool                    succeeded_ = false;
    juce::String            error_;
    std::vector<std::pair<juce::String, juce::File>> written_sinks_;
    std::function<void(bool)> done_;
};

// -------------------------------------------------------------------- //
// DesktopApplication                                                   //
// -------------------------------------------------------------------- //

class DesktopApplication : public juce::JUCEApplication
{
public:
    const juce::String getApplicationName() override    { return "minihost"; }
    // Release version, generated from pyproject.toml into minihost_version.h
    // by the top-level CMakeLists. Previously hardcoded "0.0.0", which meant
    // the About box and the macOS bundle disagreed with every other artifact
    // in a release.
    const juce::String getApplicationVersion() override { return MINIHOST_VERSION; }
    bool moreThanOneInstanceAllowed() override          { return true; }

    void initialise(const juce::String& cmdLine) override
    {
        // This is a JUCE app: it already owns the process's MessageManager on
        // the main thread. libminihost otherwise spins up its OWN message
        // thread on the first mh_open (for headless callers -- Python/CLI --
        // that have none). In this process that second thread is redundant:
        // it never becomes the real message thread, so plugin construction is
        // no more/less on-the-message-thread with it than without, and at
        // process exit it is left joinable, which std::terminate()s (the
        // "aborts on exit after a plugin load" symptom). Disable it here,
        // before any mh_open, so construction runs inline on our own threads
        // and teardown is clean. Respect an explicit override if the user set
        // one. Must precede the scan-worker relaunch so children inherit it.
        // (setenv is POSIX; MSVC has no setenv, so branch on the platform.
        // Both paths honor an existing value -- POSIX via overwrite=0, Windows
        // via the explicit getenv guard, since _putenv_s always overwrites.)
        if (std::getenv("MINIHOST_MESSAGE_THREAD") == nullptr)
        {
           #if JUCE_WINDOWS
            _putenv_s("MINIHOST_MESSAGE_THREAD", "0");
           #else
            setenv("MINIHOST_MESSAGE_THREAD", "0", /*overwrite=*/0);
           #endif
        }

        // Plugin-scan worker detection MUST come first: when the parent's
        // out-of-process scanner launches a child, it relaunches this same
        // binary with the scanner UID token. If that's us, become the worker
        // (no GUI, no other modes) and return. Any other command line makes
        // initialiseFromCommandLine return false and falls through unchanged.
        {
            auto worker = std::make_unique<PluginScannerSubprocess>();
            if (worker->initialiseFromCommandLine(cmdLine, kScannerProcessUID))
            {
                scanner_subprocess_ = std::move(worker);
                return;
            }
        }

        auto args = juce::ArgumentList("minihost_desktop", cmdLine);

        // Headless project render: short-circuits all GUI setup.
        if (args.containsOption("--render-project"))
        {
            const auto path = args.removeValueForOption("--render-project");
            if (path.isEmpty())
            {
                std::fprintf(stderr,
                    "--render-project requires a path\n");
                setApplicationReturnValue(2);
                quit();
                return;
            }
            project::RenderOptions opts;
            if (args.containsOption("--render-tail"))
                opts.tail_seconds = args.removeValueForOption("--render-tail")
                                        .getDoubleValue();
            const bool midi_log = args.removeOptionIfFound("--render-midi-log");
            runHeadlessProjectRender(juce::File(path), opts, midi_log);
            return;
        }

        if (args.containsOption("--live-selftest"))
        {
            const auto path = args.removeValueForOption("--live-selftest");
            LiveSelfTestOptions o;
            o.loop   = args.removeOptionIfFound("--live-loop");
            o.reseed = args.removeOptionIfFound("--live-reseed");
            o.restart = args.removeOptionIfFound("--live-restart");
            if (args.containsOption("--live-callback"))
                o.callback_frames
                    = args.removeValueForOption("--live-callback").getIntValue();
            if (args.containsOption("--live-device-input"))
                o.device_input = juce::File(
                    args.removeValueForOption("--live-device-input"));
            if (args.containsOption("--live-midi-in"))
                o.midi_in = juce::File(args.removeValueForOption("--live-midi-in"));
            setApplicationReturnValue(runLiveSelfTest(juce::File(path), o));
            quit();
            return;
        }

        if (args.containsOption("--live-state-selftest"))
        {
            const auto path = args.removeValueForOption("--live-state-selftest");
            setApplicationReturnValue(runLiveStateSelfTest(juce::File(path)));
            quit();
            return;
        }

        if (args.containsOption("--live-failure-selftest"))
        {
            const auto path = args.removeValueForOption("--live-failure-selftest");
            setApplicationReturnValue(runLiveFailureSelfTest(juce::File(path)));
            quit();
            return;
        }

        if (args.containsOption("--live-transport-selftest"))
        {
            const auto path = args.removeValueForOption("--live-transport-selftest");
            setApplicationReturnValue(runLiveTransportSelfTest(juce::File(path)));
            quit();
            return;
        }

        if (args.containsOption("--recorder-selftest"))
        {
            const auto path = args.removeValueForOption("--recorder-selftest");
            setApplicationReturnValue(runRecorderSelfTest(juce::File(path)));
            quit();
            return;
        }

        // Headless save round-trip: parse, immediately save to
        // <input>.resaved.json. Used to verify the C++ saveProjectFile
        // path against the Python parser without needing UI input.
        if (args.containsOption("--save-roundtrip"))
        {
            const auto path = args.removeValueForOption("--save-roundtrip");
            if (path.isEmpty())
            {
                std::fprintf(stderr,
                    "--save-roundtrip requires a path\n");
                setApplicationReturnValue(2);
                quit();
                return;
            }
            runSaveRoundtrip(juce::File(path));
            return;
        }

        if (args.removeOptionIfFound("--note-entry-selftest"))
        {
            setApplicationReturnValue(runNoteEntrySelfTest());
            quit();
            return;
        }

        if (args.removeOptionIfFound("--ab-selftest"))
        {
            setApplicationReturnValue(runAbSelfTest());
            quit();
            return;
        }

        if (args.containsOption("--canvas-script"))
        {
            const auto path = args.removeValueForOption("--canvas-script");
            if (path.isEmpty())
            {
                std::fprintf(stderr, "--canvas-script requires a path\n");
                setApplicationReturnValue(2);
                quit();
                return;
            }
            setApplicationReturnValue(runCanvasScript(juce::File(path)));
            quit();
            return;
        }

        // Headless undo/redo self-test: exercises the UndoHistory core +
        // ProjectDocument snapshot/restore through the production
        // serializer, with no GUI. Exit 0 on success, 1 on any failed
        // invariant. Driven by tests/test_desktop_undo.py.
        if (args.containsOption("--undo-selftest"))
        {
            const auto path = args.removeValueForOption("--undo-selftest");
            if (path.isEmpty())
            {
                std::fprintf(stderr, "--undo-selftest requires a path\n");
                setApplicationReturnValue(2);
                quit();
                return;
            }
            runUndoSelfTest(juce::File(path));
            return;
        }

        // Headless autosave self-test: exercises the crash-recovery sidecar
        // lifecycle (write snapshot + meta, read it back, clear) through the
        // production save/parse paths, with no GUI. Uses
        // MINIHOST_DESKTOP_SETTINGS_DIR for a hermetic sidecar location. Exit
        // 0 on success, 1 on any broken invariant. Driven by
        // tests/test_desktop_autosave.py.
        if (args.containsOption("--autosave-selftest"))
        {
            const auto path = args.removeValueForOption("--autosave-selftest");
            if (path.isEmpty())
            {
                std::fprintf(stderr, "--autosave-selftest requires a path\n");
                setApplicationReturnValue(2);
                quit();
                return;
            }
            runAutosaveSelfTest(juce::File(path));
            return;
        }

        // Plugin Browser dialog lifetime self-test. Unlike the other
        // selftests this one needs a real X display (it creates windows);
        // on headless Linux run it under xvfb. Driven by
        // tests/test_desktop_pluginbrowser.py.
        if (args.containsOption("--plugin-browser-selftest"))
        {
            runPluginBrowserSelfTest();
            return;
        }

        // Editor-close sync decision against a real plugin editor window.
        // Needs a display, like --plugin-browser-selftest. Driven by
        // tests/test_desktop_editor_sync.py.
        if (args.containsOption("--editor-sync-selftest"))
        {
            const auto path = args.removeValueForOption("--editor-sync-selftest");
            if (path.isEmpty())
            {
                std::fprintf(stderr, "--editor-sync-selftest requires a plugin path\n");
                setApplicationReturnValue(2);
                quit();
                return;
            }
            setApplicationReturnValue(runEditorSyncSelfTest(path));
            quit();
            return;
        }

        // Headless plugin scan: register the host formats, scan the given
        // (or default) directories in-process, and write the resulting
        // KnownPluginList to XML. Proves addDefaultFormatsToManager yields
        // working scanners and seeds the library from the CLI. Exit 0 on a
        // completed scan (even if it found nothing), 2 on a bad argument.
        if (args.containsOption("--scan-plugins"))
        {
            const auto paths   = args.removeValueForOption("--scan-plugins");
            const auto out_arg = args.containsOption("--scan-out")
                               ? args.removeValueForOption("--scan-out")
                               : juce::String();
            const auto fmt_arg = args.containsOption("--scan-format")
                               ? args.removeValueForOption("--scan-format")
                               : juce::String();
            const bool oop = args.removeOptionIfFound("--scan-oop");
            runPluginScan(paths, out_arg, fmt_arg, oop);
            return;
        }

        EditorOptions cli{};
        cli.output_path = juce::String(kDefaultOut);

        if (args.removeOptionIfFound("--auto-render"))
            cli.mode = EditorMode::AutoRenderAndQuit;
        if (args.removeOptionIfFound("--probe"))
            cli.mode = EditorMode::ProbeAndQuit;
        if (args.containsOption("--iterations"))
        {
            cli.probe_iters =
                args.removeValueForOption("--iterations").getIntValue();
            if (cli.probe_iters < 1) cli.probe_iters = 1;
        }

        // A project file argument opens in the app shell, not as a plugin.
        juce::File project_arg;
        if (args.arguments.size() == 1
            && args.arguments[0].text.endsWithIgnoreCase(".json"))
        {
            project_arg = juce::File::getCurrentWorkingDirectory()
                              .getChildFile(args.arguments[0].text);
            args.arguments.clear();
        }

        const bool has_plugin_arg = args.arguments.size() >= 1;
        if (has_plugin_arg)
        {
            cli.plugin_path = args.arguments[0].text;
            if (args.arguments.size() >= 2)
                cli.output_path = args.arguments[1].text;
        }

        // The --auto-render / --probe modes both require a plugin
        // path on the command line (they're non-interactive).
        if (cli.mode != EditorMode::Interactive && !has_plugin_arg)
        {
            std::fprintf(stderr,
                "usage: minihost_desktop "
                "[--auto-render | --probe [--iterations=N]] "
                "<plugin_path> [output.wav]\n");
            setApplicationReturnValue(2);
            quit();
            return;
        }

        if (cli.mode == EditorMode::ProbeAndQuit)
            startWatchdog(15 * cli.probe_iters + 30);

        // Restore audio device / MIDI input choice from prior runs.
        // Headless modes (auto-render / probe / single-plugin shortcut)
        // don't open a MainWindow but still benefit from the load
        // (cheap; no callback attached without Start Live).
        loadSettingsFromDisk();

        if (has_plugin_arg)
        {
            // Single-plugin shortcut: skip the MainWindow.
            openPluginEditor(cli);
        }
        else
        {
            // App shell: empty MainWindow waiting for File > Open Plugin.
            mainWindow_ = std::make_unique<MainWindow>(
                [this](juce::String path) {
                    EditorOptions opts{};
                    opts.plugin_path = path;
                    opts.output_path = juce::String(kDefaultOut);
                    opts.mode        = EditorMode::Interactive;
                    openPluginEditor(opts);
                },
                [this](juce::String project_path) {
                    confirmDiscardUnsaved("opening another project",
                        [this, project_path]() {
                            openProjectInCanvas(juce::File(project_path));
                        });
                },
                [this](juce::String project_path) {
                    runProjectRender(juce::File(project_path));
                },
                [this]() { saveCurrentProject(); },
                [this]() { saveCurrentProjectAs(); },
                [this]() {
                    confirmDiscardUnsaved("starting a new project",
                                          [this]() { newProject(); });
                },
                [this](int plugin_index) {
                    openCanvasPluginEditor(plugin_index);
                },
                [this]() { showAudioSettings(); },
                [this]() { showMidiInputDialog(); },
                [this]() { startLive(); },
                [this]() { stopLive(); },
                [this]() { transportPlay(); },
                [this]() { transportStop(); },
                [this]() { showBpmDialog(); },
                [this]() { showLoopDialog(); });
            mainWindow_->setOnPluginBrowser([this]() { showPluginBrowser(); });
            mainWindow_->setPluginListProvider([this]() { return known_plugins_.getTypes(); });
            mainWindow_->setOnAbCompare([this]() { showAbCompare(); });
            mainWindow_->setRecentFilesStore(settingsFile().getSiblingFile("recent_projects.txt"));
            mainWindow_->setOnOpenTemplate([this](const juce::File& f) {
                confirmDiscardUnsaved("starting a new project",
                                      [this, f]() { openTemplate(f); });
            });
            mainWindow_->setOnToggleApplyEditsLive([this]() {
                apply_edits_live_ = !apply_edits_live_;
                mainWindow_->setApplyEditsLive(apply_edits_live_);
                if (apply_edits_live_) maybeApplyLiveEdit();
            });
            mainWindow_->setOnRenderOpenProject([this]() {
                if (!mainWindow_) return;
                auto* doc = mainWindow_->currentDocument();
                if (doc == nullptr) return;
                const auto& path = mainWindow_->currentProjectPath();
                showRenderOptions(*doc, path == juce::File()
                                            ? juce::String("(untitled)")
                                            : path.getFileName());
            });
            mainWindow_->setOnToggleLoop([this]() { toggleLoop(); });
            mainWindow_->setStatusBar(
                StatusBar::Actions{
                    [this]() {
                        if (live_ && live_->loadedProject() != nullptr) stopLive();
                        else                             startLive();
                    },
                    [this]() { transportPlay(); },
                    [this]() {
                        if (live_) live_->stopPreview();
                        transportStop();
                    },
                    [this]() { toggleLoop(); },
                    [this]() { mainWindow_->renderOpenProject(); } },
                [this]() { return live_.get(); });
            mainWindow_->setOnPlayFile([this](const juce::File& f) {
                juce::String err;
                if (!ensureLiveEngine().startPreview(f, err))
                    juce::AlertWindow::showMessageBoxAsync(
                        juce::AlertWindow::WarningIcon,
                        "Could not play file", err);
            });
            mainWindow_->setOnStopFile([this]() {
                if (live_) live_->stopPreview();
            });
            mainWindow_->setOnAddLibraryPlugin(
                [this]() { showAddLibraryPluginMenu(); });

            // Route the canvas "Add Plugin..." and File > Open Plugin...
            // through the shared library picker (scanned list + browse +
            // scan). Add Plugin adds a node; Open Plugin hosts the pick in
            // a standalone editor window.
            mainWindow_->setOnAddPluginRequested([this]() {
                if (mainWindow_ == nullptr) return;
                auto* canvas = mainWindow_->canvas();
                if (canvas == nullptr) return;
                showPluginPicker([canvas](const juce::PluginDescription& pd) {
                    canvas->addPluginFromDescription(pd);
                });
            });
            mainWindow_->setOnRequestOpenPlugin([this]() {
                showPluginPicker([this](const juce::PluginDescription& pd) {
                    openPluginEditorFromDescription(pd);
                });
            });

            // Plugin library: register the host formats and restore the
            // previously-scanned plugin list. Scanning is user-driven
            // via the Plugin Browser; nothing is scanned at startup.
            addHostFormats(plugin_format_manager_);
            // Scan plugins out-of-process so a plugin that crashes or calls
            // exit() during instantiation-during-scan takes down only a
            // disposable child, not the app. Routes both the interactive
            // PluginListComponent scan and Add Plugin from Library probes.
            {
                auto scanner = std::make_unique<OutOfProcessPluginScanner>();
                // Runs on the scan thread; the alert goes to the message thread.
                scanner->setOnScannerFailure([](const juce::String& msg) {
                    juce::MessageManager::callAsync([msg] {
                        juce::AlertWindow::showMessageBoxAsync(
                            juce::AlertWindow::WarningIcon,
                            "Plugin scan stopped", msg);
                    });
                });
                known_plugins_.setCustomScanner(std::move(scanner));
            }
            loadKnownPlugins();
            // Persist scan results on the heartbeat, not only at clean exit,
            // so a crash after a scan keeps the scan.
            library_listener_.fn = [this]() { library_dirty_ = true; };
            known_plugins_.addChangeListener(&library_listener_);

            // Autosave: the canvas marks the working document dirty on every
            // edit; a heartbeat timer snapshots it to a sidecar so a plugin
            // crash costs at most kAutosaveIntervalMs of unsaved editing. Only
            // the GUI shell participates (headless modes share the settings
            // dir but must not touch a crashed session's recovery file).
            mainWindow_->setOnNodeRenamed(
                [this](const juce::String& old_id, const juce::String& new_id) {
                    for (auto* w : editors_)
                        if (w->options().node_id == old_id) w->setNodeId(new_id);
                });
            mainWindow_->setOnDocumentEditedExternal([this]() {
                doc_dirty_ = true;
                unsaved_changes_ = true;
                pushSequencerEdits();
                // Set BPM, or an undo or redo across it, reaches the
                // transport here; BPM is outside the restart fingerprint.
                if (live_)
                    if (const auto* d = mainWindow_->currentDocument())
                        live_->setBpm(d->effectiveBpm());
                maybeApplyLiveEdit();
            });
            const auto state = windowStateFile().loadFileAsString();
            if (state.isNotEmpty())
                mainWindow_->restoreWindowStateFromString(state);
            autosave_enabled_ = true;
            // One sidecar per settings dir, so one instance may own it.
            // A second instance would offer the first one's live sidecar
            // as a crash, overwrite it, and delete it on exit.
            sidecar_lock_ = std::make_unique<juce::InterProcessLock>(
                "minihost_desktop_autosave_"
                + juce::String::toHexString(
                      settingsFile().getFullPathName().hashCode64()));
            owns_sidecar_ = sidecar_lock_->enter(0);
            // The same lock decides who writes known_plugins.xml; two
            // writers would each overwrite the other's scan at exit.
            owns_library_ = owns_sidecar_;
            autosave_timer_ = std::make_unique<CallbackTimer>(
                [this]() {
                    performAutosave();
                    if (library_dirty_) saveKnownPlugins();
                });
            autosave_timer_->startTimer(kAutosaveIntervalMs);

            // A surviving sidecar means the previous session did not shut
            // down cleanly (a clean exit deletes it) -- offer to recover.
            if (owns_sidecar_)
                maybeOfferCrashRecovery();
            else
                juce::AlertWindow::showMessageBoxAsync(
                    juce::AlertWindow::InfoIcon,
                    "Another minihost window is open",
                    "Crash recovery and saving the plugin library cover the "
                    "first window only. Save work in this window yourself; "
                    "plugin scans made here are not kept.");
            if (project_arg != juce::File())
                openProjectInCanvas(project_arg);
        }
    }

    void shutdown() override
    {
        // Reaching shutdown() is a clean exit: stop the heartbeat and drop
        // the recovery sidecar so the next launch does not offer to recover
        // work the user is deliberately closing. Guarded to the GUI shell so
        // a headless mode sharing the settings dir never clears a *different*
        // (crashed) GUI session's sidecar.
        ProjectRenderJob::cancelAll();
        if (autosave_timer_) autosave_timer_->stopTimer();
        if (selftest_timer_)  selftest_timer_->stopTimer();
        if (autosave_enabled_) clearAutosave();

        if (live_) saveSettingsToDisk();
        // Only the GUI app-shell loads and owns known_plugins_; persist it
        // only there. Headless modes (--scan-plugins writes its own local
        // list) and spawned scan-worker children have an empty member list
        // and must NOT write it back, or they clobber a freshly-scanned
        // library with an empty one.
        known_plugins_.removeChangeListener(&library_listener_);
        if (owns_library_) saveKnownPlugins();
        // Only if it is still on screen -- a dismissed one is already gone.
        // Component::~Component makes the ModalComponentManager drop its
        // auto-delete claim, so this never double-frees.
        if (auto* w = plugin_browser_window_.getComponent())
        {
            plugin_browser_window_ = nullptr;
            delete w;
        }
        if (auto* w = ab_window_.getComponent())
        {
            ab_window_ = nullptr;
            delete w;
        }
        // Editors first: a live editor shows a plugin the engine owns.
        editors_.clear();
        if (live_) live_->stop();
        live_.reset();
        if (mainWindow_)
        {
            windowStateFile().getParentDirectory().createDirectory();
            windowStateFile().replaceWithText(mainWindow_->getWindowStateAsString());
        }
        mainWindow_.reset();
    }

    // Intercept every quit request (window close button, File > Quit, Cmd+Q,
    // OS logout) to guard unsaved work. With no unsaved changes -- or outside
    // the GUI shell -- quit immediately. Otherwise show Save / Don't Save /
    // Cancel and only proceed once the user resolves it. The dialog is async
    // (JUCE modal loops are disabled), so quit() is deferred into the
    // callback; "Save" quits only after the write lands (which may route
    // through an async Save As chooser for an untitled project).
    void systemRequestedQuit() override
    {
        confirmDiscardUnsaved("quitting", [this]() { quit(); });
    }

    // Runs `proceed` once unsaved work is resolved: at once when there is
    // none, else after Save (only if the write lands) or Don't Save. Cancel,
    // or a cancelled Save As chooser, drops `proceed` and keeps the work.
    // Quit, New and Open all replace the working document, so all ask.
    void confirmDiscardUnsaved(const juce::String& action,
                               std::function<void()> proceed)
    {
        // Knob moves in an open editor only reach the document here.
        syncPluginStateIntoDocument();
        if (!autosave_enabled_ || !unsaved_changes_ || !mainWindow_)
        {
            proceed();
            return;
        }
        if (quit_dialog_open_) return;   // already asking; ignore repeats
        quit_dialog_open_ = true;

        auto* aw = new juce::AlertWindow(
            "Unsaved changes",
            "This project has unsaved changes. Save before " + action + "?",
            juce::AlertWindow::WarningIcon);
        aw->addButton("Save",       1, juce::KeyPress(juce::KeyPress::returnKey));
        aw->addButton("Don't Save", 2);
        aw->addButton("Cancel",     0, juce::KeyPress(juce::KeyPress::escapeKey));
        aw->enterModalState(true,
            juce::ModalCallbackFunction::create(
                [this, aw, proceed = std::move(proceed)](int result) {
                    delete aw;
                    quit_dialog_open_ = false;
                    if (result == 0) return;               // Cancel
                    if (result == 2) { proceed(); return; } // Don't Save
                    saveCurrentProject(proceed);
                }),
            /*deleteWhenDismissed=*/false);
    }

    // Settings live next to the app data dir. MINIHOST_DESKTOP_SETTINGS_DIR
    // overrides the base directory (used by tests for hermetic isolation --
    // macOS resolves userApplicationDataDirectory via the native API, which
    // ignores $HOME, so an env override is the only way to redirect it).
    juce::File settingsFile() const
    {
        if (const auto* env = std::getenv("MINIHOST_DESKTOP_SETTINGS_DIR");
            env != nullptr && env[0] != '\0')
            return juce::File(juce::String::fromUTF8(env))
                   .getChildFile("desktop_settings.xml");
        return juce::File::getSpecialLocation(
                   juce::File::userApplicationDataDirectory)
               .getChildFile("minihost")
               .getChildFile("desktop_settings.xml");
    }

    void loadSettingsFromDisk()
    {
        const auto path = settingsFile();
        if (!path.existsAsFile()) return;
        const auto xml = path.loadFileAsString();
        if (xml.isEmpty()) return;
        ensureLiveEngine().loadSettingsFromXml(xml);
    }

    void saveSettingsToDisk()
    {
        if (!live_) return;
        const auto xml = live_->saveSettingsAsXml();
        const auto path = settingsFile();
        path.getParentDirectory().createDirectory();
        path.replaceWithText(xml);
    }

    // The scanned plugin list persists in its own file next to the
    // device settings so a scan survives restarts.
    juce::File knownPluginsFile() const
    {
        return settingsFile().getSiblingFile("known_plugins.xml");
    }

    // The main window's bounds, kept across launches.
    juce::File windowStateFile() const
    {
        return settingsFile().getSiblingFile("window_state.txt");
    }

    // Crash-recovery sidecar. autosave.json holds the last-snapshotted
    // ProjectDocument (same schema v1 as a normal save; paths are relative
    // to the sidecar's directory only for files inside it, and the sidecar
    // is read from where it was written).
    // autosave.meta records the working document's on-disk path (empty for
    // an untitled project) so recovery can re-associate it for Save.
    juce::File autosaveFile() const
    {
        return settingsFile().getSiblingFile("autosave.json");
    }
    juce::File autosaveMetaFile() const
    {
        return settingsFile().getSiblingFile("autosave.meta");
    }

    // Write the sidecar snapshot + its origin-path metadata. Atomic (the
    // project writer renames a .tmp into place). Throws ProjectError on I/O
    // failure. Factored out of performAutosave so the headless self-test can
    // exercise the exact write path without a MainWindow.
    void writeAutosaveSnapshot(const project::ProjectDocument& doc,
                               const juce::File& orig_path)
    {
        project::saveProjectFile(autosaveFile(), doc);
        autosaveMetaFile().replaceWithText(orig_path.getFullPathName());
    }

    // Snapshot the working document iff it changed since the last write.
    // Runs on the message thread from the heartbeat timer. Best-effort:
    // on failure the dirty flag stays set so the next tick retries.
    void performAutosave()
    {
        if (!mainWindow_ || !owns_sidecar_) return;
        auto* doc = mainWindow_->currentDocument();
        if (doc == nullptr) return;
        if (!doc_dirty_) return;
        try {
            writeAutosaveSnapshot(*doc, mainWindow_->currentProjectPath());
            doc_dirty_ = false;
        } catch (const std::exception& e) {
            std::fprintf(stderr, "autosave failed: %s\n", e.what());
        }
    }

    // Remove the recovery sidecar (clean exit / explicit save / discard).
    void clearAutosave()
    {
        if (owns_sidecar_)
        {
            autosaveFile().deleteFile();
            autosaveMetaFile().deleteFile();
        }
        doc_dirty_ = false;
    }

    // Moves an unreadable sidecar to a dated sibling and drops the meta file.
    // Returns the kept file, or File() if the move failed; the sidecar then
    // stays where it is.
    juce::File preserveUnreadableAutosave()
    {
        if (!owns_sidecar_) return {};
        const auto kept = autosaveFile()
            .getSiblingFile("autosave-unreadable-"
                            + juce::Time::getCurrentTime()
                                  .formatted("%Y%m%d-%H%M%S")
                            + ".json")
            .getNonexistentSibling();
        if (!autosaveFile().moveFileTo(kept)) return {};
        clearAutosave();
        return kept;
    }

    // On launch, a surviving sidecar means the last session ended without
    // reaching shutdown() (a plugin crash, a kill, a power loss). Offer to
    // reopen it. Recover loads the snapshot and re-associates its original
    // path so Save writes back to the right file; the working copy is newer
    // than disk, so it starts dirty. Discard drops the sidecar.
    void maybeOfferCrashRecovery()
    {
        if (!mainWindow_) return;
        if (!autosaveFile().existsAsFile()) return;

        juce::String orig_path;
        if (autosaveMetaFile().existsAsFile())
            orig_path = autosaveMetaFile().loadFileAsString().trim();

        const juce::String where = orig_path.isEmpty()
            ? juce::String("an untitled project")
            : juce::File(orig_path).getFileName();

        juce::AlertWindow::showOkCancelBox(
            juce::AlertWindow::WarningIcon,
            "Recover unsaved work?",
            "minihost did not shut down cleanly last time (a plugin may have "
            "crashed the app). An autosaved copy of " + where + " was found.\n\n"
            "Recover it, or discard and start fresh?",
            "Recover", "Discard",
            mainWindow_.get(),
            juce::ModalCallbackFunction::create(
                [this, orig_path](int result) {
                    if (result == 1)   // Recover
                    {
                        try {
                            auto doc = project::parseProjectFile(autosaveFile());
                            mainWindow_->showProject(
                                std::move(doc),
                                orig_path.isEmpty() ? juce::File()
                                                    : juce::File(orig_path));
                            // Recovered content is newer than any on-disk
                            // file: keep it dirty so it re-autosaves and the
                            // user is prompted to Save (now and on quit).
                            doc_dirty_       = true;
                            unsaved_changes_ = true;
                        } catch (const std::exception& e) {
                            // The sidecar may be the only copy of the work
                            // (e.g. written by a newer build): keep it.
                            const auto kept = preserveUnreadableAutosave();
                            juce::AlertWindow::showMessageBoxAsync(
                                juce::AlertWindow::WarningIcon,
                                "Recovery failed",
                                juce::String("Could not read the autosave "
                                             "file: ") + e.what() + "\n\n"
                                + (kept == juce::File()
                                   ? juce::String("It was left in place and "
                                                  "will be offered again.")
                                   : "It was kept as "
                                     + kept.getFullPathName()
                                     + (orig_path.isEmpty() ? juce::String()
                                        : " (from " + orig_path + ")")
                                     + "."));
                        }
                    }
                    else               // Discard
                    {
                        clearAutosave();
                    }
                }));
    }

    void loadKnownPlugins()
    {
        const auto path = knownPluginsFile();
        if (!path.existsAsFile()) return;
        if (auto xml = juce::XmlDocument::parse(path))
            known_plugins_.recreateFromXml(*xml);
    }

    // XmlElement::writeTo(File) writes a temp file and renames it over the
    // target. On failure library_dirty_ stays set so the next tick retries.
    void saveKnownPlugins()
    {
        if (!owns_library_) return;
        if (auto xml = std::unique_ptr<juce::XmlElement>(
                known_plugins_.createXml()))
        {
            const auto path = knownPluginsFile();
            path.getParentDirectory().createDirectory();
            if (xml->writeTo(path))
                library_dirty_ = false;
            else
                std::fprintf(stderr, "failed to save %s\n",
                             path.getFullPathName().toRawUTF8());
        }
    }

    // The scan/manage UI. juce::PluginListComponent handles scan-path
    // configuration, scanning, and rescans, persisting into known_plugins_.
    // Each probe runs out-of-process via the OutOfProcessPluginScanner
    // installed in initialise(); a dead-man's-pedal file additionally lets a
    // scan that crashed on a bad plugin skip it on the next attempt.
    // Audio > A/B Compare: renders the open document into two slots.
    void showAbCompare()
    {
        if (auto* existing = ab_window_.getComponent()) { existing->toFront(true); return; }
        AbComparePanel::Hooks hooks;
        hooks.outputs = [this]() {
            std::vector<std::pair<juce::String, juce::File>> out;
            if (mainWindow_ != nullptr)
                if (const auto* doc = mainWindow_->currentDocument())
                    for (const auto& o : doc->outputs) out.emplace_back(o.id, o.sink);
            return out;
        };
        hooks.render = [this](std::function<void(bool)> done) {
            if (mainWindow_ == nullptr || mainWindow_->currentDocument() == nullptr) return;
            ProjectRenderJob::launch(*mainWindow_->currentDocument(), "for A/B", {}, std::move(done));
        };
        hooks.play = [this](juce::AudioBuffer<float> a, juce::AudioBuffer<float> b, double sr) {
            ensureLiveEngine().startAbPreview(std::move(a), std::move(b), sr);
        };
        hooks.select = [this](bool b) { if (live_) live_->setAbSelection(b); };
        hooks.stop   = [this]() { if (live_) live_->stopPreview(); };

        juce::DialogWindow::LaunchOptions opts;
        opts.content.setOwned(new AbComparePanel(std::move(hooks)));
        opts.dialogTitle            = "A/B Compare";
        opts.dialogBackgroundColour = juce::Colour(0xff222428);
        opts.escapeKeyTriggersCloseButton = true;
        opts.useNativeTitleBar      = true;
        opts.resizable              = true;
        ab_window_ = opts.launchAsync();
    }

    void showPluginBrowser()
    {
        if (auto* existing = plugin_browser_window_.getComponent())
        {
            existing->toFront(true);
            return;
        }
        const auto dead_mans_pedal =
            settingsFile().getSiblingFile("plugin_scan.deadman");
        auto* list_comp = new juce::PluginListComponent(
            plugin_format_manager_, known_plugins_, dead_mans_pedal,
            /*propertiesToUse=*/nullptr,
            /*allowAsync=*/true);
        list_comp->setSize(700, 480);

        juce::DialogWindow::LaunchOptions opts;
        opts.content.setOwned(list_comp);
        opts.dialogTitle              = "Plugin Browser";
        opts.dialogBackgroundColour   = juce::Colours::darkgrey;
        opts.escapeKeyTriggersCloseButton = true;
        opts.useNativeTitleBar        = true;
        opts.resizable                = true;

        plugin_browser_window_ = opts.launchAsync();
    }

    // Shared plugin picker used by every "add / open a plugin" action.
    // Presents the scanned library list first, then a file-browse fallback
    // and a shortcut into the scanner. `on_chosen` receives the full
    // juce::PluginDescription of the pick -- consumers decide path vs
    // descriptor loading from it (AudioUnits have no file path and load via
    // their descriptor; VST3/LV2 keep loading by path). The browse fallback
    // synthesizes a description whose fileOrIdentifier is the chosen path.
    //
    // Menu IDs: the library items are based at KnownPluginList's
    // menuIdBase (0x324503f4), so the small custom IDs below never collide,
    // and they are checked before getIndexChosenByMenu (which returns -1
    // for them anyway).
    void showPluginPicker(std::function<void(const juce::PluginDescription&)> on_chosen)
    {
        enum { kPickBrowse = 1, kPickScan = 2 };

        const auto types = known_plugins_.getTypes();

        juce::PopupMenu m;
        if (types.isEmpty())
        {
            m.addItem(-1, "(no plugins scanned)", /*isActive=*/false);
        }
        else
        {
            // Static helper (the instance version is deprecated): snapshot
            // the types once and reuse the same array for the index lookup.
            juce::KnownPluginList::addToMenu(
                m, types, juce::KnownPluginList::sortAlphabetically);
        }
        m.addSeparator();
        m.addItem(kPickBrowse, "Browse to file...");
        m.addItem(kPickScan,   "Scan for plugins...");

        m.showMenuAsync(juce::PopupMenu::Options{},
            [this, types, on_chosen = std::move(on_chosen)](int chosen) {
                if (chosen == 0) return;   // dismissed
                if (chosen == kPickBrowse)
                {
                    showPluginBrowseChooser(on_chosen);
                    return;
                }
                if (chosen == kPickScan)
                {
                    showPluginBrowser();
                    return;
                }
                const int idx =
                    juce::KnownPluginList::getIndexChosenByMenu(types, chosen);
                if (idx < 0 || idx >= types.size()) return;
                on_chosen(types[idx]);
            });
    }

    // The "Browse to file..." fallback: a raw file chooser feeding the same
    // completion as a library pick. Synthesizes a description carrying the
    // chosen path so consumers take the path route. Owns plugin_chooser_ so
    // it outlives the async callback.
    void showPluginBrowseChooser(
        std::function<void(const juce::PluginDescription&)> on_chosen)
    {
        plugin_chooser_ = std::make_unique<juce::FileChooser>(
            "Choose a plugin",
            juce::File("/Library/Audio/Plug-Ins"),
            "*.vst3;*.component;*.lv2;*.clap");
        const int flags = juce::FileBrowserComponent::openMode
                        | juce::FileBrowserComponent::canSelectFiles
                        | juce::FileBrowserComponent::canSelectDirectories;
        plugin_chooser_->launchAsync(flags,
            [on_chosen = std::move(on_chosen)](const juce::FileChooser& fc) {
                const auto file = fc.getResult();
                if (file == juce::File()) return;
                juce::PluginDescription pd;
                pd.fileOrIdentifier = file.getFullPathName();
                on_chosen(pd);
            });
    }

    // Back-compat entry point for Plugins > Add Plugin from Library...:
    // routes through the shared picker, adding the pick to the canvas.
    void showAddLibraryPluginMenu()
    {
        if (mainWindow_ == nullptr) return;
        auto* canvas = mainWindow_->canvas();
        if (canvas == nullptr) return;
        showPluginPicker([canvas](const juce::PluginDescription& pd) {
            canvas->addPluginFromDescription(pd);
        });
    }

private:
    // Open a standalone editor for a library/browse pick. Real files
    // (VST3/LV2) open by path; AudioUnits (no file path) open via their
    // serialized descriptor.
    void openPluginEditorFromDescription(const juce::PluginDescription& pd)
    {
        EditorOptions opts{};
        opts.output_path = juce::String(kDefaultOut);
        opts.mode        = EditorMode::Interactive;
        if (loadsByPath(pd))
            opts.plugin_path = pd.fileOrIdentifier;
        else if (auto xml = pd.createXml())
            opts.descriptor_xml = xml->toString();
        else
            opts.plugin_path = pd.fileOrIdentifier;
        openPluginEditor(opts);
    }

    void openPluginEditor(EditorOptions opts)
    {
        auto loaded = loadPlugin(opts.plugin_path, opts.descriptor_xml);
        if (loaded.plugin == nullptr)
        {
            std::fprintf(stderr, "%s\n", loaded.error.toRawUTF8());
            juce::AlertWindow::showMessageBoxAsync(
                juce::AlertWindow::WarningIcon,
                "Failed to load plugin",
                loaded.error);
            // For non-interactive modes, also exit nonzero.
            if (opts.mode != EditorMode::Interactive)
            {
                setApplicationReturnValue(1);
                quit();
            }
            return;
        }

        auto* w = new EditorWindow(
            std::move(opts), loaded.plugin, loaded.proc,
            [this](EditorWindow* victim) {
                // Find and erase; ScopedPointer-like cleanup.
                for (int i = 0; i < editors_.size(); ++i)
                {
                    if (editors_[i] == victim)
                    {
                        editors_.remove(i);  // deletes the window
                        break;
                    }
                }
                // In single-plugin-shortcut mode (no MainWindow), the
                // last editor closing means the user is done.
                if (!mainWindow_ && editors_.isEmpty())
                {
                    if (auto* app = juce::JUCEApplication::getInstance())
                        app->systemRequestedQuit();
                }
            });
        editors_.add(w);
    }

    // Headless render: blocks the message thread (it's fine here -- no
    // window is open) and exits when done.
    void runHeadlessProjectRender(juce::File project_file,
                                  project::RenderOptions options,
                                  bool midi_log)
    {
        std::atomic<bool> cancel{ false };
        int last_pct = -1;
        juce::String err;
        try {
            auto loaded = project::loadProject(project_file);
            juce::String log;
            if (midi_log)
                options.after_block = [&](int frame, int) {
                    appendMidiOutputs(*loaded, frame, log);
                };
            std::fprintf(stderr,
                "loaded: %d input(s), %d output(s), %d plugin(s), "
                "duration=%d frames\n",
                (int) loaded->doc.inputs.size(),
                (int) loaded->doc.outputs.size(),
                (int) loaded->doc.plugins.size(),
                loaded->duration_frames);
            const bool ok = project::renderProject(*loaded, cancel,
                [&last_pct](int done, int tot) {
                    int pct = (int) (100.0 * done
                                     / std::max(1, tot));
                    if (pct >= last_pct + 10) {
                        std::fprintf(stderr, "  %d%%\n", pct);
                        last_pct = pct;
                    }
                },
                err, options);
            if (!ok)
            {
                std::fprintf(stderr,
                    "render failed: %s\n", err.toRawUTF8());
                setApplicationReturnValue(1);
                quit();
                return;
            }
            for (const auto& on : loaded->doc.outputs)
                std::fprintf(stderr, "wrote %s\n",
                             on.sink.getFullPathName().toRawUTF8());
            if (midi_log)
                artifactFile(loaded->doc, project_file, ".render-midi.txt")
                    .replaceWithText(log);
            setApplicationReturnValue(0);
            quit();
        } catch (const std::exception& e) {
            std::fprintf(stderr, "load failed: %s\n", e.what());
            setApplicationReturnValue(1);
            quit();
        }
    }

    void runProjectRender(juce::File project_file)
    {
        try {
            showRenderOptions(project::parseProjectFile(project_file),
                              project_file.getFileName());
        } catch (const std::exception& e) {
            juce::AlertWindow::showMessageBoxAsync(
                juce::AlertWindow::WarningIcon,
                "Render failed", e.what());
        }
    }

    // Shows the options dialog, then renders a snapshot of `doc`. The
    // dialog is async (JUCE modal loops are disabled); it kicks off
    // ProjectRenderJob::launch on OK.
    void showRenderOptions(project::ProjectDocument doc,
                           const juce::String& title)
    {
        auto* aw = new juce::AlertWindow(
            "Render options",
            "Configure render output:",
            juce::AlertWindow::QuestionIcon);
        aw->addComboBox("bit_depth", { "16", "24", "32" }, "Bit depth");
        aw->getComboBoxComponent("bit_depth")->setSelectedItemIndex(1);
        aw->addTextEditor("normalize", "0",
                          "Normalize to dBFS (0 = off, e.g. -1.0)");
        aw->addTextEditor("tail", "0",
                          "Tail seconds past the input end (reverb, delay)");
        aw->addButton("Render", 1, juce::KeyPress(juce::KeyPress::returnKey));
        aw->addButton("Cancel", 0, juce::KeyPress(juce::KeyPress::escapeKey));

        aw->enterModalState(true,
            juce::ModalCallbackFunction::create(
                [aw, doc = std::move(doc), title](int result) {
                    if (result == 1)
                    {
                        project::RenderOptions opts;
                        const int idx
                            = aw->getComboBoxComponent("bit_depth")
                                  ->getSelectedItemIndex();
                        opts.bit_depth_override
                            = (idx == 0) ? 16 : (idx == 1) ? 24 : 32;
                        opts.normalize_dbfs
                            = aw->getTextEditorContents("normalize")
                                  .getDoubleValue();
                        opts.tail_seconds
                            = aw->getTextEditorContents("tail")
                                  .getDoubleValue();
                        ProjectRenderJob::launch(doc, title, opts);
                    }
                    delete aw;
                }),
            /*deleteWhenDismissed=*/false);
    }

    // Test artifacts go beside the project's first output sink (build/out
    // for the examples), else beside the project.
    static juce::File artifactFile(const project::ProjectDocument& doc,
                                   const juce::File& project_file,
                                   const juce::String& suffix)
    {
        const auto dir = doc.outputs.empty()
                       ? project_file.getParentDirectory()
                       : doc.outputs.front().sink.getParentDirectory();
        dir.createDirectory();
        return dir.getChildFile(project_file.getFileNameWithoutExtension() + suffix);
    }

    // Appends the events now held by each midi_output node as lines of
    // "frame status data1 data2", or "frame sysex <hex>", frames offset by
    // `base`.
    static void appendMidiOutputs(project::LoadedProject& lp, long long base,
                                  juce::String& log)
    {
        MH_MidiEvent evs[MH_GRAPH_MIDI_OUTPUT_CAPACITY];
        for (auto nid : lp.midi_output_node_ids)
        {
            int count = 0;
            mh_graph_get_midi_output_events(lp.graph->handle(), nid, evs,
                                            MH_GRAPH_MIDI_OUTPUT_CAPACITY, &count);
            for (int i = 0; i < std::min(count, MH_GRAPH_MIDI_OUTPUT_CAPACITY); ++i)
            {
                const unsigned char* data;
                int len;
                if (mh_sysex_pool_get(lp.sysex_pool, mh_sysex_event_index(&evs[i]),
                                      &data, &len))
                {
                    log << (base + evs[i].sample_offset) << " sysex "
                        << juce::String::toHexString(data, len, 0) << "\n";
                    continue;
                }
                log << (base + evs[i].sample_offset) << " " << (int) evs[i].status
                    << " " << (int) evs[i].data1 << " " << (int) evs[i].data2 << "\n";
            }
        }
    }

    struct LiveSelfTestOptions {
        bool       loop            = false;
        bool       reseed          = false;
        // Play again right after Stop, with no callback between them.
        bool       restart         = false;
        int        callback_frames = 0;   // 0: 300, or the block size with MIDI outputs
        juce::File device_input;          // fed to device_input nodes; sets the length
        juce::File midi_in;               // hex messages for the MIDI input callback
    };

    // Two takes of the project length each, in uneven callback sizes, so
    // the test sees recording, file-input playback and the rewind on Stop.
    int runLiveSelfTest(const juce::File& project_file, const LiveSelfTestOptions& o)
    {
        auto fail = [](const char* m) {
            std::fprintf(stderr, "live-selftest: %s\n", m);
            return 1;
        };
        try {
            const auto doc = project::parseProjectFile(project_file);

            // Device input, de-interleaved; the callback gets per-channel
            // pointers offset by the frames already played.
            std::vector<std::vector<float>> dev_in;
            std::vector<const float*>       dev_in_ptrs;
            int dev_in_frames = 0;
            if (o.device_input != juce::File())
            {
                char rerr[256] = {0};
                MH_AudioData* data = mh_audio_read(
                    o.device_input.getFullPathName().toRawUTF8(), rerr, sizeof(rerr));
                if (data == nullptr) return fail(rerr);
                dev_in_frames = (int) data->frames;
                dev_in.resize(data->channels);
                for (unsigned c = 0; c < data->channels; ++c)
                {
                    dev_in[c].resize(data->frames);
                    for (unsigned i = 0; i < data->frames; ++i)
                        dev_in[c][i] = data->data[i * data->channels + c];
                }
                mh_audio_data_free(data);
                dev_in_ptrs.resize(dev_in.size());
            }

            LiveEngine engine;
            engine.setLooping(o.loop);
            juce::String err;
            if (!engine.start(doc, err, /*attach_device=*/false))
                return fail(err.toRawUTF8());
            {
                auto probed = doc;
                if (project::fillMissingProbes(probed, *engine.loadedProject()))
                    project::saveProjectFile(
                        artifactFile(doc, project_file, ".probed.json"), probed);
            }
            const int takes  = o.loop ? 1 : 2;
            const int length = dev_in_frames > 0 ? dev_in_frames : engine.projectFrames();
            const int frames = o.loop ? length * 5 / 2 : length;
            auto* lp = engine.loadedProject();
            // MIDI outputs are drained per callback, so a callback must be
            // a single render chunk.
            const int callback = o.callback_frames > 0 ? o.callback_frames
                               : lp->midi_output_node_ids.empty()
                               ? 300 : std::min(300, lp->doc.block_size);
            juce::String midi_log;
            long long elapsed = 0;
            auto drainMidi = [&](int n) {
                appendMidiOutputs(*lp, elapsed, midi_log);
                elapsed += n;
            };
            std::vector<float> l((size_t) callback), r((size_t) callback), device;
            float* outs[2] = { l.data(), r.data() };
            const juce::AudioIODeviceCallbackContext ctx{};
            for (int take = 0; take < takes; ++take)
            {
                if (!engine.play(err))
                    return fail(err.toRawUTF8());
                if (take == 0 && o.midi_in != juce::File())
                {
                    juce::StringArray lines;
                    o.midi_in.readLines(lines);
                    for (const auto& line : lines)
                    {
                        juce::MemoryBlock bytes;
                        bytes.loadFromHexString(line);
                        if (bytes.getSize() > 0)
                            LiveEngine::midiCallback(
                                static_cast<const unsigned char*>(bytes.getData()),
                                bytes.getSize(), &engine);
                    }
                }
                if (!engine.isRecording())
                    return fail("isRecording() false after play()");
                // One extra callback after the take carries the Stop note-offs.
                for (int done = 0; done < frames; done += callback)
                {
                    if (o.reseed && take == 0 && done < frames / 2
                        && done + callback >= frames / 2)
                    {
                        for (auto s : doc.sequencers)
                        {
                            s.params.seed += 1;
                            if (!engine.updateSequencer(s.id, s.params))
                                return fail("updateSequencer() failed");
                        }
                        for (auto s : doc.step_sequencers)
                        {
                            for (auto& lane : s.lanes) lane.seed += 1;
                            if (!engine.updateStepSequencer(s.id, s.lanes))
                                return fail("updateStepSequencer() failed");
                        }
                    }
                    const int n = std::min(callback, frames - done);
                    for (size_t c = 0; c < dev_in.size(); ++c)
                        dev_in_ptrs[c] = dev_in[c].data() + std::min(done, dev_in_frames - n);
                    engine.audioDeviceIOCallbackWithContext(
                        dev_in_ptrs.empty() ? nullptr : dev_in_ptrs.data(),
                        (int) dev_in_ptrs.size(), outs, 2, n, ctx);
                    drainMidi(n);
                    // Faster than real time: let the disk writer keep up so
                    // the recorder's 2 s FIFO never drops a block.
                    while (engine.recordingBacklog() > doc.sample_rate / 2)
                        juce::Thread::sleep(1);
                    for (int i = 0; i < n; ++i)
                    {
                        device.push_back(l[(size_t) i]);
                        device.push_back(r[(size_t) i]);
                    }
                }
                const long long want_pos = o.loop ? frames % engine.projectFrames()
                                                  : frames;
                if (engine.positionSamples() != want_pos)
                    return fail("positionSamples() does not match the playhead");
                if (engine.recordedFrames() != frames)
                    return fail("recordedFrames() does not match frames played");
                engine.stopTransport();
                if (engine.isRecording())
                    return fail("isRecording() true after stopTransport()");
                // Render one callback stopped, to flush note-offs. With
                // restart, the next take's Play comes first.
                if (o.restart && take + 1 < takes) continue;
                engine.audioDeviceIOCallbackWithContext(nullptr, 0, outs, 2,
                                                        callback, ctx);
                drainMidi(callback);
            }
            if (!lp->midi_output_node_ids.empty())
                artifactFile(doc, project_file, ".midi.txt").replaceWithText(midi_log);
            std::printf("protect_mutes=%u\n", (unsigned) engine.protectMuteCount());
            // What the GUI would drain from each monitor and scope.
            if (!lp->monitor_states.empty())
            {
                juce::String log;
                for (size_t k = 0; k < lp->monitor_states.size(); ++k)
                {
                    auto& st = *lp->monitor_states[k];
                    const auto& id = lp->doc.midi_monitors[k].id;
                    const auto r = st.fifo.read(st.fifo.getNumReady());
                    r.forEach([&](int i) {
                        const auto& e = st.events[(size_t) i];
                        log << id << " " << e.frame << " " << (int) e.status << " "
                            << (int) e.data1 << " " << (int) e.data2 << "\n";
                    });
                    log << id << " total " << st.total.load() << "\n";
                }
                artifactFile(doc, project_file, ".monitor.txt").replaceWithText(log);
            }
            if (!lp->scope_states.empty())
            {
                juce::String log;
                for (size_t k = 0; k < lp->scope_states.size(); ++k)
                {
                    auto& st = *lp->scope_states[k];
                    float lo = 0.0f, hi = 0.0f;
                    int bins = 0;
                    const auto r = st.fifo.read(st.fifo.getNumReady());
                    r.forEach([&](int i) {
                        for (int c = 0; c < st.channels; ++c)
                        {
                            lo = std::min(lo, st.bins[((size_t) i * (size_t) st.channels + (size_t) c) * 2]);
                            hi = std::max(hi, st.bins[((size_t) i * (size_t) st.channels + (size_t) c) * 2 + 1]);
                        }
                        ++bins;
                    });
                    log << lp->doc.scopes[k].id << " " << bins << " " << st.bin_frames
                        << " " << lo << " " << hi << "\n";
                }
                artifactFile(doc, project_file, ".scope.txt").replaceWithText(log);
            }
            engine.stop();
            const auto out = artifactFile(doc, project_file, ".device.wav");
            char werr[256] = {0};
            if (!mh_audio_write(out.getFullPathName().toRawUTF8(),
                                device.data(), 2,
                                (unsigned) (device.size() / 2),
                                (unsigned) doc.sample_rate, 32,
                                werr, sizeof(werr)))
            {
                std::fprintf(stderr, "live-selftest: %s\n", werr);
                return 1;
            }
            return 0;
        } catch (const std::exception& e) {
            std::fprintf(stderr, "live-selftest: %s\n", e.what());
            return 1;
        }
    }

    // Edits made on a running plugin reach the document through
    // captureLiveState, which Save, Stop Live and Restart Live call. The
    // first plugin's parameter 0 is written the way a live editor's knob
    // reaches the engine; the captured document is saved beside the project.
    // A failed render stops the engine mid-take. The first plugin's
    // parameter 0, written before the failure, must still be capturable
    // after it; the take holds only the frames before it.
    int runLiveFailureSelfTest(const juce::File& project_file)
    {
        auto fail = [](const char* m) {
            std::fprintf(stderr, "live-failure-selftest: %s\n", m);
            return 1;
        };
        try {
            const auto doc = project::parseProjectFile(project_file);
            if (doc.outputs.empty()) return fail("project has no output node");
            LiveEngine engine;
            juce::String err;
            if (!engine.start(doc, err, /*attach_device=*/false))
                return fail(err.toRawUTF8());
            auto* lp = engine.loadedProject();
            if (lp->plugins.empty()) return fail("project has no plugin");
            if (!engine.play(err)) return fail(err.toRawUTF8());

            const int n = doc.block_size;
            std::vector<float> l((size_t) n), r((size_t) n);
            float* outs[2] = { l.data(), r.data() };
            const juce::AudioIODeviceCallbackContext ctx{};
            // The write is applied, as a live editor's would be, by the next
            // callback; the plugin sees it in that block's process().
            if (!engine.enqueueParamWrite(0, 0, 0.25f))
                return fail("enqueueParamWrite() failed");
            for (int i = 0; i < 3; ++i)
                engine.audioDeviceIOCallbackWithContext(nullptr, 0, outs, 2, n, ctx);
            if (!engine.isRunning()) return fail("stopped before the failure");
            if (engine.consumeRenderFailure()) return fail("failure before injection");

            engine.injectRenderFailureForTest();
            std::fill(l.begin(), l.end(), 1.0f);
            std::fill(r.begin(), r.end(), 1.0f);
            engine.audioDeviceIOCallbackWithContext(nullptr, 0, outs, 2, n, ctx);
            for (int i = 0; i < n; ++i)
                if (l[(size_t) i] != 0.0f || r[(size_t) i] != 0.0f)
                    return fail("failed callback did not output silence");
            if (engine.isRunning())             return fail("still running after failure");
            if (!engine.consumeRenderFailure()) return fail("failure not reported");
            if (engine.consumeRenderFailure())  return fail("failure reported twice");
            if (engine.loadedProject() != lp)   return fail("project freed on failure");

            // The app's handler captures state before stopping.
            auto captured = doc;
            if (!engine.withAudioHeld([&] { return project::captureLiveState(*lp, captured); }))
                return fail("state not capturable after failure");

            // Later callbacks are silent and record nothing.
            engine.audioDeviceIOCallbackWithContext(nullptr, 0, outs, 2, n, ctx);
            if (engine.recordedFrames() != 3LL * n)
                return fail("take length is not the frames before the failure");
            engine.stopTransport();
            engine.stop();
            project::saveProjectFile(
                artifactFile(doc, project_file, ".captured.json"), captured);
            return 0;
        } catch (const std::exception& e) {
            std::fprintf(stderr, "live-failure-selftest: %s\n", e.what());
            return 1;
        }
    }

    // Plays 3 blocks at the project tempo, changes it, plays one more, and
    // checks each block's transport against position_samples * bpm. Then
    // restarts as a graph edit does and checks the transport survives.
    int runLiveTransportSelfTest(const juce::File& project_file)
    {
        auto fail = [](const char* m) {
            std::fprintf(stderr, "live-transport-selftest: %s\n", m);
            return 1;
        };
        try {
            const auto doc = project::parseProjectFile(project_file);
            LiveEngine engine;
            juce::String err;
            if (!engine.start(doc, err, /*attach_device=*/false))
                return fail(err.toRawUTF8());
            engine.setBpm(120.0);
            if (!engine.play(err)) return fail(err.toRawUTF8());
            const int n = doc.block_size;
            const double sr = (double) doc.sample_rate;
            std::vector<float> l((size_t) n), r((size_t) n);
            float* outs[2] = { l.data(), r.data() };
            const juce::AudioIODeviceCallbackContext ctx{};
            auto check = [&](long long pos, double bpm) {
                const auto& ti = engine.lastTransportForTest();
                return ti.is_playing == 1 && ti.position_samples == pos
                    && ti.bpm == bpm
                    && ti.position_beats == (double) pos * bpm / (60.0 * sr);
            };
            for (int i = 0; i < 3; ++i)
            {
                engine.audioDeviceIOCallbackWithContext(nullptr, 0, outs, 2, n, ctx);
                if (!check((long long) i * n, 120.0))
                    return fail("transport wrong before the tempo change");
            }
            engine.setBpm(97.0);
            engine.audioDeviceIOCallbackWithContext(nullptr, 0, outs, 2, n, ctx);
            if (!check(3LL * n, 97.0))
                return fail("beats drifted from position_samples * bpm after a tempo change");

            // A restart after a graph edit keeps the playhead and a
            // narrowed loop region; a plain start resets both.
            const long long pos = engine.positionSamples();
            engine.setLoop(n, 50LL * n, true);
            if (!engine.start(doc, err, false, /*keep_transport=*/true))
                return fail(err.toRawUTF8());
            if (engine.positionSamples() != pos) return fail("restart rewound the playhead");
            if (engine.loopStart() != n || engine.loopEnd() != 50LL * n || !engine.loopEnabled())
                return fail("restart reset a narrowed loop region");
            if (!engine.play(err)) return fail(err.toRawUTF8());
            engine.audioDeviceIOCallbackWithContext(nullptr, 0, outs, 2, n, ctx);
            if (engine.lastTransportForTest().position_samples != pos)
                return fail("playback after a restart did not resume at the playhead");
            if (!engine.start(doc, err, false))
                return fail(err.toRawUTF8());
            if (engine.positionSamples() != 0 || engine.loopStart() != 0
                || engine.loopEnd() != engine.projectFrames())
                return fail("a plain start kept the old transport");
            engine.stopTransport();
            engine.stop();
            std::fprintf(stderr, "live-transport-selftest OK\n");
            return 0;
        } catch (const std::exception& e) {
            std::fprintf(stderr, "live-transport-selftest: %s\n", e.what());
            return 1;
        }
    }

    // Two outputs (1 and 2 channels), a 100-frame FIFO and 40-frame blocks,
    // with no writer until block 4. Blocks 2 and 3 do not fit and must come
    // out as 80 frames of silence between blocks 1 and 4, in both files.
    // Block k holds the value k + 1 (output 0) and -(k + 1) (output 1).
    int runRecorderSelfTest(const juce::File& dir)
    {
        auto fail = [](const juce::String& m) {
            std::fprintf(stderr, "recorder-selftest: %s\n", m.toRawUTF8());
            return 1;
        };
        dir.createDirectory();
        const int chans[2] = { 1, 2 };
        const int block = 40;
        std::vector<std::unique_ptr<juce::AudioFormatWriter>> writers;
        for (int i = 0; i < 2; ++i)
        {
            const auto f = dir.getChildFile("take" + juce::String(i) + ".wav");
            f.deleteFile();
            std::unique_ptr<juce::OutputStream> stream
                = std::make_unique<juce::FileOutputStream>(f);
            auto w = juce::WavAudioFormat().createWriterFor(stream,
                juce::AudioFormatWriterOptions{}
                    .withSampleRate(48000.0).withNumChannels(chans[i])
                    .withBitsPerSample(32));
            if (w == nullptr) return fail("cannot create writer");
            writers.push_back(std::move(w));
        }
        TakeRecorder rec(std::move(writers), 100);

        std::vector<float> data[2][2];
        auto writeBlock = [&](int k) {
            const float* ch[2][2];
            for (int i = 0; i < 2; ++i)
                for (int c = 0; c < chans[i]; ++c)
                {
                    data[i][c].assign((size_t) block,
                                      (float) ((i == 0 ? 1 : -1) * (k + 1)));
                    ch[i][c] = data[i][c].data();
                }
            const float* const* outs[2] = { ch[0], ch[1] };
            rec.write(outs, block);
        };
        writeBlock(0);
        writeBlock(1);
        writeBlock(2);   // FIFO has 20 free: dropped
        writeBlock(3);   // 20 frames of owed silence fit, then dropped
        if (rec.droppedFrames() != 2 * block) return fail("drops not counted");
        rec.drain();
        writeBlock(4);   // the remaining 60 frames of silence, then data
        if (rec.droppedFrames() != 2 * block) return fail("block 4 dropped");
        if (rec.frames() != 5 * block)        return fail("frames() wrong");
        rec.finish();
        if (rec.backlog() != 0)               return fail("backlog after finish");

        const float expect_block[5] = { 1, 2, 0, 0, 5 };
        for (int i = 0; i < 2; ++i)
        {
            const auto f = dir.getChildFile("take" + juce::String(i) + ".wav");
            char err[256] = { 0 };
            MH_AudioData* ad = mh_audio_read(f.getFullPathName().toRawUTF8(),
                                             err, sizeof(err));
            if (ad == nullptr) return fail(err);
            const bool len_ok = ad->frames == (unsigned) (5 * block)
                             && (int) ad->channels == chans[i];
            bool data_ok = true;
            for (unsigned t = 0; len_ok && t < ad->frames; ++t)
                for (unsigned c = 0; c < ad->channels; ++c)
                {
                    const float want = (i == 0 ? 1.0f : -1.0f)
                                     * expect_block[t / (unsigned) block];
                    if (ad->data[t * ad->channels + c] != want) data_ok = false;
                }
            mh_audio_data_free(ad);
            if (!len_ok)  return fail("take " + juce::String(i) + " has the wrong length");
            if (!data_ok) return fail("take " + juce::String(i) + " content or order is wrong");
        }
        std::fprintf(stderr, "recorder-selftest OK\n");
        return 0;
    }

    int runLiveStateSelfTest(const juce::File& project_file)
    {
        auto fail = [](const char* m) {
            std::fprintf(stderr, "live-state-selftest: %s\n", m);
            return 1;
        };
        try {
            auto doc = project::parseProjectFile(project_file);
            if (doc.plugins.empty()) return fail("project has no plugin node");
            LiveEngine engine;
            juce::String err;
            if (!engine.start(doc, err, /*attach_device=*/false))
                return fail(err.toRawUTF8());
            auto* lp = engine.loadedProject();

            if (engine.pluginForNode(doc.plugins[0].id) != lp->plugins[0])
                return fail("pluginForNode() does not return the live instance");
            if (engine.pluginForNode("no-such-node") != nullptr)
                return fail("pluginForNode() found an unknown id");

            // Baseline: the document already holds the loaded state.
            auto captured = doc;
            project::captureLiveState(*lp, captured);
            if (project::captureLiveState(*lp, captured))
                return fail("captureLiveState() changed an up-to-date document");

            if (!engine.enqueueParamWrite(0, 0, 0.25f))
                return fail("enqueueParamWrite() failed");
            const int block = lp->doc.block_size;
            std::vector<float> l((size_t) block), r((size_t) block);
            float* outs[2] = { l.data(), r.data() };
            const juce::AudioIODeviceCallbackContext ctx{};
            // The audio callback applies the write, as for a running device.
            engine.audioDeviceIOCallbackWithContext(nullptr, 0, outs, 2, block, ctx);

            // A callback during a state call stays out of the plugins.
            if (!engine.play(err)) return fail(err.toRawUTF8());
            const auto pos = engine.positionSamples();
            std::fill(l.begin(), l.end(), 1.0f);
            engine.withAudioHeld([&] {
                engine.audioDeviceIOCallbackWithContext(nullptr, 0, outs, 2, block, ctx);
            });
            if (engine.positionSamples() != pos || engine.recordedFrames() != 0)
                return fail("callback ran while audio was held");
            for (float v : l)
                if (v != 0.0f) return fail("held callback did not output silence");
            engine.stopTransport();

            if (!project::captureLiveState(*lp, captured))
                return fail("captureLiveState() missed the parameter change");

            // Layout, BPM and plugin state do not change the live topology; an
            // edge does.
            const auto fp = project::liveTopologyFingerprint(doc);
            if (project::liveTopologyFingerprint(captured) != fp)
                return fail("fingerprint changed with plugin state");
            auto moved = doc;
            moved.layout[doc.plugins[0].id.toStdString()]
                = project::NodePosition{ 7.0f, 9.0f };
            if (project::liveTopologyFingerprint(moved) != fp)
                return fail("fingerprint changed with layout");
            auto retimed = doc;
            retimed.bpm = doc.effectiveBpm() + 1.0;
            if (project::liveTopologyFingerprint(retimed) != fp)
                return fail("fingerprint changed with bpm");
            if (doc.edges.empty()) return fail("project has no edge to remove");
            auto rewired = doc;
            rewired.edges.pop_back();
            if (project::liveTopologyFingerprint(rewired) == fp)
                return fail("fingerprint ignored an edge change");

            // A write queued before a restart must not reach the new project.
            if (!engine.enqueueParamWrite(0, 0, 0.9f))
                return fail("enqueueParamWrite() failed");
            if (!engine.start(doc, err, /*attach_device=*/false))
                return fail(err.toRawUTF8());
            if (engine.drainParamWritesForTest() != 0)
                return fail("a parameter write survived a restart");

            engine.stop();
            project::saveProjectFile(
                artifactFile(doc, project_file, ".captured.json"), captured);
            return 0;
        } catch (const std::exception& e) {
            std::fprintf(stderr, "live-state-selftest: %s\n", e.what());
            return 1;
        }
    }

    void runSaveRoundtrip(juce::File project_file)
    {
        try {
            auto doc = project::parseProjectFile(project_file);
            const auto out = project_file.getSiblingFile(
                project_file.getFileNameWithoutExtension() + ".resaved.json");
            project::saveProjectFile(out, doc);
            std::fprintf(stderr, "wrote %s\n",
                         out.getFullPathName().toRawUTF8());
            setApplicationReturnValue(0);
            quit();
        } catch (const std::exception& e) {
            std::fprintf(stderr, "save roundtrip failed: %s\n", e.what());
            setApplicationReturnValue(1);
            quit();
        }
    }

    // {"op":"snapshot","path":p,"width":w,"height":h}: paints the canvas
    // offscreen at w x h (default 1280 x 800) and writes a PNG; p is
    // relative to the script.
    static bool snapshotCanvas(CanvasComponent& canvas, const juce::var& op,
                               const juce::File& dir, juce::String& error)
    {
        const int w = op.hasProperty("width")  ? (int) op["width"]  : 1280;
        const int h = op.hasProperty("height") ? (int) op["height"] : 800;
        if (w < 1 || h < 1 || w > 8192 || h > 8192)
        { error = "snapshot size out of range"; return false; }
        // "panel": true draws the properties panel to the right, as the
        // app lays it out.
        juce::Component holder;
        holder.setSize(w, h);
        holder.addAndMakeVisible(canvas);
        std::unique_ptr<PropertiesPanel> panel;
        if ((bool) op["panel"])
        {
            panel = std::make_unique<PropertiesPanel>(canvas);
            holder.addAndMakeVisible(*panel);
            panel->setBounds(w - PropertiesPanel::kWidth, 0, PropertiesPanel::kWidth, h);
            panel->rebuildNow();
            canvas.setBounds(0, 0, w - PropertiesPanel::kWidth, h);
        }
        else canvas.setBounds(0, 0, w, h);
        const auto img = holder.createComponentSnapshot(holder.getLocalBounds());
        holder.removeChildComponent(&canvas);
        const auto file = dir.getChildFile(op["path"].toString());
        file.deleteFile();
        juce::FileOutputStream out(file);
        if (!out.openedOk() || !juce::PNGImageFormat().writeImageToStream(img, out))
        { error = "cannot write " + file.getFullPathName(); return false; }
        return true;
    }

    // Checks compareAudio and AbSource (ab_compare.h). Exit 0 or 1.
    // Note-ons with velocity > 0 reach popNoteEntry in order; other
    // messages do not; a full ring drops new notes. Exit 0 or 1.
    static int runNoteEntrySelfTest()
    {
        int failures = 0;
        auto check = [&](bool ok, const char* what) {
            if (!ok) { std::fprintf(stderr, "note entry selftest: %s\n", what); ++failures; }
        };
        LiveEngine engine;
        auto send = [&](std::initializer_list<unsigned char> bytes) {
            const std::vector<unsigned char> b(bytes);
            LiveEngine::midiCallback(b.data(), b.size(), &engine);
        };
        int note = 0, vel = 0;
        check(!engine.popNoteEntry(note, vel), "empty at start");
        send({ 0x90, 60, 100 });   // note-on, channel 1
        send({ 0x80, 60, 0 });     // note-off
        send({ 0x9F, 62, 0 });     // note-on at velocity 0 is a note-off
        send({ 0xB0, 1, 64 });     // CC
        send({ 0x9F, 64, 30 });    // note-on, channel 16
        send({ 0xF8 });            // clock
        check(engine.popNoteEntry(note, vel) && note == 60 && vel == 100, "first note");
        check(engine.popNoteEntry(note, vel) && note == 64 && vel == 30, "second note");
        check(!engine.popNoteEntry(note, vel), "only note-ons pass");
        for (int i = 0; i < 100; ++i) send({ 0x90, (unsigned char) i, 1 });
        int count = 0, last = -1;
        bool ordered = true;
        while (engine.popNoteEntry(note, vel)) { ordered &= note == last + 1; last = note; ++count; }
        check(count == 63 && ordered, "a full ring keeps the first 63, in order");
        std::printf("note entry selftest: %s\n", failures == 0 ? "ok" : "FAILED");
        return failures == 0 ? 0 : 1;
    }

    static int runAbSelfTest()
    {
        int failures = 0;
        auto check = [&](bool ok, const char* what) {
            if (!ok) { std::fprintf(stderr, "ab selftest: %s\n", what); ++failures; }
        };
        juce::AudioBuffer<float> a(2, 1000), b(2, 1000);
        for (int c = 0; c < 2; ++c)
            for (int i = 0; i < 1000; ++i)
            {
                a.setSample(c, i, (float) i / 1000.0f);
                b.setSample(c, i, -(float) i / 1000.0f);
            }
        auto same = a;
        check(compareAudio(a, same).nulls(), "identical renders do not null");
        same.setSample(1, 500, same.getSample(1, 500) + 0.5f);
        const auto d = compareAudio(a, same);
        check(std::abs(d.peak_db - 20.0 * std::log10(0.5)) < 1e-6, "peak of a 0.5 step");
        check(std::abs(d.rms_db - 10.0 * std::log10(0.25 / 2000.0)) < 1e-6, "rms of a 0.5 step");
        check(!d.length_differs, "equal lengths reported as different");
        juce::AudioBuffer<float> short_b(2, 600);
        short_b.clear();
        check(compareAudio(a, short_b).length_differs && compareAudio(a, short_b).frames == 600,
              "length difference");

        // A switch mid-play continues from the same position in the other render.
        AbSource src(a, b, /*loop=*/false);
        juce::AudioBuffer<float> out(2, 100);
        juce::AudioSourceChannelInfo info(&out, 0, 100);
        src.getNextAudioBlock(info);
        check(out.getSample(0, 99) == a.getSample(0, 99), "A plays first");
        src.select(true);
        src.getNextAudioBlock(info);
        check(out.getSample(0, 0) == b.getSample(0, 100)
                  && out.getSample(1, 99) == b.getSample(1, 199),
              "B continues at the same position");

        // The shorter render is silent past its end; looping wraps.
        AbSource tail(a, short_b, /*loop=*/true);
        tail.select(true);
        tail.setNextReadPosition(550);
        tail.getNextAudioBlock(info);
        check(out.getSample(0, 60) == 0.0f, "silence past the shorter render");
        tail.select(false);
        tail.setNextReadPosition(950);
        tail.getNextAudioBlock(info);
        check(out.getSample(0, 49) == a.getSample(0, 999) && out.getSample(0, 50) == a.getSample(0, 0),
              "loop wraps to the start");
        std::printf("ab selftest: %d failures\n", failures);
        return failures == 0 ? 0 : 1;
    }

    int runCanvasScript(const juce::File& script_file)
    {
        const auto script = juce::JSON::parse(script_file);
        const auto dir = script_file.getParentDirectory();
        try {
            const auto project_file = dir.getChildFile(script["project"].toString());
            auto doc = project::parseProjectFile(project_file);
            CanvasComponent canvas;
            canvas.setDocument(&doc);
            // As for a saved project; "untitled": true leaves it unset.
            if (!(bool) script["untitled"])
                canvas.setProjectDirectory(project_file.getParentDirectory());

            bool all_ok = true;
            juce::Array<juce::var> results;
            if (const auto* ops = script["ops"].getArray())
                for (const auto& op : *ops)
                {
                    juce::StringArray warnings;
                    juce::String error;
                    auto* r = new juce::DynamicObject();
                    juce::var keep(r);
                    const auto name = op["op"].toString();
                    bool ok = false;
                    if (name == "snapshot") ok = snapshotCanvas(canvas, op, dir, error);
                    else if (name == "panel")
                    {
                        // Edits the selected node through the side panel.
                        PropertiesPanel panel(canvas);
                        panel.rebuildNow();
                        juce::Array<juce::var> keys;
                        for (const auto& k : panel.fieldKeys()) keys.add(k);
                        r->setProperty("fields", keys);
                        ok = !op.hasProperty("field")
                          || panel.setField(op["field"].toString(), op["value"].toString());
                        if (!ok) error = "no field " + op["field"].toString();
                    }
                    else ok = canvas.applyScriptOp(op, warnings, error, *r);
                    all_ok = all_ok && ok;
                    r->setProperty("ok", ok);
                    r->setProperty("error", error);
                    juce::Array<juce::var> w;
                    for (const auto& x : warnings) w.add(x);
                    r->setProperty("warnings", w);
                    results.add(juce::var(r));
                }
            canvas.setDocument(nullptr);
            project::saveProjectFile(dir.getChildFile(script["save"].toString()), doc);

            auto* out = new juce::DynamicObject();
            out->setProperty("results", results);
            std::printf("%s\n", juce::JSON::toString(juce::var(out), true).toRawUTF8());
            return all_ok ? 0 : 1;
        } catch (const std::exception& e) {
            std::fprintf(stderr, "canvas script failed: %s\n", e.what());
            return 1;
        }
    }

    void runUndoSelfTest(juce::File project_file)
    {
        auto fail = [this](const juce::String& m) {
            std::fprintf(stderr, "undo-selftest FAIL: %s\n", m.toRawUTF8());
            setApplicationReturnValue(1);
            quit();
        };
        try {
            // Serialize a document through the production writer so the
            // comparison is byte-exact and independent of struct layout.
            auto serialize = [](const project::ProjectDocument& d)
                             -> juce::String {
                auto tmp = juce::File::createTempFile(".json");
                project::saveProjectFile(tmp, d);
                const auto s = tmp.loadFileAsString();
                tmp.deleteFile();
                return s;
            };

            project::ProjectDocument doc =
                project::parseProjectFile(project_file);
            const juce::String s0 = serialize(doc);

            UndoHistory hist;

            // Edit 1: a content-independent mutation the serializer sees.
            hist.snapshot(doc);
            doc.block_size += 1;
            const juce::String s1 = serialize(doc);
            if (s1 == s0)      return fail("mutation did not change output");
            if (!hist.canUndo()) return fail("canUndo false after snapshot");

            // Undo restores the pre-edit document exactly.
            if (!hist.undo(doc))        return fail("undo returned false");
            if (serialize(doc) != s0)   return fail("undo did not restore");
            if (!hist.canRedo())        return fail("canRedo false after undo");

            // Redo re-applies the edit exactly.
            if (!hist.redo(doc))        return fail("redo returned false");
            if (serialize(doc) != s1)   return fail("redo did not reapply");

            // A fresh edit clears the redo stack.
            hist.snapshot(doc);
            doc.block_size += 1;
            if (hist.canRedo())
                return fail("redo stack not cleared by new edit");

            // Plugin state and probe survive undo and redo; BPM, an
            // ordinary edit, does not.
            {
                project::ProjectDocument d = doc;
                project::PluginNodeSpec p;
                p.id   = "undo_selftest_plugin";
                p.path = project_file.getSiblingFile("x.vst3");
                d.plugins.push_back(p);
                const int bs = d.block_size;
                const double bpm0 = d.effectiveBpm();
                UndoHistory h;
                h.snapshot(d);
                d.block_size = bs + 1;
                d.plugins.back().state_b64          = "AAAA";
                d.plugins.back().probed_in_channels = 2;
                d.bpm = bpm0 + 1.0;
                if (!h.undo(d))             return fail("carry: undo false");
                if (d.block_size != bs)     return fail("carry: edit not undone");
                if (d.plugins.back().state_b64 != "AAAA")
                    return fail("carry: undo reverted plugin state");
                if (d.plugins.back().probed_in_channels != 2)
                    return fail("carry: undo reverted probe");
                if (d.effectiveBpm() != bpm0)
                    return fail("carry: undo did not revert bpm");
                d.plugins.back().state_b64 = "BBBB";
                if (!h.redo(d))             return fail("carry: redo false");
                if (d.block_size != bs + 1) return fail("carry: edit not redone");
                if (d.plugins.back().state_b64 != "BBBB")
                    return fail("carry: redo reverted plugin state");
                if (d.effectiveBpm() != bpm0 + 1.0)
                    return fail("carry: redo did not reapply bpm");
            }

            std::fprintf(stderr, "undo-selftest OK\n");
            setApplicationReturnValue(0);
            quit();
        } catch (const std::exception& e) {
            fail(juce::String("exception: ") + e.what());
        }
    }

    // Headless self-test for the autosave / crash-recovery sidecar. Drives
    // the real write/parse/clear helpers against a hermetic settings dir
    // (MINIHOST_DESKTOP_SETTINGS_DIR) and asserts the recovery contract:
    //   1. before any write, no sidecar exists;
    //   2. writeAutosaveSnapshot creates both files;
    //   3. parsing the sidecar reproduces the document byte-for-byte
    //      (through the production serializer);
    //   4. the meta file records the origin path exactly;
    //   5. clearAutosave removes both files.
    // Exit 0 on success, 1 on any broken invariant.
    // Plugin Browser dialog lifetime self-test.
    //
    // Regression cover for a use-after-free: DialogWindow::LaunchOptions::
    // launchAsync() enters the modal state with deleteWhenDismissed=true, so
    // the ModalComponentManager deletes the window as soon as it is
    // dismissed. Holding it in an owning pointer left that pointer dangling,
    // and the next showPluginBrowser() dereferenced it (segfault) while
    // shutdown() double-freed it.
    //
    // Dismissal is asynchronous -- setVisible(false) only marks the modal
    // item cancelled and posts to the manager, which deletes on a later
    // message-loop pass -- so the steps run off a timer, one per tick, with
    // the loop free to run in between. A loaded runner can deliver that pass
    // after the next tick, so dismissal checks re-poll for ~3 s before
    // failing. Asserts:
    //   1. opening creates a window;
    //   2. re-requesting while open reuses it (no second window stacked);
    //   3. after dismissal the tracking pointer reads null (not dangling);
    //   4. reopening after dismissal yields a live, fully-formed window;
    //   5. the same holds a second time round, and the final dismissal
    //      leaves nothing for shutdown() to free.
    // Exit 0 on success, 1 on any broken invariant.
    // Opens a non-live editor on `plugin_path` and checks syncEditorState:
    // an untouched open is clean, a reported edit is an Edit, and an
    // unreported state change is Noise on an unstable plugin and an Edit on
    // a stable one. Returns the exit code.
    int runEditorSyncSelfTest(const juce::String& plugin_path)
    {
        auto fail = [](const juce::String& m) {
            std::fprintf(stderr, "editor-sync-selftest FAIL: %s\n", m.toRawUTF8());
            return 1;
        };
        auto loaded = loadPlugin(plugin_path);
        if (loaded.plugin == nullptr) return fail(loaded.error);
        if (mh_get_num_params(loaded.plugin) < 1)
        {
            mh_close(loaded.plugin);
            return fail("plugin has no parameters");
        }

        EditorOptions opts{};
        opts.plugin_path    = plugin_path;
        opts.mode           = EditorMode::Interactive;
        opts.toolbar_label  = "Capture State";
        opts.toolbar_action = [](MH_Plugin*) {};
        opts.node_id        = "fx";
        // Owns and closes loaded.plugin.
        auto w = std::make_unique<EditorWindow>(
            std::move(opts), loaded.plugin, loaded.proc,
            [](EditorWindow*) {});
        armEditorBaseline(*w);
        std::fprintf(stderr, "editor-sync-selftest: editor=%s\n",
                     w->hasPluginEditor() ? "plugin" : "placeholder");

        project::ProjectDocument doc;
        project::PluginNodeSpec spec;
        spec.id        = "fx";
        spec.path      = juce::File(plugin_path);
        spec.state_b64 = w->stateBaseline();
        doc.plugins.push_back(spec);
        auto& state = doc.plugins.back().state_b64;

        if (!w->stateStable())         return fail("fixture state is not stable");
        if (w->touched())              return fail("touched right after open");
        if (syncEditorState(*w, doc) != EditorSync::None)
            return fail("untouched open was not clean");

        // A host-notified parameter change is a reported edit.
        mh_set_param(loaded.plugin, 0, 0.25f);
        if (!w->touched())             return fail("parameter change not reported");
        const juce::String before = state;
        if (syncEditorState(*w, doc) != EditorSync::Edit)
            return fail("reported edit was not an Edit");
        if (state == before)           return fail("Edit did not write the state");
        if (w->touched())              return fail("sync did not clear touched");

        // An unreported change (setValue only) on an unstable plugin is Noise.
        w->setStateStable(false);
        mh_set_param_rt(loaded.plugin, 0, 0.75f);
        if (w->touched())              return fail("silent change was reported");
        if (syncEditorState(*w, doc) != EditorSync::Noise)
            return fail("unreported change on unstable plugin was not Noise");

        // The same change on a stable plugin is an Edit.
        w->setStateStable(true);
        mh_set_param_rt(loaded.plugin, 0, 0.5f);
        if (syncEditorState(*w, doc) != EditorSync::Edit)
            return fail("unreported change on stable plugin was not an Edit");

        // A rename in Properties moves the editor to the new id, so its
        // edits still reach the node. The app's handler does the same.
        CanvasComponent canvas;
        canvas.setDocument(&doc);
        canvas.setOnNodeRenamed([&](const juce::String& o, const juce::String& n) {
            if (w->options().node_id == o) w->setNodeId(n);
        });
        auto* fields = new juce::DynamicObject();
        fields->setProperty("id", "fx2");
        auto* op = new juce::DynamicObject();
        op->setProperty("op", "properties");
        op->setProperty("id", "fx");
        op->setProperty("fields", juce::var(fields));
        juce::StringArray warnings;
        juce::String op_error;
        juce::DynamicObject op_result;
        if (!canvas.applyScriptOp(juce::var(op), warnings, op_error, op_result))
            return fail("rename failed: " + op_error);
        if (w->options().node_id != "fx2") return fail("editor did not follow the rename");
        mh_set_param(loaded.plugin, 0, 0.125f);
        if (syncEditorState(*w, doc) != EditorSync::Edit
            || doc.plugins.back().id != "fx2"
            || doc.plugins.back().state_b64 != w->stateBaseline())
            return fail("edit after a rename did not reach the renamed node");
        canvas.setDocument(nullptr);

        w.reset();
        std::fprintf(stderr, "editor-sync-selftest OK\n");
        return 0;
    }

    void runPluginBrowserSelfTest()
    {
        // Formats registered as in the GUI shell, so PluginListComponent is
        // built against a realistic format manager. owns_library_ stays
        // false: this mode must never write the user's known_plugins.xml.
        addHostFormats(plugin_format_manager_);

        auto fail = [this](const juce::String& m) {
            std::fprintf(stderr, "plugin-browser-selftest FAIL: %s\n",
                         m.toRawUTF8());
            setApplicationReturnValue(1);
            if (selftest_timer_) selftest_timer_->stopTimer();
            plugin_browser_window_.deleteAndZero();
            quit();
        };

        // The first window, captured so step 1 can prove a re-request while
        // it is still open reuses it instead of stacking a second dialog.
        // Both pointers are live at that moment, so the comparison is valid;
        // it is NOT reused across a dismissal (see step 3).
        auto first = std::make_shared<juce::Component*>(nullptr);
        auto step  = std::make_shared<int>(0);
        auto waits = std::make_shared<int>(0);

        // True while a dismissed window is still tracked and retries remain;
        // the current step then re-runs on the next tick.
        auto awaiting_delete = [this, step, waits]() {
            if (plugin_browser_window_.getComponent() != nullptr
                && ++*waits < 25)
            {
                --*step;
                return true;
            }
            *waits = 0;
            return false;
        };

        selftest_timer_ = std::make_unique<CallbackTimer>(
            [this, fail, first, step, awaiting_delete]() {
                switch ((*step)++)
                {
                case 0:
                    showPluginBrowser();
                    if (plugin_browser_window_.getComponent() == nullptr)
                        return fail("first open produced no window");
                    *first = plugin_browser_window_.getComponent();
                    return;

                case 1:
                    // Re-request while open: must reuse the same window.
                    showPluginBrowser();
                    if (plugin_browser_window_.getComponent() != *first)
                        return fail("re-request while open did not reuse "
                                    "the existing window");
                    // Dismiss exactly as the close button / Escape does
                    // (DialogWindow::closeButtonPressed -> setVisible false).
                    plugin_browser_window_->setVisible(false);
                    return;

                case 2:
                    // The manager owns the dismissed window and deletes it on
                    // a later pass; the tracking pointer must have gone null
                    // on its own rather than been left dangling.
                    if (awaiting_delete()) return;
                    if (plugin_browser_window_.getComponent() != nullptr)
                        return fail("window still tracked after dismissal -- "
                                    "pointer is dangling or delete never ran");
                    return;

                case 3:
                    // The step that used to segfault.
                    //
                    // Deliberately NOT compared against *first: the old
                    // window was freed in step 2, so the allocator may hand
                    // the very same block back here. Address identity across
                    // a free/alloc cycle proves nothing either way. What is
                    // structural is step 2 (the pointer nulled itself, so
                    // nothing dangled) plus a live, fully-formed window here.
                    showPluginBrowser();
                    if (auto* w = plugin_browser_window_.getComponent())
                    {
                        if (! w->isOnDesktop() || ! w->isVisible())
                            return fail("reopened window is not a live "
                                        "on-screen window");
                        if (w->getNumChildComponents() == 0)
                            return fail("reopened window has no content "
                                        "component");
                    }
                    else
                    {
                        return fail("reopen after dismissal produced no "
                                    "window");
                    }
                    plugin_browser_window_->setVisible(false);
                    return;

                case 4:
                    if (awaiting_delete()) return;
                    if (plugin_browser_window_.getComponent() != nullptr)
                        return fail("second dismissal left the window "
                                    "tracked");
                    // Third cycle: proves the reuse guard still holds after
                    // the pointer has been recycled twice.
                    showPluginBrowser();
                    if (plugin_browser_window_.getComponent() == nullptr)
                        return fail("third open produced no window");
                    plugin_browser_window_->setVisible(false);
                    return;

                default:
                    if (awaiting_delete()) return;
                    if (plugin_browser_window_.getComponent() != nullptr)
                        return fail("third dismissal left the window "
                                    "tracked");
                    selftest_timer_->stopTimer();
                    std::fprintf(stderr, "plugin-browser-selftest OK\n");
                    setApplicationReturnValue(0);
                    quit();
                    return;
                }
            });
        selftest_timer_->startTimer(120);
    }

    void runAutosaveSelfTest(juce::File project_file)
    {
        auto fail = [this](const juce::String& m) {
            std::fprintf(stderr, "autosave-selftest FAIL: %s\n", m.toRawUTF8());
            setApplicationReturnValue(1);
            quit();
        };
        try {
            auto serialize = [](const project::ProjectDocument& d)
                             -> juce::String {
                auto tmp = juce::File::createTempFile(".json");
                project::saveProjectFile(tmp, d);
                const auto s = tmp.loadFileAsString();
                tmp.deleteFile();
                return s;
            };

            // Start from a clean slate so assertion (1) is meaningful.
            clearAutosave();
            if (autosaveFile().existsAsFile())
                return fail("sidecar present before any write");

            project::ProjectDocument doc =
                project::parseProjectFile(project_file);
            const juce::String expected = serialize(doc);

            // A non-untitled origin path, mirroring a document opened from disk.
            const juce::File orig_path = project_file;
            writeAutosaveSnapshot(doc, orig_path);

            if (!autosaveFile().existsAsFile())
                return fail("snapshot did not create autosave.json");
            if (!autosaveMetaFile().existsAsFile())
                return fail("snapshot did not create autosave.meta");

            project::ProjectDocument recovered =
                project::parseProjectFile(autosaveFile());
            if (serialize(recovered) != expected)
                return fail("recovered document does not match original");

            if (autosaveMetaFile().loadFileAsString().trim()
                != orig_path.getFullPathName())
                return fail("meta file did not record the origin path");

            clearAutosave();
            if (autosaveFile().existsAsFile()
                || autosaveMetaFile().existsAsFile())
                return fail("clearAutosave left a file behind");

            // An unreadable sidecar is moved aside, never deleted.
            const juce::String junk = "{ not a project";
            autosaveFile().replaceWithText(junk);
            autosaveMetaFile().replaceWithText(orig_path.getFullPathName());
            bool threw = false;
            try { project::parseProjectFile(autosaveFile()); }
            catch (const std::exception&) { threw = true; }
            if (!threw) return fail("junk sidecar parsed");
            const juce::File kept = preserveUnreadableAutosave();
            if (kept == juce::File())
                return fail("preserveUnreadableAutosave did not move it");
            if (kept.loadFileAsString() != junk)
                return fail("kept sidecar content differs");
            if (autosaveFile().existsAsFile()
                || autosaveMetaFile().existsAsFile())
                return fail("unreadable sidecar left in place");
            kept.deleteFile();

            std::fprintf(stderr, "autosave-selftest OK\n");
            setApplicationReturnValue(0);
            quit();
        } catch (const std::exception& e) {
            fail(juce::String("exception: ") + e.what());
        }
    }

    // Headless in-process scan. `paths_override` is a ';'-separated list of
    // directories (empty = each format's default locations). `out_override`
    // is the XML destination (empty = the real known_plugins.xml).
    // `format_filter` restricts scanning to the one format whose name
    // matches (case-insensitive, e.g. "VST3"); empty scans every format.
    // Drives a juce::PluginDirectoryScanner per format to completion.
    //
    // Note: AudioUnit scanning enumerates the whole system component
    // registry and ignores `paths_override`, so a hermetic scan of a single
    // directory must also pass --scan-format=VST3 (or LV2) to avoid pulling
    // in every installed AU. `out_of_process` routes each probe through a
    // disposable child process (crash containment) via the same custom
    // scanner the interactive GUI uses.
    void runPluginScan(const juce::String& paths_override,
                       const juce::String& out_override,
                       const juce::String& format_filter,
                       bool out_of_process)
    {
        juce::AudioPluginFormatManager fm;
        addHostFormats(fm);

        // Merge into the list already at the destination, as a GUI rescan
        // does. Starting empty replaced the user's whole library, blacklist
        // included, with whatever this scan covered.
        const auto out = out_override.isNotEmpty()
                       ? juce::File(out_override)
                       : knownPluginsFile();
        juce::KnownPluginList list;
        if (out.existsAsFile())
            if (auto existing = juce::XmlDocument::parse(out))
                list.recreateFromXml(*existing);
        OutOfProcessPluginScanner* oop = nullptr;
        if (out_of_process)
        {
            auto scanner = std::make_unique<OutOfProcessPluginScanner>();
            oop = scanner.get();
            list.setCustomScanner(std::move(scanner));
        }
        const auto dead_mans_pedal =
            settingsFile().getSiblingFile("plugin_scan.deadman");
        dead_mans_pedal.getParentDirectory().createDirectory();

        int total_found = 0, total_failed = 0, formats_scanned = 0;
        for (auto* format : fm.getFormats())
        {
            if (format == nullptr) continue;
            if (format_filter.isNotEmpty()
                && !format->getName().equalsIgnoreCase(format_filter))
                continue;
            ++formats_scanned;

            juce::FileSearchPath search;
            if (paths_override.isNotEmpty())
                search = juce::FileSearchPath(paths_override);
            else
                search = format->getDefaultLocationsToSearch();

            juce::PluginDirectoryScanner scanner(
                list, *format, search, /*searchRecursively=*/true,
                dead_mans_pedal, /*allowAsync=*/false);

            const int before = list.getNumTypes();
            juce::String being_scanned;
            while (scanner.scanNextFile(/*dontRescanIfAlreadyInList=*/true,
                                        being_scanned))
            {
                // scanNextFile advances one plugin per call.
            }
            const int found = list.getNumTypes() - before;
            const int failed = scanner.getFailedFiles().size();
            total_found  += found;
            total_failed += failed;
            std::fprintf(stderr, "scan[%s]: found %d, failed %d\n",
                         format->getName().toRawUTF8(), found, failed);
        }

        // A misspelt --scan-format scanned nothing and still wrote.
        if (formats_scanned == 0)
        {
            juce::StringArray names;
            for (auto* format : fm.getFormats())
                if (format != nullptr) names.add(format->getName());
            std::fprintf(stderr, "scan: no format named %s (one of %s)\n",
                         format_filter.toRawUTF8(),
                         names.joinIntoString(", ").toRawUTF8());
            setApplicationReturnValue(2);
            quit();
            return;
        }

        bool wrote = false;
        if (auto xml = std::unique_ptr<juce::XmlElement>(list.createXml()))
        {
            out.getParentDirectory().createDirectory();
            wrote = xml->writeTo(out);
            if (wrote)
                std::fprintf(stderr, "scan: wrote %d plugins to %s\n",
                             list.getNumTypes(), out.getFullPathName().toRawUTF8());
            else
                std::fprintf(stderr, "scan: FAILED to write %s\n",
                             out.getFullPathName().toRawUTF8());
        }
        std::fprintf(stderr, "scan: total found %d, failed %d\n",
                     total_found, total_failed);
        // The scanner's helper never ran: the scan is incomplete.
        const bool scanner_failed = oop != nullptr && oop->scannerFailed();
        setApplicationReturnValue(wrote && !scanner_failed ? 0 : 1);
        quit();
    }

    // on_success (if set) runs after a successful write -- used by the
    // save-before-quit flow to quit only once the save lands.
    void saveCurrentProject(std::function<void()> on_success = {})
    {
        if (!mainWindow_) return;
        auto* doc  = mainWindow_->currentDocument();
        const auto& path = mainWindow_->currentProjectPath();
        if (doc == nullptr) return;
        // Untitled (no path yet) -> fall through to Save As.
        if (path == juce::File())
        { saveCurrentProjectAs(std::move(on_success)); return; }
        syncPluginStateIntoDocument();
        try {
            project::saveProjectFile(path, *doc);
            // The working copy now matches disk: no unsaved work to recover
            // and nothing to prompt about on quit.
            clearAutosave();
            unsaved_changes_ = false;
            std::fprintf(stderr, "saved %s\n",
                         path.getFullPathName().toRawUTF8());
            if (on_success) on_success();
        } catch (const std::exception& e) {
            juce::AlertWindow::showMessageBoxAsync(
                juce::AlertWindow::WarningIcon,
                "Failed to save project",
                e.what());
        }
    }

    void saveCurrentProjectAs(std::function<void()> on_success = {})
    {
        if (!mainWindow_) return;
        auto* doc = mainWindow_->currentDocument();
        if (doc == nullptr) return;
        save_chooser_ = std::make_unique<juce::FileChooser>(
            "Save project as",
            mainWindow_->currentProjectPath() == juce::File()
                ? juce::File::getSpecialLocation(
                      juce::File::userDocumentsDirectory)
                  .getChildFile("untitled.json")
                : mainWindow_->currentProjectPath(),
            "*.json");
        const int flags = juce::FileBrowserComponent::saveMode
                        | juce::FileBrowserComponent::canSelectFiles
                        | juce::FileBrowserComponent::warnAboutOverwriting;
        save_chooser_->launchAsync(flags,
            [this, on_success = std::move(on_success)]
            (const juce::FileChooser& fc) {
                auto file = fc.getResult();
                if (file == juce::File()) return;   // cancelled: no continuation
                if (!file.hasFileExtension("json"))
                    file = file.withFileExtension("json");
                auto* doc = mainWindow_->currentDocument();
                if (doc == nullptr) return;
                syncPluginStateIntoDocument();
                try {
                    project::saveProjectFile(file, *doc);
                    clearAutosave();
                    unsaved_changes_ = false;
                    mainWindow_->retitleAfterSaveAs(file);
                    std::fprintf(stderr, "saved %s\n",
                                 file.getFullPathName().toRawUTF8());
                    if (on_success) on_success();
                } catch (const std::exception& e) {
                    juce::AlertWindow::showMessageBoxAsync(
                        juce::AlertWindow::WarningIcon,
                        "Failed to save project",
                        e.what());
                }
            });
    }

    // An example project opened as an untitled document: Save asks where
    // to put it, and the example itself is never overwritten.
    void openTemplate(const juce::File& f)
    {
        if (!mainWindow_) return;
        if (live_ && live_->loadedProject() != nullptr) stopLive();
        try {
            auto doc = project::parseProjectFile(f);
            closeCanvasEditors();
            mainWindow_->showProject(std::move(doc), juce::File());
            clearAutosave();
            doc_dirty_ = true;
            unsaved_changes_ = true;
        } catch (const std::exception& e) {
            juce::AlertWindow::showMessageBoxAsync(
                juce::AlertWindow::WarningIcon, "Failed to open template", e.what());
        }
    }

    void newProject()
    {
        if (!mainWindow_) return;
        // The project live mode runs against is about to be replaced.
        if (live_ && live_->loadedProject() != nullptr) stopLive();
        closeCanvasEditors();
        project::ProjectDocument blank;
        blank.sample_rate = 48000;
        blank.block_size  = 512;
        mainWindow_->showProject(std::move(blank), juce::File());
        // A fresh empty project has nothing unsaved yet. The old sidecar
        // holds the replaced document; left behind, a crash would offer it.
        clearAutosave();
        unsaved_changes_ = false;
    }

    // Opens an editor for a plugin node of the current project. While
    // live mode runs, the editor is attached to the engine's own instance,
    // so edits are heard; captureLiveState later copies them into the
    // document. Otherwise the plugin is freshly mh_open'd with state_b64
    // restored, and "Capture State" writes its state back.
    void openCanvasPluginEditor(int plugin_index)
    {
        if (!mainWindow_) return;
        auto* doc = mainWindow_->currentDocument();
        if (doc == nullptr) return;
        if (plugin_index < 0
            || plugin_index >= (int) doc->plugins.size()) return;

        const auto& spec = doc->plugins[(size_t) plugin_index];
        // AU nodes carry a base64 descriptor and no usable path; decode it
        // so the editor loads via mh_open_desc.
        juce::String desc_xml;
        if (spec.descriptor.isNotEmpty())
        {
            juce::MemoryBlock mb;
            juce::MemoryOutputStream os(mb, false);
            if (juce::Base64::convertFromBase64(os, spec.descriptor))
                desc_xml = juce::String::fromUTF8(
                    static_cast<const char*>(mb.getData()), (int) mb.getSize());
        }

        EditorOptions opts{};
        opts.plugin_path    = spec.path.getFullPathName();
        opts.descriptor_xml = desc_xml;
        opts.output_path    = juce::String(kDefaultOut);
        opts.mode           = EditorMode::Interactive;
        opts.toolbar_label  = "Capture State";
        opts.node_id        = spec.id;

        // The node id is read from the window at click time: a rename
        // moves it (setOnNodeRenamed).
        opts.toolbar_action = [this](MH_Plugin* p) {
            for (auto* w : editors_)
                if (w->plugin() == p)
                {
                    captureStateForCanvasPlugin(w->options().node_id, p);
                    return;
                }
        };

        LoadedPlugin loaded;
        if (live_ && live_->isRunning())
            loaded.plugin = live_->pluginForNode(spec.id);
        if (loaded.plugin != nullptr)
        {
            // One editor per live instance: createEditorIfNeeded returns
            // the open editor, which two windows cannot both own.
            if (auto* open = findLiveEditor(spec.id))
            {
                open->toFront(true);
                return;
            }
            loaded.proc = static_cast<juce::AudioProcessor*>(
                mh_get_juce_processor(loaded.plugin));
            opts.owns_plugin = false;
            opts.state_guard = [this](const std::function<void()>& fn) {
                live_->withAudioHeld(fn);
            };
        }
        else
        {
            // One editor per node: two would each overwrite the node's
            // state with their own on capture and close.
            for (auto* w : editors_)
                if (w->options().owns_plugin && w->options().node_id == spec.id)
                {
                    w->toFront(true);
                    return;
                }
            loaded = loadPlugin(spec.path.getFullPathName(), desc_xml);
            if (loaded.plugin == nullptr)
            {
                juce::AlertWindow::showMessageBoxAsync(
                    juce::AlertWindow::WarningIcon,
                    "Failed to load plugin",
                    loaded.error);
                return;
            }
            if (spec.state_b64.isNotEmpty())
            {
                juce::MemoryBlock mb;
                juce::MemoryOutputStream out(mb, false);
                if (juce::Base64::convertFromBase64(out, spec.state_b64))
                    mh_set_state(loaded.plugin, mb.getData(),
                                 (int) mb.getSize());
            }
        }

        auto* w = new EditorWindow(
            std::move(opts), loaded.plugin, loaded.proc,
            [this](EditorWindow* victim) {
                // A non-live editor's instance dies with the window.
                syncEditorIntoDocument(*victim);
                for (int i = 0; i < editors_.size(); ++i)
                    if (editors_[i] == victim) {
                        editors_.remove(i);
                        break;
                    }
            });
        if (w->options().owns_plugin) armEditorBaseline(*w);
        editors_.add(w);
    }

    // Records the open-time state and whether it encodes stably: two
    // encodes with no edit between them that differ mean the blob alone
    // cannot show an edit.
    static void armEditorBaseline(EditorWindow& w)
    {
        const juce::String b1 = project::encodePluginState(w.plugin());
        const juce::String b2 = project::encodePluginState(w.plugin());
        w.setStateBaseline(b1);
        w.setStateStable(b1 == b2);
    }

    // Edit: an edit to save (Save prompt). Noise: the blob changed with no
    // reported edit on a plugin that encodes unstably; kept in the document
    // and autosaved, but not prompted for.
    enum class EditorSync { None, Noise, Edit };

    // Writes a non-live canvas editor's plugin state into its node of `doc`
    // if it changed since the window's baseline.
    static EditorSync syncEditorState(EditorWindow& w,
                                      project::ProjectDocument& doc)
    {
        const auto& o = w.options();
        if (!o.owns_plugin || o.node_id.isEmpty() || w.plugin() == nullptr)
            return EditorSync::None;
        const juce::String enc = project::encodePluginState(w.plugin());
        if (enc.isEmpty() || enc == w.stateBaseline()) return EditorSync::None;
        for (auto& p : doc.plugins)
            if (p.id == o.node_id)
            {
                const bool edit = w.touched() || w.stateStable();
                w.setStateBaseline(enc);
                if (p.state_b64 == enc) return EditorSync::None;
                p.state_b64 = enc;
                return edit ? EditorSync::Edit : EditorSync::Noise;
            }
        return EditorSync::None;
    }

    // syncEditorState on the open document, then the dirty flags. Returns
    // true if the document changed.
    bool syncEditorIntoDocument(EditorWindow& w)
    {
        if (!mainWindow_) return false;
        auto* doc = mainWindow_->currentDocument();
        if (doc == nullptr) return false;
        const auto r = syncEditorState(w, *doc);
        if (r == EditorSync::None) return false;
        doc_dirty_ = true;
        if (r == EditorSync::Edit) unsaved_changes_ = true;
        if (auto* cv = mainWindow_->canvas())
            cv->notifyDocumentChanged();
        return true;
    }

    // Copies every open editor's plugin state into the document: non-live
    // windows by baseline, live instances via captureLiveState.
    bool syncPluginStateIntoDocument()
    {
        bool changed = false;
        for (auto* w : editors_)
            changed |= syncEditorIntoDocument(*w);
        changed |= syncLiveStateIntoDocument();
        return changed;
    }

    // Closes the non-live canvas editors. Called when the document is
    // replaced, after its state was synced: a node id in the next document
    // must not receive another project's plugin state.
    void closeCanvasEditors()
    {
        for (int i = editors_.size() - 1; i >= 0; --i)
        {
            const auto& o = editors_[i]->options();
            if (o.owns_plugin && o.node_id.isNotEmpty())
                editors_.remove(i);
        }
    }

    EditorWindow* findLiveEditor(const juce::String& node_id)
    {
        for (auto* w : editors_)
            if (!w->options().owns_plugin && w->options().node_id == node_id)
                return w;
        return nullptr;
    }

    // Closes every editor attached to the live engine. Returns the node
    // ids and window bounds so reopenLiveEditors can restore them after
    // a restart.
    struct ClosedEditor { juce::String node_id; juce::Rectangle<int> bounds; };
    std::vector<ClosedEditor> closeLiveEditors()
    {
        std::vector<ClosedEditor> closed;
        for (int i = editors_.size() - 1; i >= 0; --i)
        {
            auto* w = editors_[i];
            if (w->options().owns_plugin) continue;
            closed.push_back({ w->options().node_id, w->getBounds() });
            editors_.remove(i);
        }
        return closed;
    }

    void reopenLiveEditors(const std::vector<ClosedEditor>& closed)
    {
        if (!mainWindow_) return;
        auto* doc = mainWindow_->currentDocument();
        if (doc == nullptr) return;
        for (const auto& c : closed)
        {
            for (size_t i = 0; i < doc->plugins.size(); ++i)
                if (doc->plugins[i].id == c.node_id)
                {
                    openCanvasPluginEditor((int) i);
                    if (auto* w = findLiveEditor(c.node_id))
                        w->setBounds(c.bounds);
                    break;
                }
        }
    }

    // Copies the live instances' state into the document. Returns true if
    // the document changed; the dirty flags follow.
    bool syncLiveStateIntoDocument()
    {
        // loadedProject, not isRunning: after a render failure the engine
        // is stopped but its plugins hold the user's edits.
        if (!live_ || live_->loadedProject() == nullptr || !mainWindow_) return false;
        auto* doc = mainWindow_->currentDocument();
        auto* lp  = live_->loadedProject();
        if (doc == nullptr || lp == nullptr) return false;
        if (!live_->withAudioHeld([&] { return project::captureLiveState(*lp, *doc); }))
            return false;
        doc_dirty_       = true;
        unsaved_changes_ = true;
        if (auto* cv = mainWindow_->canvas())
            cv->notifyDocumentChanged();
        return true;
    }

    // Restarts live mode when an edit changed the graph. A sequencer or
    // layout edit leaves the fingerprint alone and needs nothing. While
    // recording, the restart waits for Stop: Play overwrites the sinks.
    void maybeApplyLiveEdit()
    {
        if (!apply_edits_live_ || !live_ || !live_->isRunning() || !mainWindow_)
            return;
        auto* doc = mainWindow_->currentDocument();
        if (doc == nullptr) return;
        if (project::liveTopologyFingerprint(*doc) == live_fingerprint_) return;
        if (live_->isRecording())
        {
            live_restart_pending_ = true;
            return;
        }
        restartLiveForEdit();
    }

    void restartLiveForEdit()
    {
        live_restart_pending_ = false;
        const bool was_playing = live_ && live_->isTransportPlaying();
        startLive(/*keep_transport=*/true);
        if (was_playing && live_ && live_->isRunning())
        {
            juce::String err;
            live_->play(err);
        }
    }

    void transportStop()
    {
        if (!live_) return;
        live_->stopTransport();
        reportTakeProblem();
        if (live_restart_pending_) restartLiveForEdit();
    }

    // Writes the state of `p`, the plugin in the editor whose Capture
    // button was pressed, into node `node_id`. The node is re-resolved by
    // id: the user may have edited the doc while the editor was open.
    void captureStateForCanvasPlugin(juce::String node_id, MH_Plugin* p)
    {
        if (!mainWindow_ || p == nullptr) return;
        auto* doc = mainWindow_->currentDocument();
        if (doc == nullptr) return;

        int plugin_index = -1;
        for (size_t i = 0; i < doc->plugins.size(); ++i)
            if (doc->plugins[i].id == node_id) { plugin_index = (int) i; break; }
        if (plugin_index < 0)
        {
            // Deleted, or removed by an undo: say so rather than do nothing.
            juce::AlertWindow::showMessageBoxAsync(
                juce::AlertWindow::WarningIcon, "Capture failed",
                "Node '" + node_id + "' is no longer in the project, so its "
                "state was not captured.");
            return;
        }

        const juce::String encoded = project::encodePluginState(p);
        if (encoded.isEmpty())
        {
            juce::AlertWindow::showMessageBoxAsync(
                juce::AlertWindow::WarningIcon,
                "Capture failed",
                "The plugin returned no state.");
            return;
        }
        doc->plugins[(size_t) plugin_index].state_b64 = encoded;
        for (auto* w : editors_)
            if (w->plugin() == p) w->setStateBaseline(encoded);
        // Capturing state mutates the document outside the canvas edit path
        // (which drives the dirty flags), so mark it dirty here too.
        doc_dirty_       = true;
        unsaved_changes_ = true;
        if (auto* cv = mainWindow_->canvas())
            cv->notifyDocumentChanged();
        std::fprintf(stderr,
            "captured state for plugin '%s'\n", node_id.toRawUTF8());
    }

    void openProjectInCanvas(juce::File project_file)
    {
        // Stop any live engine first -- switching projects mid-stream
        // would invalidate the audio thread's compiled graph.
        if (live_ && live_->loadedProject() != nullptr) stopLive();
        try {
            auto doc = project::parseProjectFile(project_file);
            closeCanvasEditors();
            if (mainWindow_)
                mainWindow_->showProject(std::move(doc), project_file);
            // Just loaded from disk: the working copy matches the file, and
            // the old sidecar belongs to the replaced document.
            clearAutosave();
            unsaved_changes_ = false;
        } catch (const std::exception& e) {
            juce::AlertWindow::showMessageBoxAsync(
                juce::AlertWindow::WarningIcon,
                "Failed to open project",
                e.what());
        }
    }

    LiveEngine& ensureLiveEngine()
    {
        if (!live_)
        {
            live_ = std::make_unique<LiveEngine>();
            live_->setOnRenderFailure([this]() { handleLiveRenderFailure(); });
        }
        return *live_;
    }

    // The audio thread stopped the engine after a block failed to render.
    // The plugins are still loaded, so stopLive can capture their state.
    void handleLiveRenderFailure()
    {
        stopLive();
        juce::AlertWindow::showMessageBoxAsync(
            juce::AlertWindow::WarningIcon,
            "Live mode stopped",
            "The graph failed to render a block, so live mode stopped. "
            "Plugin edits were copied into the project; save to keep them. "
            "Recordings made so far were kept.");
    }

    // Tells the user about a take that dropped audio or failed to write.
    void reportTakeProblem()
    {
        if (!live_) return;
        const auto msg = live_->consumeTakeProblem();
        if (msg.isNotEmpty())
            juce::AlertWindow::showMessageBoxAsync(
                juce::AlertWindow::WarningIcon, "Recording problem", msg);
    }

    void showAudioSettings()
    {
        auto& engine = ensureLiveEngine();
        auto* selector = new juce::AudioDeviceSelectorComponent(
            engine.deviceManager(),
            /*minInput=*/0,  /*maxInput=*/16,
            /*minOutput=*/2, /*maxOutput=*/16,
            /*showMidiInput=*/false,
            /*showMidiOutput=*/false,
            /*showChannelsAsStereoPairs=*/true,
            /*hideAdvancedOptions=*/false);
        selector->setSize(640, 480);

        juce::DialogWindow::LaunchOptions opts;
        opts.dialogTitle = "Audio Device Settings";
        opts.content.setOwned(selector);
        opts.escapeKeyTriggersCloseButton = true;
        opts.useNativeTitleBar = true;
        opts.resizable = true;
        opts.launchAsync();
    }

    // keep_transport: a restart after a graph edit, which keeps the
    // playhead and a narrowed loop region.
    void startLive(bool keep_transport = false)
    {
        if (!mainWindow_) return;
        auto* doc = mainWindow_->currentDocument();
        if (doc == nullptr)
        {
            juce::AlertWindow::showMessageBoxAsync(
                juce::AlertWindow::InfoIcon,
                "No project",
                "Open a project first (File > Open Project...).");
            return;
        }

        // Topology swap under mute: stop -> reload -> start. Uses the open
        // document, so unsaved edits are heard. The old instances go with
        // the stop, so their edits and editor windows are collected first.
        syncPluginStateIntoDocument();
        const auto closed_editors = closeLiveEditors();
        live_restart_pending_ = false;
        auto& engine = ensureLiveEngine();
        juce::String err;
        if (!engine.start(*doc, err, /*attach_device=*/true, keep_transport))
        {
            mainWindow_->setLiveRunning(false);
            // start() freed the previous LoadedProject before failing.
            if (auto* c = mainWindow_->canvas())
                c->setLiveProject(nullptr);
            juce::AlertWindow::showMessageBoxAsync(
                juce::AlertWindow::WarningIcon,
                "Could not start live mode",
                err);
            return;
        }
        engine.setBpm(doc->effectiveBpm());
        mainWindow_->setLiveRunning(true);
        if (auto* c = mainWindow_->canvas())
        {
            c->setLiveProject(engine.loadedProject());
            // The plugins are open now: fill probe data missing from older
            // project files, which fixes their canvas ports.
            if (project::fillMissingProbes(*doc, *engine.loadedProject()))
            {
                c->refreshLayout();
                doc_dirty_ = true;
                unsaved_changes_ = true;
            }
        }
        live_fingerprint_ = project::liveTopologyFingerprint(*doc);
        reopenLiveEditors(closed_editors);
        std::fprintf(stderr, "live: started\n");
    }

    // Sequencer settings apply live without a restart.
    void pushSequencerEdits()
    {
        if (!live_ || !live_->isRunning() || !mainWindow_) return;
        const auto* doc = mainWindow_->currentDocument();
        if (doc == nullptr) return;
        for (const auto& s : doc->sequencers)
            live_->updateSequencer(s.id, s.params);
        for (const auto& s : doc->step_sequencers)
            live_->updateStepSequencer(s.id, s.lanes);
    }

    void toggleLoop()
    {
        auto& engine = ensureLiveEngine();
        engine.setLooping(!engine.isLooping());
        if (mainWindow_) mainWindow_->setLooping(engine.isLooping());
    }

    // Starts live mode first if needed, so Play is one step.
    void transportPlay()
    {
        if (!live_ || !live_->isRunning()) startLive();
        if (!live_ || !live_->isRunning()) return;
        juce::String err;
        if (!live_->play(err))
            juce::AlertWindow::showMessageBoxAsync(
                juce::AlertWindow::WarningIcon,
                "Could not start transport", err);
    }

    void stopLive()
    {
        syncLiveStateIntoDocument();
        closeLiveEditors();
        live_restart_pending_ = false;
        if (live_) live_->stop();
        reportTakeProblem();
        if (mainWindow_)
        {
            mainWindow_->setLiveRunning(false);
            if (auto* c = mainWindow_->canvas())
                c->setLiveProject(nullptr);
        }
        std::fprintf(stderr, "live: stopped\n");
    }

    void showMidiInputDialog()
    {
        auto& engine = ensureLiveEngine();
        // Enumerate ports via libminihost (libremidi-backed). Names are
        // the persistence key passed to LiveEngine::setMidiInputDevice.
        juce::StringArray port_names;
        const int n_ports = mh_midi_get_num_inputs();
        char buf[256];
        for (int i = 0; i < n_ports; ++i)
            if (mh_midi_get_input_name(i, buf, sizeof(buf)))
                port_names.add(juce::String::fromUTF8(buf));

        juce::PopupMenu m;
        // static storage duration: usable inside the async menu lambda below
        // without an explicit capture (MSVC requires capture for a plain
        // `const int` local; GCC/Clang do not -- C3493).
        static constexpr int kNone = 1;
        m.addItem(kNone, "None",
                  /*isActive=*/true,
                  /*isTicked=*/engine.midiInputDevice().isEmpty());
        m.addSeparator();
        for (int i = 0; i < port_names.size(); ++i)
        {
            const auto& name = port_names[i];
            m.addItem(kNone + 1 + i, name,
                      true,
                      engine.midiInputDevice() == name);
        }

        juce::PopupMenu::Options opts;
        if (mainWindow_)
            opts = opts.withTargetComponent(mainWindow_.get());
        m.showMenuAsync(opts,
            [this, port_names](int chosen) {
                if (chosen <= 0) return;
                auto& eng = ensureLiveEngine();
                if (chosen == kNone) eng.setMidiInputDevice({});
                else
                {
                    const int idx = chosen - kNone - 1;
                    if (idx >= 0 && idx < port_names.size())
                        eng.setMidiInputDevice(port_names[idx]);
                }
            });
    }

    void showLoopDialog()
    {
        if (!live_) return;
        const double sr = live_->projectSampleRate() > 0.0
                        ? live_->projectSampleRate() : 48000.0;
        auto* aw = new juce::AlertWindow(
            "Loop region",
            "Loop in seconds (set both to 0 to disable):",
            juce::AlertWindow::QuestionIcon);
        aw->addTextEditor("start",
                          juce::String(live_->loopStart() / sr),
                          "loop start (s)");
        aw->addTextEditor("end",
                          juce::String(live_->loopEnd()   / sr),
                          "loop end (s)");
        aw->addButton("OK",     1, juce::KeyPress(juce::KeyPress::returnKey));
        aw->addButton("Cancel", 0, juce::KeyPress(juce::KeyPress::escapeKey));
        aw->enterModalState(true,
            juce::ModalCallbackFunction::create(
                [this, aw, sr](int result) {
                    if (result == 1)
                    {
                        const double s
                            = aw->getTextEditorContents("start").getDoubleValue();
                        const double e
                            = aw->getTextEditorContents("end").getDoubleValue();
                        const long long ss = (long long) (s * sr);
                        const long long es = (long long) (e * sr);
                        live_->setLoop(ss, es, ss < es);
                        if (mainWindow_) mainWindow_->setLooping(ss < es);
                    }
                    delete aw;
                }),
            /*deleteWhenDismissed=*/false);
    }

    // Tempo is a project setting (saved, used by renders) and also drives
    // the live transport.
    void showBpmDialog()
    {
        auto* doc = mainWindow_ ? mainWindow_->currentDocument() : nullptr;
        if (doc == nullptr) return;
        auto* aw = new juce::AlertWindow(
            "Set BPM",
            "Tempo in beats per minute (1-960):",
            juce::AlertWindow::QuestionIcon);
        aw->addTextEditor("bpm", juce::String(doc->effectiveBpm()), {}, false);
        aw->addButton("OK",     1, juce::KeyPress(juce::KeyPress::returnKey));
        aw->addButton("Cancel", 0, juce::KeyPress(juce::KeyPress::escapeKey));
        aw->enterModalState(true,
            juce::ModalCallbackFunction::create(
                [this, aw](int result) {
                    if (result == 1)
                    {
                        const double bpm
                            = aw->getTextEditorContents("bpm").getDoubleValue();
                        auto* d = mainWindow_ ? mainWindow_->currentDocument() : nullptr;
                        if (bpm > 0.0 && bpm < 1000.0 && d != nullptr
                            && bpm != d->effectiveBpm())
                        {
                            // An undo step; the edit callback marks the
                            // document dirty and sets the transport.
                            if (auto* cv = mainWindow_->canvas())
                                cv->recordExternalEdit();
                            d->bpm = bpm;
                        }
                    }
                    delete aw;
                }),
            /*deleteWhenDismissed=*/false);
    }

    juce::OwnedArray<EditorWindow>     editors_;
    std::unique_ptr<MainWindow>        mainWindow_;
    std::unique_ptr<LiveEngine>        live_;
    // liveTopologyFingerprint of the document live mode last started
    // from; an edit that changes it restarts the engine (see
    // maybeApplyLiveEdit). Deferred while recording.
    juce::String                       live_fingerprint_;
    bool                               live_restart_pending_ = false;
    bool                               apply_edits_live_     = true;
    std::unique_ptr<juce::FileChooser> save_chooser_;

    // Plugin library (scanned via the Plugin Browser, persisted to
    // known_plugins.xml). The format manager owns the host format
    // objects used for scanning; instantiation for the audio graph still
    // goes through mh_open.
    juce::AudioPluginFormatManager      plugin_format_manager_;
    juce::KnownPluginList               known_plugins_;
    // NOT owning: DialogWindow::LaunchOptions::launchAsync() enters the modal
    // state with deleteWhenDismissed=true, so the ModalComponentManager frees
    // the window as soon as it is dismissed (close button or Escape). A
    // unique_ptr here would dangle on the next showPluginBrowser() and
    // double-free at shutdown; SafePointer nulls itself on that deletion.
    juce::Component::SafePointer<juce::DialogWindow> plugin_browser_window_;
    juce::Component::SafePointer<juce::DialogWindow> ab_window_;
    std::unique_ptr<juce::FileChooser>  plugin_chooser_;

    // Drives --plugin-browser-selftest one step per tick so the message
    // loop runs between them (modal dismissal completes asynchronously).
    std::unique_ptr<CallbackTimer> selftest_timer_;

    // Set only when this process was relaunched as a scan worker (see the
    // top of initialise()); keeps the child's IPC connection alive.
    std::unique_ptr<PluginScannerSubprocess> scanner_subprocess_;

    // True only in the GUI app-shell instance holding sidecar_lock_: the one
    // process that persists known_plugins_.
    bool owns_library_ = false;
    // Raised by known_plugins_ change messages; the heartbeat saves.
    bool library_dirty_ = false;
    struct LibraryListener : juce::ChangeListener {
        std::function<void()> fn;
        void changeListenerCallback(juce::ChangeBroadcaster*) override
        { if (fn) fn(); }
    };
    LibraryListener library_listener_;

    // Autosave / crash recovery. The heartbeat timer writes autosaveFile()
    // when doc_dirty_ is set; the flag is raised by canvas edits (via
    // MainWindow's external-edited callback) and by state capture, and
    // lowered on a successful write, explicit save, or discard. Only the GUI
    // shell arms this (autosave_enabled_); see initialise()/shutdown().
    std::unique_ptr<juce::Timer> autosave_timer_;
    bool                         doc_dirty_        = false;
    bool                         autosave_enabled_ = false;
    // False in a GUI instance started while another holds sidecar_lock_.
    // Headless self-tests keep the default and use the sidecar freely.
    bool                         owns_sidecar_     = true;
    std::unique_ptr<juce::InterProcessLock> sidecar_lock_;

    // Unsaved-changes tracking for the save-before-quit prompt. Distinct from
    // doc_dirty_ (which measures change since the last *autosave* and resets
    // every heartbeat): unsaved_changes_ measures change since the last
    // *explicit* Save and is only cleared by Save / Save As (or a fresh
    // New / Open). quit_dialog_open_ guards against stacking prompts.
    bool                         unsaved_changes_  = false;
    bool                         quit_dialog_open_ = false;
};

} // namespace minihost_desktop

START_JUCE_APPLICATION(minihost_desktop::DesktopApplication)
