// node_registry.cpp -- see node_registry.h for design.

#include "node_registry.h"
#include "sequencer.h"
#include "minihost.h"

#include <juce_core/juce_core.h>
#include <juce_gui_basics/juce_gui_basics.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace minihost_desktop {

namespace {

// Node accents by category, so a graph reads as sources -> processing ->
// sinks. kMidi matches the MIDI edge and port colour in canvas.cpp.
namespace palette {
const juce::Colour kSource  (0xff4a90d9);  // file, device and metronome inputs
const juce::Colour kPlugin  (0xff3fb5a5);
const juce::Colour kRouting (0xff74b36a);  // mix, gain, bus, channel pick/merge
const juce::Colour kMidi    (0xffb98be0);
const juce::Colour kSink    (0xffe08a3c);  // file and device outputs
const juce::Colour kMonitor (0xff8a9bb0);
} // namespace palette

using project::ProjectDocument;
using project::LoadedProject;

//============================================================
// Reusable accessors keyed by pointer-to-member of a doc vector
//
// Each NodeKindEntry needs count / id_at / erase_by_id functions
// that all do the same thing modulo which doc vector they hit.
// Templating on the pointer-to-member collapses the boilerplate.
//============================================================
template <auto VecPtr>
int count_of(const ProjectDocument& d)
{
    return (int) (d.*VecPtr).size();
}

template <auto VecPtr>
juce::String id_of(const ProjectDocument& d, int idx)
{
    return (d.*VecPtr)[(size_t) idx].id;
}

template <auto VecPtr>
void erase_of(ProjectDocument& d, const juce::String& id)
{
    auto& v = d.*VecPtr;
    v.erase(std::remove_if(v.begin(), v.end(),
        [&](const auto& s){ return s.id == id; }), v.end());
}

// Common pattern: setProperty("kind", kind), setProperty("id", id).
// pushNode is provided by the caller as a closure that adds the
// finished DynamicObject to the nodes array.
//
//============================================================
// Per-kind serialize_all helpers
//============================================================

// Generic shape for kinds where we just emit a small set of fields.
// Each kind needs its own lambda; this is only sugar.

//============================================================
// JSON property helpers
//============================================================
static int prop_int(const juce::var& v, const juce::String& key, int dflt)
{
    const juce::Identifier id(key);
    if (v.getDynamicObject()->hasProperty(id))
        return (int) v[id];
    return dflt;
}
static double prop_double(const juce::var& v, const juce::String& key, double dflt)
{
    const juce::Identifier id(key);
    if (v.getDynamicObject()->hasProperty(id))
        return (double) v[id];
    return dflt;
}
static juce::String prop_string(const juce::var& v, const juce::String& key,
                                 const juce::String& dflt)
{
    const juce::Identifier id(key);
    if (v.getDynamicObject()->hasProperty(id))
    {
        auto x = v[id];
        if (x.isString()) return x.toString();
    }
    return dflt;
}

// Required-field accessors that throw ProjectError when missing or
// the wrong type, matching the pre-registry behavior of the
// requireXxx helpers in project.cpp.
static int require_int(const juce::var& v, const juce::String& key)
{
    const juce::Identifier id(key);
    auto* obj = v.getDynamicObject();
    if (!obj || !obj->hasProperty(id))
        throw project::ProjectError(
            ("missing required field: " + key).toStdString());
    return (int) v[id];
}
static juce::String require_string(const juce::var& v, const juce::String& key)
{
    const juce::Identifier id(key);
    auto* obj = v.getDynamicObject();
    if (!obj || !obj->hasProperty(id))
        throw project::ProjectError(
            ("missing required field: " + key).toStdString());
    auto x = v[id];
    if (!x.isString())
        throw project::ProjectError(
            ("field " + key + " must be a string").toStdString());
    return x.toString();
}

// Unique id-generator that doesn't collide with anything already in
// any of the doc's spec vectors. Used by menu_add helpers.
static juce::String uniqueId(const ProjectDocument& d,
                             const juce::String& prefix)
{
    for (int n = 1;; ++n)
    {
        juce::String candidate = prefix + juce::String(n);
        if (!idInUse(d, candidate)) return candidate;
    }
}

// Read a text editor field as int / float with a fallback when the
// field is empty or unparseable.
static int read_int(juce::AlertWindow& aw, const juce::String& field,
                     int dflt)
{
    auto t = aw.getTextEditorContents(field);
    if (t.isEmpty()) return dflt;
    return t.getIntValue();
}
static float read_float(juce::AlertWindow& aw, const juce::String& field,
                         float dflt)
{
    auto t = aw.getTextEditorContents(field);
    if (t.isEmpty()) return dflt;
    return t.getFloatValue();
}

//============================================================
// Per-kind entry builders
//
// One function per node kind, returning a fully-populated
// NodeKindEntry. The functions stay private to this translation
// unit; the registry vector is the public surface.
//============================================================

//---- input ----
NodeKindEntry makeInput()
{
    NodeKindEntry e;
    e.kind_string = "input";
    e.colour      = palette::kSource;
    e.count       = count_of  <&ProjectDocument::inputs>;
    e.id_at       = id_of     <&ProjectDocument::inputs>;
    e.erase_by_id = erase_of  <&ProjectDocument::inputs>;
    e.menu_label  = {};  // file chooser handled by canvas directly

    e.parse = [](const juce::var& n, const juce::String& id,
                 ProjectDocument& d, const juce::File& project_dir) {
        project::InputNodeSpec s;
        s.id       = id;
        s.channels = require_int(n, "channels");
        s.source   = project_dir.getChildFile(require_string(n, "source"));
        if (n.getDynamicObject()->hasProperty("resample"))
            s.resample = (bool) n["resample"];
        if (n.getDynamicObject()->hasProperty("resample_quality"))
            s.resample_quality = require_string(n, "resample_quality");
        // Checked at load, as the Python loader does, so a typo fails
        // whatever the input file's rate.
        if (project::resampleQualityFromName(s.resample_quality) < 0)
            throw project::ProjectError(
                ("input " + id + ": resample_quality must be one of "
                 "best, medium, fastest, got '" + s.resample_quality
                 + "'").toStdString());
        d.inputs.push_back(std::move(s));
    };
    e.serialize_all = [](const ProjectDocument& d,
                         NodeKindEntry::PushNodeFn& push) {
        for (const auto& n : d.inputs)
        {
            auto* o = new juce::DynamicObject();
            o->setProperty("channels", n.channels);
            o->setProperty("source",   n.source.getFullPathName());
            // Only emit when set, so default projects stay byte-identical
            // and back-compatible with readers that predate the flag.
            if (n.resample)
                o->setProperty("resample", true);
            if (n.resample_quality != "best")
                o->setProperty("resample_quality", n.resample_quality);
            push(o, "input", n.id);
        }
    };

    e.canvas_info = [](const ProjectDocument& d, int i) {
        const auto& s = d.inputs[(size_t) i];
        return CanvasNodeInfo{
            s.id + "\n(input, " + juce::String(s.channels) + "ch)",
            0, 1
        };
    };
    e.channels_for = [](const ProjectDocument& d, int i, bool) {
        return d.inputs[(size_t) i].channels;
    };

    e.dialog_title = [](const ProjectDocument&, int) {
        return juce::String("Input node");
    };
    e.dialog_emit = [](const ProjectDocument& d, int i,
                       juce::AlertWindow& aw) {
        const auto& s = d.inputs[(size_t) i];
        aw.addTextEditor("channels", juce::String(s.channels), "channels");
        aw.addTextEditor("source",   s.source.getFullPathName(), "source path");
        // AlertWindow has no checkbox; a two-item combo stands in.
        aw.addComboBox("resample", { "no", "yes" },
                       "resample to project rate if mismatched");
        aw.getComboBoxComponent("resample")
          ->setSelectedItemIndex(s.resample ? 1 : 0);
        aw.addComboBox("resample_quality", { "best", "medium", "fastest" },
                       "resample quality");
        aw.getComboBoxComponent("resample_quality")
          ->setSelectedItemIndex(
              juce::jmax(0, project::resampleQualityFromName(s.resample_quality)));
    };
    e.dialog_apply = [](ProjectDocument& d, int i, juce::AlertWindow& aw,
                        const juce::String& new_id,
                        NodeKindEntry::RenameFn& rename) {
        auto& s = d.inputs[(size_t) i];
        if (s.id != new_id) { rename(s.id, new_id); s.id = new_id; }
        s.channels = read_int(aw, "channels", s.channels);
        s.source   = juce::File(aw.getTextEditorContents("source"));
        s.resample = aw.getComboBoxComponent("resample")
                       ->getSelectedItemIndex() == 1;
        s.resample_quality = aw.getComboBoxComponent("resample_quality")
                               ->getText();
    };

    e.load_one = [](const ProjectDocument& d, int i,
                    minihost::PluginGraph& g,
                    std::unordered_map<std::string, MH_NodeId>& id_to_node,
                    LoadedProject&) {
        const auto& s = d.inputs[(size_t) i];
        id_to_node[s.id.toStdString()] = g.addInput(s.channels);
    };
    return e;
}

//---- plugin ----
NodeKindEntry makePlugin()
{
    NodeKindEntry e;
    e.kind_string = "plugin";
    e.colour      = palette::kPlugin;
    e.count       = count_of  <&ProjectDocument::plugins>;
    e.id_at       = id_of     <&ProjectDocument::plugins>;
    e.erase_by_id = erase_of  <&ProjectDocument::plugins>;
    e.menu_label  = {};   // canvas's addPluginNode launches a file chooser

    e.parse = [](const juce::var& n, const juce::String& id,
                 ProjectDocument& d, const juce::File& project_dir) {
        project::PluginNodeSpec s;
        s.id   = id;
        s.descriptor = prop_string(n, "descriptor", {});
        if (s.descriptor.isNotEmpty())
        {
            // Descriptor-based (e.g. AudioUnit): path is optional.
            const auto path = prop_string(n, "path", {});
            if (path.isNotEmpty())
                s.path = project_dir.getChildFile(path);
            s.display_name = prop_string(n, "name", {});
        }
        else
        {
            // Legacy / path-based (VST3, LV2): path is required. Relative
            // to the project file, as in Python; absolute stays absolute.
            s.path = project_dir.getChildFile(require_string(n, "path"));
        }
        s.state_b64 = prop_string(n, "state_b64", {});
        const juce::Identifier kReceivesMidi("receives_midi");
        if (n.getDynamicObject()->hasProperty(kReceivesMidi))
        {
            auto v = n[kReceivesMidi];
            if (v.isBool() || v.isInt() || v.isInt64())
                s.receives_midi = ((bool) v);
        }
        if (n.getDynamicObject()->hasProperty("bypass"))
        {
            if (!n["bypass"].isBool())
                throw project::ProjectError(
                    ("plugin " + id + ": field 'bypass' must be true or false").toStdString());
            s.bypass = (bool) n["bypass"];
        }
        // Cached probe from when the node was added; drives the canvas
        // ports. The loader re-derives the real values from the plugin.
        const auto probe = n["probe"];
        if (probe.isObject())
        {
            s.probed_in_channels  = prop_int(probe, "in_channels", -1);
            s.probed_out_channels = prop_int(probe, "out_channels", -1);
            s.accepts_midi        = (bool) probe["accepts_midi"];
            s.produces_midi       = (bool) probe["produces_midi"];
            s.probed_latency      = prop_int(probe, "latency", -1);
        }
        d.plugins.push_back(std::move(s));
    };
    e.serialize_all = [](const ProjectDocument& d,
                         NodeKindEntry::PushNodeFn& push) {
        for (const auto& n : d.plugins)
        {
            auto* o = new juce::DynamicObject();
            if (n.path != juce::File())
                o->setProperty("path", n.path.getFullPathName());
            if (n.descriptor.isNotEmpty())
                o->setProperty("descriptor", n.descriptor);
            if (n.display_name.isNotEmpty())
                o->setProperty("name", n.display_name);
            if (n.state_b64.isNotEmpty())
                o->setProperty("state_b64", n.state_b64);
            if (!n.receives_midi)
                o->setProperty("receives_midi", false);
            if (n.bypass)
                o->setProperty("bypass", true);
            if (n.probed_in_channels >= 0)
            {
                auto* probe = new juce::DynamicObject();
                probe->setProperty("in_channels",   n.probed_in_channels);
                probe->setProperty("out_channels",  n.probed_out_channels);
                probe->setProperty("accepts_midi",  n.accepts_midi);
                probe->setProperty("produces_midi", n.produces_midi);
                if (n.probed_latency >= 0)
                    probe->setProperty("latency", n.probed_latency);
                o->setProperty("probe", juce::var(probe));
            }
            push(o, "plugin", n.id);
        }
    };

    e.canvas_info = [](const ProjectDocument& d, int i) {
        const auto& s = d.plugins[(size_t) i];
        // Instruments (probed_in_channels == 0) have no audio input
        // port. -1 means unknown; assume effect (1 in port) until
        // re-probed.
        const int in_ports = (s.probed_in_channels == 0) ? 0 : 1;
        // MIDI port unless a probe showed the plugin takes no MIDI; an
        // unprobed plugin (older project files) gets one.
        const bool probed = s.probed_in_channels >= 0;
        // Prefer the file name for the label; AU nodes have no path, so fall
        // back to the stored plugin name.
        juce::String label = s.path.getFileNameWithoutExtension();
        if (label.isEmpty()) label = s.display_name;
        if (s.bypass) label = "bypassed: " + label;
        return CanvasNodeInfo{ s.id + "\n" + label, in_ports, 1,
                               !probed || s.accepts_midi };
    };
    e.channels_for = [](const ProjectDocument& d, int i, bool out) {
        const auto& s = d.plugins[(size_t) i];
        return out ? s.probed_out_channels : s.probed_in_channels;
    };

    e.dialog_title = [](const ProjectDocument&, int) {
        return juce::String("Plugin node (path read-only; delete + re-add to change)");
    };
    e.dialog_emit = [](const ProjectDocument& d, int i,
                       juce::AlertWindow& aw) {
        const auto& s = d.plugins[(size_t) i];
        const bool is_desc = s.descriptor.isNotEmpty();
        aw.addTextEditor("path",
                         is_desc ? (s.display_name + "  (AudioUnit)")
                                 : s.path.getFullPathName(),
                         is_desc ? "plugin (descriptor)" : "plugin path");
        aw.getTextEditor("path")->setReadOnly(true);
        aw.addTextEditor("state_b64_size",
                         juce::String((int) s.state_b64.length()),
                         "state_b64 length");
        aw.getTextEditor("state_b64_size")->setReadOnly(true);
        aw.addComboBox("bypass", { "off", "on" }, "bypass");
        aw.getComboBoxComponent("bypass")->setSelectedItemIndex(s.bypass ? 1 : 0);
        aw.addTextEditor("receives_midi", s.receives_midi ? "1" : "0",
                         "receives MIDI input (1/0; legacy)");
    };
    e.dialog_apply = [](ProjectDocument& d, int i, juce::AlertWindow& aw,
                        const juce::String& new_id,
                        NodeKindEntry::RenameFn& rename) {
        auto& s = d.plugins[(size_t) i];
        if (s.id != new_id) { rename(s.id, new_id); s.id = new_id; }
        s.receives_midi = read_int(aw, "receives_midi",
                                    s.receives_midi ? 1 : 0) != 0;
        s.bypass = aw.getComboBoxComponent("bypass")->getSelectedItemIndex() == 1;
    };

    // Plugin add happens after loadProject has already opened the
    // MH_Plugin* (so it can state-load + probe channels). load_one
    // attaches the already-opened plugin to the graph.
    e.load_one = [](const ProjectDocument& d, int i,
                    minihost::PluginGraph& g,
                    std::unordered_map<std::string, MH_NodeId>& id_to_node,
                    LoadedProject& lp) {
        const auto& s = d.plugins[(size_t) i];
        const auto node = g.addPlugin(lp.plugins[(size_t) i]);
        if (s.bypass) g.setNodeBypass(node, true);
        id_to_node[s.id.toStdString()] = node;
    };
    return e;
}

//---- mix ----
NodeKindEntry makeMix()
{
    NodeKindEntry e;
    e.kind_string = "mix";
    e.colour      = palette::kRouting;
    e.count       = count_of  <&ProjectDocument::mixes>;
    e.id_at       = id_of     <&ProjectDocument::mixes>;
    e.erase_by_id = erase_of  <&ProjectDocument::mixes>;
    e.menu_label  = "Add Mix (2 inputs, stereo)";

    e.parse = [](const juce::var& n, const juce::String& id,
                 ProjectDocument& d, const juce::File& project_dir) {
        (void) project_dir;
        project::MixNodeSpec s;
        s.id         = id;
        s.num_inputs = require_int(n, "num_inputs");
        s.channels   = require_int(n, "channels");
        s.gains.assign((size_t) s.num_inputs, 1.0f);
        const juce::Identifier kGains("gains");
        if (n.getDynamicObject()->hasProperty(kGains))
        {
            auto v = n[kGains];
            if (v.isArray())
            {
                const auto& arr = *v.getArray();
                if ((int) arr.size() != s.num_inputs)
                    throw project::ProjectError(
                        "gains length does not match num_inputs");
                for (int i = 0; i < s.num_inputs; ++i)
                    s.gains[(size_t) i] = (float) (double) arr[i];
            }
        }
        d.mixes.push_back(std::move(s));
    };
    e.serialize_all = [](const ProjectDocument& d,
                         NodeKindEntry::PushNodeFn& push) {
        for (const auto& n : d.mixes)
        {
            auto* o = new juce::DynamicObject();
            o->setProperty("num_inputs", n.num_inputs);
            o->setProperty("channels",   n.channels);
            juce::Array<juce::var> gains;
            for (float g : n.gains) gains.add((double) g);
            o->setProperty("gains", gains);
            push(o, "mix", n.id);
        }
    };

    e.canvas_info = [](const ProjectDocument& d, int i) {
        const auto& s = d.mixes[(size_t) i];
        return CanvasNodeInfo{
            s.id + "\n(mix " + juce::String(s.num_inputs)
              + " x " + juce::String(s.channels) + "ch)",
            s.num_inputs, 1
        };
    };
    e.channels_for = [](const ProjectDocument& d, int i, bool) {
        return d.mixes[(size_t) i].channels;
    };

    e.menu_add = [](ProjectDocument& d) {
        project::MixNodeSpec s;
        s.id         = uniqueId(d, "mix");
        s.num_inputs = 2;
        s.channels   = 2;
        s.gains.assign(2, 1.0f);
        d.mixes.push_back(std::move(s));
    };

    e.dialog_title = [](const ProjectDocument&, int) {
        return juce::String("Mix node");
    };
    e.dialog_emit = [](const ProjectDocument& d, int i,
                       juce::AlertWindow& aw) {
        const auto& s = d.mixes[(size_t) i];
        aw.addTextEditor("num_inputs", juce::String(s.num_inputs), "num_inputs");
        aw.addTextEditor("channels",   juce::String(s.channels),   "channels");
        juce::String gain_csv;
        for (size_t k = 0; k < s.gains.size(); ++k)
        {
            if (k) gain_csv += ",";
            gain_csv += juce::String(s.gains[k]);
        }
        aw.addTextEditor("gains", gain_csv, "gains (comma-separated)");
    };
    e.dialog_apply = [](ProjectDocument& d, int i, juce::AlertWindow& aw,
                        const juce::String& new_id,
                        NodeKindEntry::RenameFn& rename) {
        auto& s = d.mixes[(size_t) i];
        if (s.id != new_id) { rename(s.id, new_id); s.id = new_id; }
        const int new_n = std::max(1, read_int(aw, "num_inputs", s.num_inputs));
        s.channels      = std::max(1, read_int(aw, "channels",   s.channels));
        juce::StringArray gain_strs;
        gain_strs.addTokens(aw.getTextEditorContents("gains"), ",", "");
        std::vector<float> new_gains((size_t) new_n, 1.0f);
        for (int k = 0; k < std::min(new_n, gain_strs.size()); ++k)
            new_gains[(size_t) k] = gain_strs[k].trim().getFloatValue();
        s.gains = std::move(new_gains);
        if (new_n < s.num_inputs)
        {
            // Drop edges into removed mix input ports.
            const juce::String mix_id = s.id;
            d.edges.erase(std::remove_if(d.edges.begin(), d.edges.end(),
                [&](const project::EdgeSpec& e2) {
                    return e2.dst == mix_id && e2.dst_port >= new_n
                        && e2.kind == project::EdgeKind::Audio;
                }), d.edges.end());
        }
        s.num_inputs = new_n;
    };

    e.load_one = [](const ProjectDocument& d, int i,
                    minihost::PluginGraph& g,
                    std::unordered_map<std::string, MH_NodeId>& id_to_node,
                    LoadedProject&) {
        const auto& s = d.mixes[(size_t) i];
        auto nid = g.addMix(s.num_inputs, s.channels);
        for (int k = 0; k < s.num_inputs; ++k)
            g.setMixGain(nid, k, s.gains[(size_t) k]);
        id_to_node[s.id.toStdString()] = nid;
    };
    return e;
}

//---- output ----
NodeKindEntry makeOutput()
{
    NodeKindEntry e;
    e.kind_string = "output";
    e.colour      = palette::kSink;
    e.count       = count_of  <&ProjectDocument::outputs>;
    e.id_at       = id_of     <&ProjectDocument::outputs>;
    e.erase_by_id = erase_of  <&ProjectDocument::outputs>;
    e.menu_label  = {};  // file chooser

    e.parse = [](const juce::var& n, const juce::String& id,
                 ProjectDocument& d, const juce::File& project_dir) {
        project::OutputNodeSpec s;
        s.id        = id;
        s.channels  = require_int(n, "channels");
        s.sink      = project_dir.getChildFile(require_string(n, "sink"));
        s.bit_depth = prop_int(n, "bit_depth", 24);
        d.outputs.push_back(std::move(s));
    };
    e.serialize_all = [](const ProjectDocument& d,
                         NodeKindEntry::PushNodeFn& push) {
        for (const auto& n : d.outputs)
        {
            auto* o = new juce::DynamicObject();
            o->setProperty("channels",  n.channels);
            o->setProperty("sink",      n.sink.getFullPathName());
            o->setProperty("bit_depth", n.bit_depth);
            push(o, "output", n.id);
        }
    };

    e.canvas_info = [](const ProjectDocument& d, int i) {
        const auto& s = d.outputs[(size_t) i];
        return CanvasNodeInfo{
            s.id + "\n(output, " + juce::String(s.channels) + "ch)",
            1, 0
        };
    };
    e.channels_for = [](const ProjectDocument& d, int i, bool) {
        return d.outputs[(size_t) i].channels;
    };

    e.dialog_title = [](const ProjectDocument&, int) {
        return juce::String("Output node");
    };
    e.dialog_emit = [](const ProjectDocument& d, int i,
                       juce::AlertWindow& aw) {
        const auto& s = d.outputs[(size_t) i];
        aw.addTextEditor("channels",  juce::String(s.channels),  "channels");
        aw.addTextEditor("bit_depth", juce::String(s.bit_depth), "bit depth (16/24/32)");
        aw.addTextEditor("sink",      s.sink.getFullPathName(),  "sink path");
    };
    e.dialog_apply = [](ProjectDocument& d, int i, juce::AlertWindow& aw,
                        const juce::String& new_id,
                        NodeKindEntry::RenameFn& rename) {
        auto& s = d.outputs[(size_t) i];
        if (s.id != new_id) { rename(s.id, new_id); s.id = new_id; }
        s.channels  = read_int(aw, "channels",  s.channels);
        s.bit_depth = read_int(aw, "bit_depth", s.bit_depth);
        s.sink      = juce::File(aw.getTextEditorContents("sink"));
    };

    e.load_one = [](const ProjectDocument& d, int i,
                    minihost::PluginGraph& g,
                    std::unordered_map<std::string, MH_NodeId>& id_to_node,
                    LoadedProject&) {
        const auto& s = d.outputs[(size_t) i];
        id_to_node[s.id.toStdString()] = g.addOutput(s.channels);
    };
    return e;
}

//============================================================
// MIDI source kinds
//============================================================

NodeKindEntry makeMidiInput()
{
    NodeKindEntry e;
    e.kind_string = "midi_input";
    e.colour      = palette::kMidi;
    e.count       = count_of  <&ProjectDocument::midi_inputs>;
    e.id_at       = id_of     <&ProjectDocument::midi_inputs>;
    e.erase_by_id = erase_of  <&ProjectDocument::midi_inputs>;
    e.is_midi_source = true;
    e.menu_label  = "Add MIDI Input";

    e.parse = [](const juce::var& n, const juce::String& id,
                 ProjectDocument& d, const juce::File& project_dir) {
        project::MidiInputNodeSpec s;
        s.id        = id;
        s.port_name = prop_string(n, "port_name", {});
        const auto src = prop_string(n, "source", {});
        if (src.isNotEmpty())
            s.source = project_dir.getChildFile(src);  // absolute stays absolute
        d.midi_inputs.push_back(std::move(s));
    };
    e.serialize_all = [](const ProjectDocument& d,
                         NodeKindEntry::PushNodeFn& push) {
        for (const auto& n : d.midi_inputs)
        {
            auto* o = new juce::DynamicObject();
            if (n.port_name.isNotEmpty()) o->setProperty("port_name", n.port_name);
            if (n.source != juce::File())
                o->setProperty("source", n.source.getFullPathName());
            push(o, "midi_input", n.id);
        }
    };

    e.canvas_info = [](const ProjectDocument& d, int i) {
        const auto& s = d.midi_inputs[(size_t) i];
        return CanvasNodeInfo{
            s.id + "\n(midi in"
              + (s.port_name.isNotEmpty()
                  ? juce::String(", ") + s.port_name : juce::String())
              + ")",
            0, 1
        };
    };
    e.channels_for = [](const ProjectDocument&, int, bool){ return -1; };

    e.menu_add = [](ProjectDocument& d) {
        project::MidiInputNodeSpec s;
        s.id = uniqueId(d, "mi");
        d.midi_inputs.push_back(std::move(s));
    };
    e.dialog_title = [](const ProjectDocument&, int) {
        return juce::String("MIDI input node");
    };
    e.dialog_emit = [](const ProjectDocument& d, int i,
                       juce::AlertWindow& aw) {
        const auto& s = d.midi_inputs[(size_t) i];
        aw.addTextEditor("port_name", s.port_name,
                         "MIDI port name (empty = engine default)");
        aw.addTextEditor("source",
                         s.source != juce::File() ? s.source.getFullPathName()
                                                  : juce::String(),
                         ".mid file, played by render and transport (empty = device only)");
    };
    e.dialog_apply = [](ProjectDocument& d, int i, juce::AlertWindow& aw,
                        const juce::String& new_id,
                        NodeKindEntry::RenameFn& rename) {
        auto& s = d.midi_inputs[(size_t) i];
        if (s.id != new_id) { rename(s.id, new_id); s.id = new_id; }
        s.port_name = aw.getTextEditorContents("port_name").trim();
        const auto src = aw.getTextEditorContents("source").trim();
        s.source = src.isNotEmpty() ? juce::File(src) : juce::File();
    };

    e.load_one = [](const ProjectDocument& d, int i,
                    minihost::PluginGraph& g,
                    std::unordered_map<std::string, MH_NodeId>& id_to_node,
                    LoadedProject& lp) {
        const auto& s = d.midi_inputs[(size_t) i];
        const auto nid = g.addMidiInput();
        id_to_node[s.id.toStdString()] = nid;
        lp.midi_input_node_ids.push_back(nid);
        // File-sourced MIDI: read the .mid into sample-offset events, played
        // by renderProject and by LiveEngine from the transport position.
        if (s.source != juce::File())
        {
            LoadedProject::FileMidiInput fmi;
            fmi.id      = s.id;
            fmi.node_id = nid;
            if (! project::readMidiFileEvents(
                      s.source, (double) d.sample_rate, fmi.events, &fmi.sysex))
                throw std::runtime_error(
                    ("midi_input " + s.id + ": failed to read MIDI file "
                     + s.source.getFullPathName()).toStdString());
            lp.file_midi_inputs.push_back(std::move(fmi));
        }
    };
    return e;
}

NodeKindEntry makeMidiOutput()
{
    NodeKindEntry e;
    e.kind_string = "midi_output";
    e.colour      = palette::kMidi;
    e.count       = count_of  <&ProjectDocument::midi_outputs>;
    e.id_at       = id_of     <&ProjectDocument::midi_outputs>;
    e.erase_by_id = erase_of  <&ProjectDocument::midi_outputs>;
    e.is_midi_sink = true;
    e.menu_label   = "Add MIDI Output";

    e.parse = [](const juce::var& n, const juce::String& id,
                 ProjectDocument& d, const juce::File& project_dir) {
        project::MidiOutputNodeSpec s;
        s.id        = id;
        s.port_name = prop_string(n, "port_name", {});
        d.midi_outputs.push_back(std::move(s));
    };
    e.serialize_all = [](const ProjectDocument& d,
                         NodeKindEntry::PushNodeFn& push) {
        for (const auto& n : d.midi_outputs)
        {
            auto* o = new juce::DynamicObject();
            if (n.port_name.isNotEmpty()) o->setProperty("port_name", n.port_name);
            push(o, "midi_output", n.id);
        }
    };

    e.canvas_info = [](const ProjectDocument& d, int i) {
        const auto& s = d.midi_outputs[(size_t) i];
        return CanvasNodeInfo{
            s.id + "\n(midi out"
              + (s.port_name.isNotEmpty()
                  ? juce::String(", ") + s.port_name : juce::String())
              + ")",
            1, 0
        };
    };
    e.channels_for = [](const ProjectDocument&, int, bool){ return -1; };

    e.menu_add = [](ProjectDocument& d) {
        project::MidiOutputNodeSpec s;
        s.id = uniqueId(d, "mo");
        d.midi_outputs.push_back(std::move(s));
    };
    e.dialog_title = [](const ProjectDocument&, int) {
        return juce::String("MIDI output node");
    };
    e.dialog_emit = [](const ProjectDocument& d, int i,
                       juce::AlertWindow& aw) {
        const auto& s = d.midi_outputs[(size_t) i];
        aw.addTextEditor("port_name", s.port_name,
                         "MIDI port name (empty = no live sink)");
    };
    e.dialog_apply = [](ProjectDocument& d, int i, juce::AlertWindow& aw,
                        const juce::String& new_id,
                        NodeKindEntry::RenameFn& rename) {
        auto& s = d.midi_outputs[(size_t) i];
        if (s.id != new_id) { rename(s.id, new_id); s.id = new_id; }
        s.port_name = aw.getTextEditorContents("port_name").trim();
    };

    e.load_one = [](const ProjectDocument& d, int i,
                    minihost::PluginGraph& g,
                    std::unordered_map<std::string, MH_NodeId>& id_to_node,
                    LoadedProject& lp) {
        const auto& s = d.midi_outputs[(size_t) i];
        const auto nid = g.addMidiOutput();
        id_to_node[s.id.toStdString()] = nid;
        lp.midi_output_node_ids.push_back(nid);
    };
    return e;
}

//============================================================
// Device kinds (live audio device I/O)
//============================================================

NodeKindEntry makeDeviceOutput()
{
    NodeKindEntry e;
    e.kind_string = "device_output";
    e.colour      = palette::kSink;
    e.count       = count_of  <&ProjectDocument::device_outputs>;
    e.id_at       = id_of     <&ProjectDocument::device_outputs>;
    e.erase_by_id = erase_of  <&ProjectDocument::device_outputs>;
    e.menu_label  = "Add Device Output (speakers)";

    e.parse = [](const juce::var& n, const juce::String& id,
                 ProjectDocument& d, const juce::File& project_dir) {
        project::DeviceOutputNodeSpec s;
        s.id          = id;
        s.channels    = prop_int(n, "channels", 2);
        s.device_name = prop_string(n, "device_name", {});
        if (n.getDynamicObject()->hasProperty("protect"))
        {
            if (!n["protect"].isBool())
                throw project::ProjectError("protect must be true or false");
            s.protect = (bool) n["protect"];
        }
        d.device_outputs.push_back(std::move(s));
    };
    e.serialize_all = [](const ProjectDocument& d,
                         NodeKindEntry::PushNodeFn& push) {
        for (const auto& n : d.device_outputs)
        {
            auto* o = new juce::DynamicObject();
            o->setProperty("channels", n.channels);
            if (n.device_name.isNotEmpty())
                o->setProperty("device_name", n.device_name);
            // Written only when off, so files saved before it existed
            // round-trip unchanged.
            if (!n.protect)
                o->setProperty("protect", false);
            push(o, "device_output", n.id);
        }
    };

    e.canvas_info = [](const ProjectDocument& d, int i) {
        const auto& s = d.device_outputs[(size_t) i];
        return CanvasNodeInfo{
            s.id + "\n(speakers, " + juce::String(s.channels) + "ch"
              + (s.device_name.isNotEmpty()
                  ? juce::String(", ") + s.device_name : juce::String())
              + (s.protect ? juce::String() : juce::String(", unprotected"))
              + ")",
            1, 0
        };
    };
    e.channels_for = [](const ProjectDocument& d, int i, bool) {
        return d.device_outputs[(size_t) i].channels;
    };

    e.menu_add = [](ProjectDocument& d) {
        project::DeviceOutputNodeSpec s;
        s.id       = uniqueId(d, "speakers");
        s.channels = 2;
        d.device_outputs.push_back(std::move(s));
    };
    e.dialog_title = [](const ProjectDocument&, int) {
        return juce::String("Device output node (speakers)");
    };
    e.dialog_emit = [](const ProjectDocument& d, int i,
                       juce::AlertWindow& aw) {
        const auto& s = d.device_outputs[(size_t) i];
        aw.addTextEditor("channels",    juce::String(s.channels), "channels");
        aw.addTextEditor("device_name", s.device_name,
                         "device name (empty = engine default)");
        aw.addComboBox("protect", { "off", "on" },
                       "protect (mute NaN/inf, clip to +-1)");
        aw.getComboBoxComponent("protect")->setSelectedItemIndex(s.protect ? 1 : 0);
    };
    e.dialog_apply = [](ProjectDocument& d, int i, juce::AlertWindow& aw,
                        const juce::String& new_id,
                        NodeKindEntry::RenameFn& rename) {
        auto& s = d.device_outputs[(size_t) i];
        if (s.id != new_id) { rename(s.id, new_id); s.id = new_id; }
        s.channels    = std::max(1, read_int(aw, "channels", s.channels));
        s.device_name = aw.getTextEditorContents("device_name").trim();
        s.protect     = aw.getComboBoxComponent("protect")->getSelectedItemIndex() == 1;
    };

    e.load_one = [](const ProjectDocument& d, int i,
                    minihost::PluginGraph& g,
                    std::unordered_map<std::string, MH_NodeId>& id_to_node,
                    LoadedProject& lp) {
        const auto& s = d.device_outputs[(size_t) i];
        id_to_node[s.id.toStdString()] = g.addOutput(s.channels);
        lp.device_output_buffer_indices.push_back(
            (int) (d.outputs.size() + (size_t) i));
    };
    return e;
}

NodeKindEntry makeDeviceInput()
{
    NodeKindEntry e;
    e.kind_string = "device_input";
    e.colour      = palette::kSource;
    e.count       = count_of  <&ProjectDocument::device_inputs>;
    e.id_at       = id_of     <&ProjectDocument::device_inputs>;
    e.erase_by_id = erase_of  <&ProjectDocument::device_inputs>;
    e.menu_label  = "Add Device Input (mic/line-in)";

    e.parse = [](const juce::var& n, const juce::String& id,
                 ProjectDocument& d, const juce::File& project_dir) {
        project::DeviceInputNodeSpec s;
        s.id          = id;
        s.channels    = prop_int(n, "channels", 2);
        s.device_name = prop_string(n, "device_name", {});
        d.device_inputs.push_back(std::move(s));
    };
    e.serialize_all = [](const ProjectDocument& d,
                         NodeKindEntry::PushNodeFn& push) {
        for (const auto& n : d.device_inputs)
        {
            auto* o = new juce::DynamicObject();
            o->setProperty("channels", n.channels);
            if (n.device_name.isNotEmpty())
                o->setProperty("device_name", n.device_name);
            push(o, "device_input", n.id);
        }
    };

    e.canvas_info = [](const ProjectDocument& d, int i) {
        const auto& s = d.device_inputs[(size_t) i];
        return CanvasNodeInfo{
            s.id + "\n(mic/line, " + juce::String(s.channels) + "ch"
              + (s.device_name.isNotEmpty()
                  ? juce::String(", ") + s.device_name : juce::String())
              + ")",
            0, 1
        };
    };
    e.channels_for = [](const ProjectDocument& d, int i, bool) {
        return d.device_inputs[(size_t) i].channels;
    };

    e.menu_add = [](ProjectDocument& d) {
        project::DeviceInputNodeSpec s;
        s.id       = uniqueId(d, "mic");
        s.channels = 2;
        d.device_inputs.push_back(std::move(s));
    };
    e.dialog_title = [](const ProjectDocument&, int) {
        return juce::String("Device input node (mic/line-in)");
    };
    e.dialog_emit = [](const ProjectDocument& d, int i,
                       juce::AlertWindow& aw) {
        const auto& s = d.device_inputs[(size_t) i];
        aw.addTextEditor("channels",    juce::String(s.channels), "channels");
        aw.addTextEditor("device_name", s.device_name,
                         "device name (empty = engine default)");
    };
    e.dialog_apply = [](ProjectDocument& d, int i, juce::AlertWindow& aw,
                        const juce::String& new_id,
                        NodeKindEntry::RenameFn& rename) {
        auto& s = d.device_inputs[(size_t) i];
        if (s.id != new_id) { rename(s.id, new_id); s.id = new_id; }
        s.channels    = std::max(1, read_int(aw, "channels", s.channels));
        s.device_name = aw.getTextEditorContents("device_name").trim();
    };

    e.load_one = [](const ProjectDocument& d, int i,
                    minihost::PluginGraph& g,
                    std::unordered_map<std::string, MH_NodeId>& id_to_node,
                    LoadedProject& lp) {
        const auto& s = d.device_inputs[(size_t) i];
        id_to_node[s.id.toStdString()] = g.addInput(s.channels);
        lp.device_input_buffer_indices.push_back(
            (int) (d.inputs.size() + (size_t) i));
    };
    return e;
}

//---- meter ----
NodeKindEntry makeMeter()
{
    NodeKindEntry e;
    e.kind_string = "meter";
    e.colour      = palette::kMonitor;
    e.count       = count_of  <&ProjectDocument::meters>;
    e.id_at       = id_of     <&ProjectDocument::meters>;
    e.erase_by_id = erase_of  <&ProjectDocument::meters>;
    e.menu_label  = "Add Meter";

    e.parse = [](const juce::var& n, const juce::String& id,
                 ProjectDocument& d, const juce::File& project_dir) {
        project::MeterNodeSpec s;
        s.id       = id;
        s.channels = prop_int(n, "channels", 2);
        d.meters.push_back(std::move(s));
    };
    e.serialize_all = [](const ProjectDocument& d,
                         NodeKindEntry::PushNodeFn& push) {
        for (const auto& n : d.meters) {
            auto* o = new juce::DynamicObject();
            o->setProperty("channels", n.channels);
            push(o, "meter", n.id);
        }
    };

    e.canvas_info = [](const ProjectDocument& d, int i) {
        const auto& s = d.meters[(size_t) i];
        return CanvasNodeInfo{
            s.id + "\n(meter, " + juce::String(s.channels) + "ch)",
            1, 0
        };
    };
    e.channels_for = [](const ProjectDocument& d, int i, bool) {
        return d.meters[(size_t) i].channels;
    };

    e.menu_add = [](ProjectDocument& d) {
        project::MeterNodeSpec s;
        s.id = uniqueId(d, "meter");
        s.channels = 2;
        d.meters.push_back(std::move(s));
    };
    e.dialog_title = [](const ProjectDocument&, int) {
        return juce::String("Meter node (visual peak)");
    };
    e.dialog_emit = [](const ProjectDocument& d, int i,
                       juce::AlertWindow& aw) {
        const auto& s = d.meters[(size_t) i];
        aw.addTextEditor("channels", juce::String(s.channels), "channels");
    };
    e.dialog_apply = [](ProjectDocument& d, int i, juce::AlertWindow& aw,
                        const juce::String& new_id,
                        NodeKindEntry::RenameFn& rename) {
        auto& s = d.meters[(size_t) i];
        if (s.id != new_id) { rename(s.id, new_id); s.id = new_id; }
        s.channels = std::max(1, read_int(aw, "channels", s.channels));
    };

    e.load_one = [](const ProjectDocument& d, int i,
                    minihost::PluginGraph& g,
                    std::unordered_map<std::string, MH_NodeId>& id_to_node,
                    LoadedProject& lp) {
        const auto& s = d.meters[(size_t) i];
        id_to_node[s.id.toStdString()] = g.addOutput(s.channels);
        lp.meter_buffer_indices.push_back(
            (int) (d.outputs.size() + d.device_outputs.size() + (size_t) i));
        lp.meter_states.push_back(
            std::make_unique<LoadedProject::MeterState>(s.channels));
    };
    return e;
}

NodeKindEntry makeScope()
{
    NodeKindEntry e;
    e.kind_string = "scope";
    e.colour      = palette::kMonitor;
    e.visual_size = { 320.0f, 180.0f };
    e.count       = count_of  <&ProjectDocument::scopes>;
    e.id_at       = id_of     <&ProjectDocument::scopes>;
    e.erase_by_id = erase_of  <&ProjectDocument::scopes>;
    e.menu_label  = "Add Scope";

    e.parse = [](const juce::var& n, const juce::String& id,
                 ProjectDocument& d, const juce::File&) {
        project::ScopeNodeSpec s;
        s.id        = id;
        s.channels  = prop_int   (n, "channels",  s.channels);
        s.window_ms = prop_double(n, "window_ms", s.window_ms);
        if (!(std::isfinite(s.window_ms) && s.window_ms > 0.0))
            throw project::ProjectError("window_ms must be a number > 0");
        d.scopes.push_back(std::move(s));
    };
    e.serialize_all = [](const ProjectDocument& d,
                         NodeKindEntry::PushNodeFn& push) {
        for (const auto& n : d.scopes) {
            auto* o = new juce::DynamicObject();
            o->setProperty("channels",  n.channels);
            o->setProperty("window_ms", n.window_ms);
            push(o, "scope", n.id);
        }
    };

    e.canvas_info = [](const ProjectDocument& d, int i) {
        const auto& s = d.scopes[(size_t) i];
        return CanvasNodeInfo{
            s.id + "\n(scope " + juce::String(s.window_ms, 0) + " ms, "
              + juce::String(s.channels) + "ch)",
            1, 0
        };
    };
    e.channels_for = [](const ProjectDocument& d, int i, bool) {
        return d.scopes[(size_t) i].channels;
    };

    e.menu_add = [](ProjectDocument& d) {
        project::ScopeNodeSpec s;
        s.id = uniqueId(d, "scope");
        d.scopes.push_back(std::move(s));
    };
    e.dialog_title = [](const ProjectDocument&, int) {
        return juce::String("Scope (live waveform)");
    };
    e.dialog_emit = [](const ProjectDocument& d, int i,
                       juce::AlertWindow& aw) {
        const auto& s = d.scopes[(size_t) i];
        aw.addTextEditor("channels",  juce::String(s.channels),  "channels");
        aw.addTextEditor("window_ms", juce::String(s.window_ms), "time shown (ms)");
    };
    e.dialog_apply = [](ProjectDocument& d, int i, juce::AlertWindow& aw,
                        const juce::String& new_id,
                        NodeKindEntry::RenameFn& rename) {
        auto& s = d.scopes[(size_t) i];
        if (s.id != new_id) { rename(s.id, new_id); s.id = new_id; }
        s.channels = std::max(1, read_int(aw, "channels", s.channels));
        const double w = aw.getTextEditorContents("window_ms").getDoubleValue();
        if (std::isfinite(w) && w > 0.0) s.window_ms = w;
    };

    e.load_one = [](const ProjectDocument& d, int i,
                    minihost::PluginGraph& g,
                    std::unordered_map<std::string, MH_NodeId>& id_to_node,
                    LoadedProject& lp) {
        const auto& s = d.scopes[(size_t) i];
        id_to_node[s.id.toStdString()] = g.addOutput(s.channels);
        lp.scope_buffer_indices.push_back((int) (d.outputs.size()
            + d.device_outputs.size() + d.meters.size() + (size_t) i));
        const int bin = (int) std::lround(s.window_ms * 0.001 * d.sample_rate / 128.0);
        lp.scope_states.push_back(
            std::make_unique<LoadedProject::ScopeState>(s.channels, bin));
    };
    return e;
}

NodeKindEntry makeMidiMonitor()
{
    NodeKindEntry e;
    e.kind_string = "midi_monitor";
    e.colour      = palette::kMonitor;
    e.count       = count_of  <&ProjectDocument::midi_monitors>;
    e.id_at       = id_of     <&ProjectDocument::midi_monitors>;
    e.erase_by_id = erase_of  <&ProjectDocument::midi_monitors>;
    e.is_midi_sink = true;
    e.menu_label  = "Add MIDI Monitor";

    e.parse = [](const juce::var&, const juce::String& id,
                 ProjectDocument& d, const juce::File&) {
        project::MidiMonitorNodeSpec s;
        s.id = id;
        d.midi_monitors.push_back(std::move(s));
    };
    e.serialize_all = [](const ProjectDocument& d,
                         NodeKindEntry::PushNodeFn& push) {
        for (const auto& n : d.midi_monitors)
            push(new juce::DynamicObject(), "midi_monitor", n.id);
    };

    e.canvas_info = [](const ProjectDocument& d, int i) {
        return CanvasNodeInfo{ d.midi_monitors[(size_t) i].id + "\n(midi monitor)", 1, 0 };
    };
    e.channels_for = [](const ProjectDocument&, int, bool){ return -1; };

    e.menu_add = [](ProjectDocument& d) {
        project::MidiMonitorNodeSpec s;
        s.id = uniqueId(d, "monitor");
        d.midi_monitors.push_back(std::move(s));
    };
    e.dialog_title = [](const ProjectDocument&, int) {
        return juce::String("MIDI monitor (live event list)");
    };
    e.dialog_emit = [](const ProjectDocument&, int, juce::AlertWindow&) {};
    e.dialog_apply = [](ProjectDocument& d, int i, juce::AlertWindow&,
                        const juce::String& new_id,
                        NodeKindEntry::RenameFn& rename) {
        auto& s = d.midi_monitors[(size_t) i];
        if (s.id != new_id) { rename(s.id, new_id); s.id = new_id; }
    };

    e.load_one = [](const ProjectDocument& d, int i,
                    minihost::PluginGraph& g,
                    std::unordered_map<std::string, MH_NodeId>& id_to_node,
                    LoadedProject& lp) {
        const auto& s = d.midi_monitors[(size_t) i];
        const auto nid = g.addMidiOutput();
        id_to_node[s.id.toStdString()] = nid;
        lp.monitor_node_ids.push_back(nid);
        lp.monitor_states.push_back(std::make_unique<LoadedProject::MonitorState>());
    };
    return e;
}

//============================================================
// Routing kinds: gain, bus, pick_channel, merge_channels
//============================================================

NodeKindEntry makeGain()
{
    NodeKindEntry e;
    e.kind_string = "gain";
    e.colour      = palette::kRouting;
    e.count       = count_of  <&ProjectDocument::gains>;
    e.id_at       = id_of     <&ProjectDocument::gains>;
    e.erase_by_id = erase_of  <&ProjectDocument::gains>;
    e.menu_label  = "Add Gain (stereo)";

    e.parse = [](const juce::var& n, const juce::String& id,
                 ProjectDocument& d, const juce::File& project_dir) {
        project::GainNodeSpec s;
        s.id       = id;
        s.channels = prop_int   (n, "channels", 2);
        s.gain     = (float) prop_double(n, "gain", 1.0);
        d.gains.push_back(std::move(s));
    };
    e.serialize_all = [](const ProjectDocument& d,
                         NodeKindEntry::PushNodeFn& push) {
        for (const auto& n : d.gains) {
            auto* o = new juce::DynamicObject();
            o->setProperty("channels", n.channels);
            o->setProperty("gain",     (double) n.gain);
            push(o, "gain", n.id);
        }
    };

    e.canvas_info = [](const ProjectDocument& d, int i) {
        const auto& s = d.gains[(size_t) i];
        return CanvasNodeInfo{
            s.id + "\n(gain " + juce::String(s.gain, 2)
              + ", " + juce::String(s.channels) + "ch)",
            1, 1
        };
    };
    e.channels_for = [](const ProjectDocument& d, int i, bool) {
        return d.gains[(size_t) i].channels;
    };

    e.menu_add = [](ProjectDocument& d) {
        project::GainNodeSpec s;
        s.id = uniqueId(d, "gain");
        s.channels = 2; s.gain = 1.0f;
        d.gains.push_back(std::move(s));
    };
    e.dialog_title = [](const ProjectDocument&, int) {
        return juce::String("Gain node (fader)");
    };
    e.dialog_emit = [](const ProjectDocument& d, int i,
                       juce::AlertWindow& aw) {
        const auto& s = d.gains[(size_t) i];
        aw.addTextEditor("channels", juce::String(s.channels), "channels");
        aw.addTextEditor("gain",     juce::String(s.gain, 4),  "linear gain (1.0 = unity)");
    };
    e.dialog_apply = [](ProjectDocument& d, int i, juce::AlertWindow& aw,
                        const juce::String& new_id,
                        NodeKindEntry::RenameFn& rename) {
        auto& s = d.gains[(size_t) i];
        if (s.id != new_id) { rename(s.id, new_id); s.id = new_id; }
        s.channels = std::max(1, read_int  (aw, "channels", s.channels));
        s.gain     =           read_float(aw, "gain",     s.gain);
    };

    e.load_one = [](const ProjectDocument& d, int i,
                    minihost::PluginGraph& g,
                    std::unordered_map<std::string, MH_NodeId>& id_to_node,
                    LoadedProject&) {
        const auto& s = d.gains[(size_t) i];
        auto nid = g.addMix(1, s.channels);
        g.setMixGain(nid, 0, s.gain);
        id_to_node[s.id.toStdString()] = nid;
    };
    return e;
}

NodeKindEntry makeBus()
{
    NodeKindEntry e;
    e.kind_string = "bus";
    e.colour      = palette::kRouting;
    e.count       = count_of  <&ProjectDocument::buses>;
    e.id_at       = id_of     <&ProjectDocument::buses>;
    e.erase_by_id = erase_of  <&ProjectDocument::buses>;
    e.menu_label  = "Add Bus (stereo)";

    e.parse = [](const juce::var& n, const juce::String& id,
                 ProjectDocument& d, const juce::File& project_dir) {
        project::BusNodeSpec s;
        s.id       = id;
        s.channels = prop_int(n, "channels", 2);
        d.buses.push_back(std::move(s));
    };
    e.serialize_all = [](const ProjectDocument& d,
                         NodeKindEntry::PushNodeFn& push) {
        for (const auto& n : d.buses) {
            auto* o = new juce::DynamicObject();
            o->setProperty("channels", n.channels);
            push(o, "bus", n.id);
        }
    };

    e.canvas_info = [](const ProjectDocument& d, int i) {
        const auto& s = d.buses[(size_t) i];
        return CanvasNodeInfo{
            s.id + "\n(bus, " + juce::String(s.channels) + "ch)",
            1, 1
        };
    };
    e.channels_for = [](const ProjectDocument& d, int i, bool) {
        return d.buses[(size_t) i].channels;
    };

    e.menu_add = [](ProjectDocument& d) {
        project::BusNodeSpec s;
        s.id = uniqueId(d, "bus");
        s.channels = 2;
        d.buses.push_back(std::move(s));
    };
    e.dialog_title = [](const ProjectDocument&, int) {
        return juce::String("Bus node (labeled passthrough)");
    };
    e.dialog_emit = [](const ProjectDocument& d, int i,
                       juce::AlertWindow& aw) {
        const auto& s = d.buses[(size_t) i];
        aw.addTextEditor("channels", juce::String(s.channels), "channels");
    };
    e.dialog_apply = [](ProjectDocument& d, int i, juce::AlertWindow& aw,
                        const juce::String& new_id,
                        NodeKindEntry::RenameFn& rename) {
        auto& s = d.buses[(size_t) i];
        if (s.id != new_id) { rename(s.id, new_id); s.id = new_id; }
        s.channels = std::max(1, read_int(aw, "channels", s.channels));
    };

    e.load_one = [](const ProjectDocument& d, int i,
                    minihost::PluginGraph& g,
                    std::unordered_map<std::string, MH_NodeId>& id_to_node,
                    LoadedProject&) {
        const auto& s = d.buses[(size_t) i];
        id_to_node[s.id.toStdString()] = g.addMix(1, s.channels);
    };
    return e;
}

// Chain inlets and outlets (docs/dev/chains.md). One outside a chain is
// rejected when the project loads (loadProject), not when it parses, so a
// file with one still opens for editing. One with no cable in loads with
// no inputs: it passes silence.
int portInputs(const ProjectDocument& d, const juce::String& id)
{
    return std::any_of(d.edges.begin(), d.edges.end(),
                       [&](const project::EdgeSpec& e) { return e.dst == id; }) ? 1 : 0;
}

template <auto VecPtr>
NodeKindEntry makeAudioPort(const char* kind, bool in)
{
    NodeKindEntry e;
    e.kind_string = kind;
    e.colour      = palette::kRouting;
    e.count       = count_of  <VecPtr>;
    e.id_at       = id_of     <VecPtr>;
    e.erase_by_id = erase_of  <VecPtr>;

    e.parse = [](const juce::var& n, const juce::String& id,
                 ProjectDocument& d, const juce::File&) {
        (d.*VecPtr).push_back({ id, prop_int(n, "channels", 2) });
    };
    e.serialize_all = [kind](const ProjectDocument& d, NodeKindEntry::PushNodeFn& push) {
        for (const auto& n : d.*VecPtr) {
            auto* o = new juce::DynamicObject();
            o->setProperty("channels", n.channels);
            push(o, kind, n.id);
        }
    };
    e.canvas_info = [in](const ProjectDocument& d, int i) {
        const auto& s = (d.*VecPtr)[(size_t) i];
        return CanvasNodeInfo{ s.id + "\n(audio " + (in ? "inlet" : "outlet") + ", "
                                   + juce::String(s.channels) + "ch)", 1, 1 };
    };
    e.channels_for = [](const ProjectDocument& d, int i, bool) {
        return (d.*VecPtr)[(size_t) i].channels;
    };
    e.dialog_title = [in](const ProjectDocument&, int) {
        return juce::String(in ? "Audio inlet" : "Audio outlet");
    };
    e.dialog_emit = [](const ProjectDocument& d, int i, juce::AlertWindow& aw) {
        aw.addTextEditor("channels", juce::String((d.*VecPtr)[(size_t) i].channels), "channels");
    };
    e.dialog_apply = [](ProjectDocument& d, int i, juce::AlertWindow& aw,
                        const juce::String& new_id, NodeKindEntry::RenameFn& rename) {
        auto& s = (d.*VecPtr)[(size_t) i];
        if (s.id != new_id) { rename(s.id, new_id); s.id = new_id; }
        s.channels = std::max(1, read_int(aw, "channels", s.channels));
    };
    e.load_one = [](const ProjectDocument& d, int i, minihost::PluginGraph& g,
                    std::unordered_map<std::string, MH_NodeId>& id_to_node, LoadedProject&) {
        const auto& s = (d.*VecPtr)[(size_t) i];
        id_to_node[s.id.toStdString()] = g.addMix(portInputs(d, s.id), s.channels);
    };
    return e;
}

template <auto VecPtr>
NodeKindEntry makeMidiPort(const char* kind, bool in)
{
    NodeKindEntry e;
    e.kind_string = kind;
    e.colour      = palette::kMidi;
    e.count       = count_of  <VecPtr>;
    e.id_at       = id_of     <VecPtr>;
    e.erase_by_id = erase_of  <VecPtr>;
    e.is_midi_source = true;
    e.is_midi_sink   = true;

    e.parse = [](const juce::var&, const juce::String& id,
                 ProjectDocument& d, const juce::File&) {
        (d.*VecPtr).push_back({ id });
    };
    e.serialize_all = [kind](const ProjectDocument& d, NodeKindEntry::PushNodeFn& push) {
        for (const auto& n : d.*VecPtr) push(new juce::DynamicObject(), kind, n.id);
    };
    e.canvas_info = [in](const ProjectDocument& d, int i) {
        return CanvasNodeInfo{ (d.*VecPtr)[(size_t) i].id + "\n(MIDI " + (in ? "inlet" : "outlet") + ")", 1, 1 };
    };
    e.channels_for = [](const ProjectDocument&, int, bool) { return -1; };
    e.dialog_title = [in](const ProjectDocument&, int) {
        return juce::String(in ? "MIDI inlet" : "MIDI outlet");
    };
    e.dialog_emit = [](const ProjectDocument&, int, juce::AlertWindow&) {};
    e.dialog_apply = [](ProjectDocument& d, int i, juce::AlertWindow&,
                        const juce::String& new_id, NodeKindEntry::RenameFn& rename) {
        auto& s = (d.*VecPtr)[(size_t) i];
        if (s.id != new_id) { rename(s.id, new_id); s.id = new_id; }
    };
    e.load_one = [kind](const ProjectDocument& d, int i, minihost::PluginGraph& g,
                        std::unordered_map<std::string, MH_NodeId>& id_to_node, LoadedProject&) {
        const auto& s = (d.*VecPtr)[(size_t) i];
        char err[256] = {0};
        auto nid = mh_graph_add_midi_merge(g.handle(), portInputs(d, s.id), err, sizeof(err));
        if (nid < 0)
            throw project::ProjectError((juce::String(kind) + " " + s.id + ": "
                + juce::String(static_cast<const char*>(err))).toStdString());
        id_to_node[s.id.toStdString()] = nid;
    };
    return e;
}

NodeKindEntry makePickChannel()
{
    NodeKindEntry e;
    e.kind_string = "pick_channel";
    e.colour      = palette::kRouting;
    e.count       = count_of  <&ProjectDocument::pick_channels>;
    e.id_at       = id_of     <&ProjectDocument::pick_channels>;
    e.erase_by_id = erase_of  <&ProjectDocument::pick_channels>;
    e.menu_label  = {};  // exposed via "Add Channel Split (stereo)" elsewhere

    e.parse = [](const juce::var& n, const juce::String& id,
                 ProjectDocument& d, const juce::File& project_dir) {
        project::PickChannelNodeSpec s;
        s.id            = id;
        s.in_channels   = prop_int(n, "in_channels",   2);
        s.channel_index = prop_int(n, "channel_index", 0);
        d.pick_channels.push_back(std::move(s));
    };
    e.serialize_all = [](const ProjectDocument& d,
                         NodeKindEntry::PushNodeFn& push) {
        for (const auto& n : d.pick_channels) {
            auto* o = new juce::DynamicObject();
            o->setProperty("in_channels",   n.in_channels);
            o->setProperty("channel_index", n.channel_index);
            push(o, "pick_channel", n.id);
        }
    };

    e.canvas_info = [](const ProjectDocument& d, int i) {
        const auto& s = d.pick_channels[(size_t) i];
        return CanvasNodeInfo{
            s.id + "\n(pick ch " + juce::String(s.channel_index)
              + "/" + juce::String(s.in_channels) + ")",
            1, 1
        };
    };
    e.channels_for = [](const ProjectDocument& d, int i, bool out) {
        const auto& s = d.pick_channels[(size_t) i];
        return out ? 1 : s.in_channels;
    };

    e.dialog_title = [](const ProjectDocument&, int) {
        return juce::String("Pick channel node");
    };
    e.dialog_emit = [](const ProjectDocument& d, int i,
                       juce::AlertWindow& aw) {
        const auto& s = d.pick_channels[(size_t) i];
        aw.addTextEditor("in_channels",   juce::String(s.in_channels),   "input channel count");
        aw.addTextEditor("channel_index", juce::String(s.channel_index), "0-based channel to extract");
    };
    e.dialog_apply = [](ProjectDocument& d, int i, juce::AlertWindow& aw,
                        const juce::String& new_id,
                        NodeKindEntry::RenameFn& rename) {
        auto& s = d.pick_channels[(size_t) i];
        if (s.id != new_id) { rename(s.id, new_id); s.id = new_id; }
        s.in_channels   = std::max(1, read_int(aw, "in_channels", s.in_channels));
        s.channel_index = std::max(0, std::min(s.in_channels - 1,
                                    read_int(aw, "channel_index", s.channel_index)));
    };

    e.load_one = [](const ProjectDocument& d, int i,
                    minihost::PluginGraph& g,
                    std::unordered_map<std::string, MH_NodeId>& id_to_node,
                    LoadedProject&) {
        const auto& s = d.pick_channels[(size_t) i];
        char err[256] = {0};
        auto nid = mh_graph_add_pick_channel(
            g.handle(), s.in_channels, s.channel_index, err, sizeof(err));
        if (nid < 0)
            throw project::ProjectError(("pick_channel " + s.id + ": "
                + juce::String(static_cast<const char*>(err))).toStdString());
        id_to_node[s.id.toStdString()] = nid;
    };
    return e;
}

NodeKindEntry makeMergeChannels()
{
    NodeKindEntry e;
    e.kind_string = "merge_channels";
    e.colour      = palette::kRouting;
    e.count       = count_of  <&ProjectDocument::merge_channels>;
    e.id_at       = id_of     <&ProjectDocument::merge_channels>;
    e.erase_by_id = erase_of  <&ProjectDocument::merge_channels>;
    e.menu_label  = "Add Channel Merge (2 mono -> stereo)";

    e.parse = [](const juce::var& n, const juce::String& id,
                 ProjectDocument& d, const juce::File& project_dir) {
        project::MergeChannelsNodeSpec s;
        s.id           = id;
        s.out_channels = prop_int(n, "out_channels", 2);
        d.merge_channels.push_back(std::move(s));
    };
    e.serialize_all = [](const ProjectDocument& d,
                         NodeKindEntry::PushNodeFn& push) {
        for (const auto& n : d.merge_channels) {
            auto* o = new juce::DynamicObject();
            o->setProperty("out_channels", n.out_channels);
            push(o, "merge_channels", n.id);
        }
    };

    e.canvas_info = [](const ProjectDocument& d, int i) {
        const auto& s = d.merge_channels[(size_t) i];
        return CanvasNodeInfo{
            s.id + "\n(merge -> " + juce::String(s.out_channels) + "ch)",
            s.out_channels, 1
        };
    };
    e.channels_for = [](const ProjectDocument& d, int i, bool out) {
        const auto& s = d.merge_channels[(size_t) i];
        return out ? s.out_channels : 1;
    };

    e.menu_add = [](ProjectDocument& d) {
        project::MergeChannelsNodeSpec s;
        s.id = uniqueId(d, "merge");
        s.out_channels = 2;
        d.merge_channels.push_back(std::move(s));
    };
    e.dialog_title = [](const ProjectDocument&, int) {
        return juce::String("Merge channels node");
    };
    e.dialog_emit = [](const ProjectDocument& d, int i,
                       juce::AlertWindow& aw) {
        const auto& s = d.merge_channels[(size_t) i];
        aw.addTextEditor("out_channels", juce::String(s.out_channels),
                         "output channel count (number of input ports)");
    };
    e.dialog_apply = [](ProjectDocument& d, int i, juce::AlertWindow& aw,
                        const juce::String& new_id,
                        NodeKindEntry::RenameFn& rename) {
        auto& s = d.merge_channels[(size_t) i];
        if (s.id != new_id) { rename(s.id, new_id); s.id = new_id; }
        s.out_channels = std::max(1, read_int(aw, "out_channels", s.out_channels));
    };

    e.load_one = [](const ProjectDocument& d, int i,
                    minihost::PluginGraph& g,
                    std::unordered_map<std::string, MH_NodeId>& id_to_node,
                    LoadedProject&) {
        const auto& s = d.merge_channels[(size_t) i];
        char err[256] = {0};
        auto nid = mh_graph_add_merge_channels(
            g.handle(), s.out_channels, err, sizeof(err));
        if (nid < 0)
            throw project::ProjectError(("merge_channels " + s.id + ": "
                + juce::String(static_cast<const char*>(err))).toStdString());
        id_to_node[s.id.toStdString()] = nid;
    };
    return e;
}

//============================================================
// delay, test_signal (docs/dev/new_nodes.md)
//============================================================

static double read_double(juce::AlertWindow& aw, const juce::String& field,
                          double dflt)
{
    auto t = aw.getTextEditorContents(field);
    if (t.isEmpty()) return dflt;
    return t.getDoubleValue();
}

NodeKindEntry makeDelay()
{
    NodeKindEntry e;
    e.kind_string = "delay";
    e.colour      = palette::kRouting;
    e.count       = count_of  <&ProjectDocument::delays>;
    e.id_at       = id_of     <&ProjectDocument::delays>;
    e.erase_by_id = erase_of  <&ProjectDocument::delays>;
    e.menu_label  = "Add Delay";

    e.parse = [](const juce::var& n, const juce::String& id,
                 ProjectDocument& d, const juce::File&) {
        project::DelayNodeSpec s;
        s.id       = id;
        s.channels = prop_int(n, "channels", 2);
        s.samples  = require_int(n, "samples");
        d.delays.push_back(std::move(s));
    };
    e.serialize_all = [](const ProjectDocument& d,
                         NodeKindEntry::PushNodeFn& push) {
        for (const auto& n : d.delays) {
            auto* o = new juce::DynamicObject();
            o->setProperty("channels", n.channels);
            o->setProperty("samples",  n.samples);
            push(o, "delay", n.id);
        }
    };

    e.canvas_info = [](const ProjectDocument& d, int i) {
        const auto& s = d.delays[(size_t) i];
        const juce::String len = d.sample_rate > 0
            ? juce::String(1000.0 * s.samples / d.sample_rate, 1) + " ms"
            : juce::String(s.samples) + " smp";
        return CanvasNodeInfo{
            s.id + "\n(delay " + len + ", " + juce::String(s.channels) + "ch)",
            1, 1
        };
    };
    e.channels_for = [](const ProjectDocument& d, int i, bool) {
        return d.delays[(size_t) i].channels;
    };

    e.menu_add = [](ProjectDocument& d) {
        project::DelayNodeSpec s;
        s.id = uniqueId(d, "delay");
        // A quarter second, and never shorter than a block, so it can
        // close a feedback loop.
        s.samples = std::max(d.block_size, d.sample_rate / 4);
        d.delays.push_back(std::move(s));
    };
    e.dialog_title = [](const ProjectDocument&, int) {
        return juce::String("Delay node");
    };
    e.dialog_emit = [](const ProjectDocument& d, int i,
                       juce::AlertWindow& aw) {
        const auto& s = d.delays[(size_t) i];
        aw.addTextEditor("channels", juce::String(s.channels), "channels");
        aw.addTextEditor("samples",  juce::String(s.samples),
                         "delay in samples (a feedback loop needs >= "
                         + juce::String(d.block_size) + ")");
    };
    e.dialog_apply = [](ProjectDocument& d, int i, juce::AlertWindow& aw,
                        const juce::String& new_id,
                        NodeKindEntry::RenameFn& rename) {
        auto& s = d.delays[(size_t) i];
        if (s.id != new_id) { rename(s.id, new_id); s.id = new_id; }
        s.channels = std::max(1, read_int(aw, "channels", s.channels));
        s.samples  = std::max(0, std::min(MH_GRAPH_MAX_DELAY_SAMPLES,
                                          read_int(aw, "samples", s.samples)));
    };

    e.load_one = [](const ProjectDocument& d, int i,
                    minihost::PluginGraph& g,
                    std::unordered_map<std::string, MH_NodeId>& id_to_node,
                    LoadedProject&) {
        const auto& s = d.delays[(size_t) i];
        char err[256] = {0};
        auto nid = mh_graph_add_delay(g.handle(), s.channels, s.samples,
                                      err, sizeof(err));
        if (nid < 0)
            throw project::ProjectError(("delay " + s.id + ": "
                + juce::String(static_cast<const char*>(err))).toStdString());
        id_to_node[s.id.toStdString()] = nid;
    };
    return e;
}

const juce::StringArray kSignalTypes { "sine", "noise", "sweep", "impulse" };

NodeKindEntry makeTestSignal()
{
    NodeKindEntry e;
    e.kind_string = "test_signal";
    e.colour      = palette::kSource;
    e.count       = count_of  <&ProjectDocument::test_signals>;
    e.id_at       = id_of     <&ProjectDocument::test_signals>;
    e.erase_by_id = erase_of  <&ProjectDocument::test_signals>;
    e.menu_label  = "Add Test Signal";

    e.parse = [](const juce::var& n, const juce::String& id,
                 ProjectDocument& d, const juce::File&) {
        project::TestSignalNodeSpec s;
        s.id             = id;
        s.channels       = prop_int   (n, "channels",       s.channels);
        s.type           = prop_string(n, "type",           s.type);
        s.level_db       = prop_double(n, "level_db",       s.level_db);
        s.freq           = prop_double(n, "freq",           s.freq);
        s.f0             = prop_double(n, "f0",             s.f0);
        s.f1             = prop_double(n, "f1",             s.f1);
        s.length_seconds = prop_double(n, "length_seconds", s.length_seconds);
        s.repeat_seconds = prop_double(n, "repeat_seconds", s.repeat_seconds);
        if (n.getDynamicObject()->hasProperty("seed"))
        {
            const auto v = n["seed"];
            if (!(v.isInt() || v.isInt64()))
                throw project::ProjectError("seed must be an integer");
            s.seed = (juce::int64) v;
        }
        if (!kSignalTypes.contains(s.type))
            throw project::ProjectError(("type must be sine, noise, sweep or "
                "impulse, got '" + s.type + "'").toStdString());
        if (s.seed < 0 || s.seed > 0xFFFFFFFFLL)
            throw project::ProjectError(("seed must be in [0, 4294967295], got "
                + juce::String(s.seed)).toStdString());
        d.test_signals.push_back(std::move(s));
    };
    e.serialize_all = [](const ProjectDocument& d,
                         NodeKindEntry::PushNodeFn& push) {
        for (const auto& n : d.test_signals) {
            auto* o = new juce::DynamicObject();
            o->setProperty("channels",       n.channels);
            o->setProperty("type",           n.type);
            o->setProperty("level_db",       n.level_db);
            o->setProperty("freq",           n.freq);
            o->setProperty("f0",             n.f0);
            o->setProperty("f1",             n.f1);
            o->setProperty("length_seconds", n.length_seconds);
            o->setProperty("repeat_seconds", n.repeat_seconds);
            o->setProperty("seed",           n.seed);
            push(o, "test_signal", n.id);
        }
    };

    e.canvas_info = [](const ProjectDocument& d, int i) {
        const auto& s = d.test_signals[(size_t) i];
        juce::String what = s.type;
        if (s.type == "sine")  what << " " << juce::String(s.freq, 0) << " Hz";
        if (s.type == "sweep") what << " " << juce::String(s.f0, 0) << "-"
                                    << juce::String(s.f1, 0) << " Hz";
        return CanvasNodeInfo{
            s.id + "\n(" + what + ", " + juce::String(s.level_db, 1) + " dB)",
            0, 1
        };
    };
    e.channels_for = [](const ProjectDocument& d, int i, bool) {
        return d.test_signals[(size_t) i].channels;
    };

    e.menu_add = [](ProjectDocument& d) {
        project::TestSignalNodeSpec s;
        s.id = uniqueId(d, "signal");
        d.test_signals.push_back(std::move(s));
    };
    e.dialog_title = [](const ProjectDocument&, int) {
        return juce::String("Test signal");
    };
    e.dialog_emit = [](const ProjectDocument& d, int i,
                       juce::AlertWindow& aw) {
        const auto& s = d.test_signals[(size_t) i];
        aw.addTextEditor("channels", juce::String(s.channels), "channels");
        aw.addComboBox("type", kSignalTypes, "type");
        aw.getComboBoxComponent("type")->setSelectedItemIndex(
            std::max(0, kSignalTypes.indexOf(s.type)));
        aw.addTextEditor("level_db",       juce::String(s.level_db),       "peak level (dBFS, <= 0)");
        aw.addTextEditor("freq",           juce::String(s.freq),           "sine frequency (Hz)");
        aw.addTextEditor("f0",             juce::String(s.f0),             "sweep start (Hz)");
        aw.addTextEditor("f1",             juce::String(s.f1),             "sweep end (Hz)");
        aw.addTextEditor("length_seconds", juce::String(s.length_seconds), "sweep length (s)");
        aw.addTextEditor("repeat_seconds", juce::String(s.repeat_seconds), "repeat every (s; 0 = once)");
        aw.addTextEditor("seed",           juce::String(s.seed),           "noise seed");
    };
    e.dialog_apply = [](ProjectDocument& d, int i, juce::AlertWindow& aw,
                        const juce::String& new_id,
                        NodeKindEntry::RenameFn& rename) {
        auto& s = d.test_signals[(size_t) i];
        if (s.id != new_id) { rename(s.id, new_id); s.id = new_id; }
        s.channels = std::max(1, read_int(aw, "channels", s.channels));
        const int t = aw.getComboBoxComponent("type")->getSelectedItemIndex();
        if (t >= 0) s.type = kSignalTypes[t];
        // Out-of-range values are reported when the graph is built.
        s.level_db       = read_double(aw, "level_db",       s.level_db);
        s.freq           = read_double(aw, "freq",           s.freq);
        s.f0             = read_double(aw, "f0",             s.f0);
        s.f1             = read_double(aw, "f1",             s.f1);
        s.length_seconds = read_double(aw, "length_seconds", s.length_seconds);
        s.repeat_seconds = read_double(aw, "repeat_seconds", s.repeat_seconds);
        s.seed = juce::jlimit<juce::int64>(0, 0xFFFFFFFFLL,
            aw.getTextEditorContents("seed").getLargeIntValue());
    };

    e.load_one = [](const ProjectDocument& d, int i,
                    minihost::PluginGraph& g,
                    std::unordered_map<std::string, MH_NodeId>& id_to_node,
                    LoadedProject&) {
        const auto& s = d.test_signals[(size_t) i];
        MH_SignalParams p{};
        p.type           = (MH_SignalType) std::max(0, kSignalTypes.indexOf(s.type));
        p.level_db       = s.level_db;
        p.freq           = s.freq;
        p.f0             = s.f0;
        p.f1             = s.f1;
        p.length_seconds = s.length_seconds;
        p.repeat_seconds = s.repeat_seconds;
        p.seed           = (unsigned int) s.seed;
        char err[256] = {0};
        auto nid = mh_graph_add_signal(g.handle(), s.channels, &p,
                                       err, sizeof(err));
        if (nid < 0)
            throw project::ProjectError(("test_signal " + s.id + ": "
                + juce::String(static_cast<const char*>(err))).toStdString());
        id_to_node[s.id.toStdString()] = nid;
    };
    return e;
}

//============================================================
// Transport-driven kinds: metronome, midi_clock
//============================================================

NodeKindEntry makeMetronome()
{
    NodeKindEntry e;
    e.kind_string = "metronome";
    e.colour      = palette::kSource;
    e.count       = count_of  <&ProjectDocument::metronomes>;
    e.id_at       = id_of     <&ProjectDocument::metronomes>;
    e.erase_by_id = erase_of  <&ProjectDocument::metronomes>;
    e.menu_label  = "Add Metronome";

    e.parse = [](const juce::var& n, const juce::String& id,
                 ProjectDocument& d, const juce::File& project_dir) {
        project::MetronomeNodeSpec s;
        s.id       = id;
        s.channels = prop_int(n, "channels", s.channels);
        s.gain     = (float) prop_double(n, "gain",     s.gain);
        s.freq_hz  = (float) prop_double(n, "freq_hz",  s.freq_hz);
        s.decay_ms = (float) prop_double(n, "decay_ms", s.decay_ms);
        d.metronomes.push_back(std::move(s));
    };
    e.serialize_all = [](const ProjectDocument& d,
                         NodeKindEntry::PushNodeFn& push) {
        for (const auto& n : d.metronomes) {
            auto* o = new juce::DynamicObject();
            o->setProperty("channels", n.channels);
            o->setProperty("gain",     (double) n.gain);
            o->setProperty("freq_hz",  (double) n.freq_hz);
            o->setProperty("decay_ms", (double) n.decay_ms);
            push(o, "metronome", n.id);
        }
    };

    e.canvas_info = [](const ProjectDocument& d, int i) {
        const auto& s = d.metronomes[(size_t) i];
        return CanvasNodeInfo{
            s.id + "\n(metronome, " + juce::String(s.channels) + "ch)",
            0, 1
        };
    };
    e.channels_for = [](const ProjectDocument& d, int i, bool) {
        return d.metronomes[(size_t) i].channels;
    };

    e.menu_add = [](ProjectDocument& d) {
        project::MetronomeNodeSpec s;
        s.id = uniqueId(d, "metronome");
        d.metronomes.push_back(std::move(s));
    };
    e.dialog_title = [](const ProjectDocument&, int) {
        return juce::String("Metronome (audio click on transport beat)");
    };
    e.dialog_emit = [](const ProjectDocument& d, int i,
                       juce::AlertWindow& aw) {
        const auto& s = d.metronomes[(size_t) i];
        aw.addTextEditor("channels", juce::String(s.channels),    "channels");
        aw.addTextEditor("gain",     juce::String(s.gain, 4),     "linear gain");
        aw.addTextEditor("freq_hz",  juce::String(s.freq_hz, 2),  "click frequency (Hz)");
        aw.addTextEditor("decay_ms", juce::String(s.decay_ms, 2), "click decay (ms)");
    };
    e.dialog_apply = [](ProjectDocument& d, int i, juce::AlertWindow& aw,
                        const juce::String& new_id,
                        NodeKindEntry::RenameFn& rename) {
        auto& s = d.metronomes[(size_t) i];
        if (s.id != new_id) { rename(s.id, new_id); s.id = new_id; }
        s.channels = std::max(1, read_int(aw, "channels", s.channels));
        s.gain     = read_float(aw, "gain",     s.gain);
        s.freq_hz  = read_float(aw, "freq_hz",  s.freq_hz);
        s.decay_ms = read_float(aw, "decay_ms", s.decay_ms);
    };

    e.load_one = [](const ProjectDocument& d, int i,
                    minihost::PluginGraph& g,
                    std::unordered_map<std::string, MH_NodeId>& id_to_node,
                    LoadedProject& lp) {
        const auto& s = d.metronomes[(size_t) i];
        id_to_node[s.id.toStdString()] = g.addInput(s.channels);
        lp.metronome_buffer_indices.push_back(
            (int) (d.inputs.size() + d.device_inputs.size() + (size_t) i));
        lp.metronome_states.emplace_back();
    };
    return e;
}

NodeKindEntry makeMidiClock()
{
    NodeKindEntry e;
    e.kind_string = "midi_clock";
    e.colour      = palette::kMidi;
    e.count       = count_of  <&ProjectDocument::midi_clocks>;
    e.id_at       = id_of     <&ProjectDocument::midi_clocks>;
    e.erase_by_id = erase_of  <&ProjectDocument::midi_clocks>;
    e.is_midi_source = true;
    e.menu_label  = "Add MIDI Clock";

    e.parse = [](const juce::var&, const juce::String& id,
                 ProjectDocument& d, const juce::File&) {
        project::MidiClockNodeSpec s;
        s.id = id;
        d.midi_clocks.push_back(std::move(s));
    };
    e.serialize_all = [](const ProjectDocument& d,
                         NodeKindEntry::PushNodeFn& push) {
        for (const auto& n : d.midi_clocks) {
            auto* o = new juce::DynamicObject();
            push(o, "midi_clock", n.id);
        }
    };

    e.canvas_info = [](const ProjectDocument& d, int i) {
        const auto& s = d.midi_clocks[(size_t) i];
        return CanvasNodeInfo{ s.id + "\n(midi clock)", 0, 1 };
    };
    e.channels_for = [](const ProjectDocument&, int, bool){ return -1; };

    e.menu_add = [](ProjectDocument& d) {
        project::MidiClockNodeSpec s;
        s.id = uniqueId(d, "clock");
        d.midi_clocks.push_back(std::move(s));
    };
    e.dialog_title = [](const ProjectDocument&, int) {
        return juce::String("MIDI clock (24 PPQN, start/stop on transport)");
    };
    e.dialog_emit = [](const ProjectDocument&, int, juce::AlertWindow&){};
    e.dialog_apply = [](ProjectDocument& d, int i, juce::AlertWindow&,
                        const juce::String& new_id,
                        NodeKindEntry::RenameFn& rename) {
        auto& s = d.midi_clocks[(size_t) i];
        if (s.id != new_id) { rename(s.id, new_id); s.id = new_id; }
    };

    e.load_one = [](const ProjectDocument& d, int i,
                    minihost::PluginGraph& g,
                    std::unordered_map<std::string, MH_NodeId>& id_to_node,
                    LoadedProject& lp) {
        const auto& s = d.midi_clocks[(size_t) i];
        const auto nid = g.addMidiInput();
        id_to_node[s.id.toStdString()] = nid;
        lp.midi_clock_node_ids.push_back(nid);
        lp.midi_clock_event_buffers.emplace_back();
        lp.midi_clock_event_buffers.back().reserve(64);
        lp.midi_clock_states.emplace_back();
    };
    return e;
}

// The fields of one sequencer lane, shared by `sequencer` and the lanes
// of `step_sequencer`. `channel` is read by the caller.
static void parseSequencerLane(const juce::var& n, const juce::String& where,
                               project::SequencerParams& p)
{
    p.steps    = prop_int   (n, "steps",    p.steps);
    p.rate     = prop_double(n, "rate",     p.rate);
    p.root     = prop_int   (n, "root",     p.root);
    p.octaves  = prop_int   (n, "octaves",  p.octaves);
    p.density  = prop_double(n, "density",  p.density);
    p.gate     = prop_double(n, "gate",     p.gate);
    p.vel_min  = prop_int   (n, "velocity_min", p.vel_min);
    p.vel_max  = prop_int   (n, "velocity_max", p.vel_max);
    p.mutate   = prop_double(n, "mutate",   p.mutate);
    const double seed = prop_double(n, "seed", p.seed);
    if (std::isfinite(seed))
        p.seed = (uint32_t) (juce::int64) std::fmod(std::abs(seed), 4294967296.0);
    p.hits     = prop_int   (n, "hits",     p.hits);
    p.rotate   = prop_int   (n, "rotate",   p.rotate);
    p.note     = prop_int   (n, "note",     p.note);
    auto fail = [&](const juce::String& msg) {
        throw project::ProjectError((where + ": " + msg).toStdString());
    };
    auto mode = [&](const char* field, const juce::StringArray& names,
                    const char* dflt) {
        const auto v = prop_string(n, field, dflt);
        const int k = names.indexOf(v);
        if (k < 0)
            fail("unknown " + juce::String(field) + " '" + v + "' (one of "
                 + names.joinIntoString(", ") + ")");
        return k;
    };
    p.scale  = mode("scale",  project::scaleNames(),  "minor");
    p.rhythm = mode("rhythm", project::rhythmNames(), "random");
    p.pitch  = mode("pitch",  project::pitchNames(),  "scale");
    const auto* obj = n.getDynamicObject();
    if (obj->hasProperty("cells"))
    {
        const auto cells = n["cells"];
        const auto text = cells.toString();
        if (!cells.isString() || text.length() > MH_SEQUENCER_MAX_STEPS
            || !text.containsOnly("x."))
            fail("cells must be up to 64 of 'x' and '.'");
        p.cells = 0;
        for (int i = 0; i < text.length(); ++i)
            if (text[i] == 'x') p.cells |= 1ull << i;
    }
    for (auto [field, dst] : { std::pair{ "cell_velocity", p.cell_velocity },
                               std::pair{ "cell_note", p.cell_note } })
    {
        if (!obj->hasProperty(field)) continue;
        const auto* arr = n[field].getArray();
        bool ok = arr != nullptr && arr->size() <= MH_SEQUENCER_MAX_STEPS;
        for (int i = 0; ok && i < arr->size(); ++i)
        {
            const auto& v = arr->getReference(i);
            ok = (v.isInt() || v.isInt64()) && (int) v >= 0 && (int) v <= 127;
            if (ok) dst[i] = (unsigned char) (int) v;
        }
        if (!ok) fail(juce::String(field) + " must be up to 64 integers in 0-127");
    }
    for (auto [field, dst] : { std::pair{ "mute", &p.mute }, std::pair{ "solo", &p.solo } })
    {
        if (!obj->hasProperty(field)) continue;
        if (!n[field].isBool()) fail(juce::String(field) + " must be true or false");
        *dst = (bool) n[field] ? 1 : 0;
    }
}

static void writeSequencerLane(const project::SequencerParams& p,
                               juce::DynamicObject& o)
{
    o.setProperty("steps",        p.steps);
    o.setProperty("rate",         p.rate);
    o.setProperty("root",         p.root);
    o.setProperty("scale",        project::scaleNames()[p.scale]);
    o.setProperty("octaves",      p.octaves);
    o.setProperty("density",      p.density);
    o.setProperty("gate",         p.gate);
    o.setProperty("velocity_min", p.vel_min);
    o.setProperty("velocity_max", p.vel_max);
    o.setProperty("mutate",       p.mutate);
    o.setProperty("seed",         (juce::int64) p.seed);
    o.setProperty("rhythm",       project::rhythmNames()[p.rhythm]);
    o.setProperty("hits",         p.hits);
    o.setProperty("rotate",       p.rotate);
    o.setProperty("pitch",        project::pitchNames()[p.pitch]);
    o.setProperty("note",         p.note);
    // Cells only when set, so files without hand-drawn steps stay short.
    if (p.cells != 0)
    {
        juce::String text;
        for (int i = 0; i < p.steps; ++i) text << ((p.cells >> i & 1u) ? "x" : ".");
        o.setProperty("cells", text);
    }
    for (auto [field, src] : { std::pair{ "cell_velocity", p.cell_velocity },
                               std::pair{ "cell_note", p.cell_note } })
    {
        int last = -1;
        for (int i = 0; i < p.steps; ++i) if (src[i] != 0) last = i;
        if (last < 0) continue;
        juce::Array<juce::var> arr;
        for (int i = 0; i <= last; ++i) arr.add((int) src[i]);
        o.setProperty(field, arr);
    }
    if (p.mute) o.setProperty("mute", true);
    if (p.solo) o.setProperty("solo", true);
}

NodeKindEntry makeSequencer()
{
    NodeKindEntry e;
    e.kind_string = "sequencer";
    e.colour      = palette::kMidi;
    e.count       = count_of  <&ProjectDocument::sequencers>;
    e.id_at       = id_of     <&ProjectDocument::sequencers>;
    e.erase_by_id = erase_of  <&ProjectDocument::sequencers>;
    e.is_midi_source = true;
    e.menu_label  = "Add Generative Sequencer";

    e.parse = [](const juce::var& n, const juce::String& id,
                 ProjectDocument& d, const juce::File&) {
        project::SequencerNodeSpec s;
        s.id = id;
        parseSequencerLane(n, "sequencer " + id, s.params);
        s.params.channel = prop_int(n, "channel", s.params.channel);
        project::clampSequencerParams(s.params);
        d.sequencers.push_back(std::move(s));
    };
    e.serialize_all = [](const ProjectDocument& d,
                         NodeKindEntry::PushNodeFn& push) {
        for (const auto& n : d.sequencers) {
            auto* o = new juce::DynamicObject();
            writeSequencerLane(n.params, *o);
            o->setProperty("channel", n.params.channel);
            push(o, "sequencer", n.id);
        }
    };

    e.canvas_info = [](const ProjectDocument& d, int i) {
        const auto& s = d.sequencers[(size_t) i];
        juce::String rate = juce::String(s.params.rate, 3) + " beat";
        for (const auto& r : project::sequencerRates())
            if (std::abs(r.second - s.params.rate) < 1e-9) rate = r.first;
        return CanvasNodeInfo{
            s.id + "\n(sequencer " + juce::String(s.params.steps) + " x " + rate
              + (s.params.rhythm == MH_SEQ_RHYTHM_EUCLIDEAN
                     ? ", " + juce::String(s.params.hits) + " hits" : juce::String())
              + ", " + (s.params.pitch == MH_SEQ_PITCH_FIXED
                            ? "note " + juce::String(s.params.note)
                            : project::scaleNames()[s.params.scale]) + ")",
            0, 1
        };
    };
    e.channels_for = [](const ProjectDocument&, int, bool){ return -1; };

    e.menu_add = [](ProjectDocument& d) {
        project::SequencerNodeSpec s;
        s.id = uniqueId(d, "seq");
        s.params.seed = (uint32_t) juce::Random::getSystemRandom().nextInt();
        d.sequencers.push_back(std::move(s));
    };
    e.dialog_title = [](const ProjectDocument&, int) {
        return juce::String("Generative sequencer (connect to a MIDI plugin)");
    };
    e.dialog_emit = [](const ProjectDocument& d, int i,
                       juce::AlertWindow& aw) {
        const auto& p = d.sequencers[(size_t) i].params;
        juce::StringArray rates;
        int rate_idx = 3;
        for (size_t r = 0; r < project::sequencerRates().size(); ++r)
        {
            rates.add(project::sequencerRates()[r].first);
            if (std::abs(project::sequencerRates()[r].second - p.rate) < 1e-9)
                rate_idx = (int) r;
        }
        aw.addComboBox("rate", rates, "step length");
        aw.getComboBoxComponent("rate")->setSelectedItemIndex(rate_idx);
        aw.addTextEditor("steps", juce::String(p.steps), "steps per pattern (1-64)");
        aw.addComboBox("rhythm", project::rhythmNames(), "rhythm");
        aw.getComboBoxComponent("rhythm")->setSelectedItemIndex(p.rhythm);
        aw.addTextEditor("hits", juce::String(p.hits), "hits (euclidean rhythm)");
        aw.addTextEditor("rotate", juce::String(p.rotate), "rotate (euclidean rhythm)");
        aw.addComboBox("pitch", project::pitchNames(), "pitch");
        aw.getComboBoxComponent("pitch")->setSelectedItemIndex(p.pitch);
        aw.addTextEditor("note", juce::String(p.note), "note (fixed pitch, MIDI)");
        aw.addComboBox("scale", project::scaleNames(), "scale");
        aw.getComboBoxComponent("scale")->setSelectedItemIndex(p.scale);
        aw.addTextEditor("root", juce::String(p.root), "root note (MIDI, 60 = C4)");
        aw.addTextEditor("octaves", juce::String(p.octaves), "octave range (1-4)");
        aw.addTextEditor("density", juce::String(p.density, 2),
                         "density: chance a step plays (0-1)");
        aw.addTextEditor("gate", juce::String(p.gate, 2),
                         "gate: note length per step (0.01-1)");
        aw.addTextEditor("velocity_min", juce::String(p.vel_min), "velocity min");
        aw.addTextEditor("velocity_max", juce::String(p.vel_max), "velocity max");
        aw.addTextEditor("mutate", juce::String(p.mutate, 2),
                         "mutate: chance a step varies each pass (0-1)");
        aw.addTextEditor("seed", juce::String((juce::int64) p.seed),
                         "seed (any number; a new one gives a new melody)");
        aw.addTextEditor("channel", juce::String(p.channel), "MIDI channel (1-16)");
    };
    e.dialog_apply = [](ProjectDocument& d, int i, juce::AlertWindow& aw,
                        const juce::String& new_id,
                        NodeKindEntry::RenameFn& rename) {
        auto& s = d.sequencers[(size_t) i];
        if (s.id != new_id) { rename(s.id, new_id); s.id = new_id; }
        auto& p = s.params;
        const int ri = aw.getComboBoxComponent("rate")->getSelectedItemIndex();
        if (ri >= 0) p.rate = project::sequencerRates()[(size_t) ri].second;
        const int si = aw.getComboBoxComponent("scale")->getSelectedItemIndex();
        if (si >= 0) p.scale = si;
        const int rh = aw.getComboBoxComponent("rhythm")->getSelectedItemIndex();
        if (rh >= 0) p.rhythm = rh;
        const int pi = aw.getComboBoxComponent("pitch")->getSelectedItemIndex();
        if (pi >= 0) p.pitch = pi;
        p.hits    = read_int  (aw, "hits",    p.hits);
        p.rotate  = read_int  (aw, "rotate",  p.rotate);
        p.note    = read_int  (aw, "note",    p.note);
        p.steps   = read_int  (aw, "steps",   p.steps);
        p.root    = read_int  (aw, "root",    p.root);
        p.octaves = read_int  (aw, "octaves", p.octaves);
        p.density = read_float(aw, "density", (float) p.density);
        p.gate    = read_float(aw, "gate",    (float) p.gate);
        p.vel_min = read_int  (aw, "velocity_min", p.vel_min);
        p.vel_max = read_int  (aw, "velocity_max", p.vel_max);
        p.mutate  = read_float(aw, "mutate",  (float) p.mutate);
        const auto seed = aw.getTextEditorContents("seed");
        if (seed.isNotEmpty()) p.seed = (uint32_t) seed.getLargeIntValue();
        p.channel = read_int  (aw, "channel", p.channel);
        project::clampSequencerParams(p);
    };

    e.load_one = [](const ProjectDocument& d, int i,
                    minihost::PluginGraph& g,
                    std::unordered_map<std::string, MH_NodeId>& id_to_node,
                    LoadedProject& lp) {
        const auto& s = d.sequencers[(size_t) i];
        const auto nid = g.addMidiInput();
        id_to_node[s.id.toStdString()] = nid;
        lp.sequencer_node_ids.push_back(nid);
    };
    return e;
}

NodeKindEntry makeStepSequencer()
{
    using project::StepSequencerNodeSpec;
    NodeKindEntry e;
    e.kind_string = "step_sequencer";
    e.colour      = palette::kMidi;
    e.visual_size = { 560.0f, 150.0f };
    e.count       = count_of  <&ProjectDocument::step_sequencers>;
    e.id_at       = id_of     <&ProjectDocument::step_sequencers>;
    e.erase_by_id = erase_of  <&ProjectDocument::step_sequencers>;
    e.is_midi_source = true;
    e.menu_label  = "Add Step Sequencer";

    e.parse = [](const juce::var& n, const juce::String& id,
                 ProjectDocument& d, const juce::File&) {
        StepSequencerNodeSpec s;
        s.id      = id;
        s.channel = std::clamp(prop_int(n, "channel", 1), 1, 16);
        const auto* lanes = n["lanes"].getArray();
        if (lanes == nullptr || lanes->isEmpty()
            || lanes->size() > StepSequencerNodeSpec::kMaxLanes)
            throw project::ProjectError(("step_sequencer " + id + ": needs 1-"
                + juce::String(StepSequencerNodeSpec::kMaxLanes) + " lanes").toStdString());
        for (int k = 0; k < lanes->size(); ++k)
        {
            const auto& lane = lanes->getReference(k);
            const auto where = "step_sequencer '" + id + " lane " + juce::String(k) + "'";
            if (lane.getDynamicObject() == nullptr)
                throw project::ProjectError((where + ": a lane is an object").toStdString());
            if (lane.getDynamicObject()->hasProperty("channel"))
                throw project::ProjectError(
                    (where + ": channel is set on the node, not a lane").toStdString());
            project::SequencerParams p;
            parseSequencerLane(lane, where, p);
            p.channel = s.channel;
            project::clampSequencerParams(p);
            s.names.push_back(prop_string(lane, "name", {}));
            s.lanes.push_back(p);
        }
        d.step_sequencers.push_back(std::move(s));
    };
    e.serialize_all = [](const ProjectDocument& d,
                         NodeKindEntry::PushNodeFn& push) {
        for (const auto& n : d.step_sequencers) {
            auto* o = new juce::DynamicObject();
            o->setProperty("channel", n.channel);
            juce::Array<juce::var> lanes;
            for (size_t k = 0; k < n.lanes.size(); ++k)
            {
                auto* lane = new juce::DynamicObject();
                if (n.names[k].isNotEmpty()) lane->setProperty("name", n.names[k]);
                writeSequencerLane(n.lanes[k], *lane);
                lanes.add(juce::var(lane));
            }
            o->setProperty("lanes", lanes);
            push(o, "step_sequencer", n.id);
        }
    };

    e.canvas_info = [](const ProjectDocument& d, int i) {
        const auto& s = d.step_sequencers[(size_t) i];
        return CanvasNodeInfo{
            s.id + "\n(step sequencer, " + juce::String((int) s.lanes.size())
              + (s.lanes.size() == 1 ? " lane" : " lanes") + ", ch "
              + juce::String(s.channel) + ")",
            0, 1
        };
    };
    e.channels_for = [](const ProjectDocument&, int, bool){ return -1; };

    e.menu_add = [](ProjectDocument& d) {
        StepSequencerNodeSpec s;
        s.id = uniqueId(d, "steps");
        project::SequencerParams kick;
        kick.rhythm = MH_SEQ_RHYTHM_EUCLIDEAN;
        kick.pitch  = MH_SEQ_PITCH_FIXED;
        kick.note   = 48;   // C3
        s.names.push_back("lane 1");
        s.lanes.push_back(kick);
        d.step_sequencers.push_back(std::move(s));
    };
    e.dialog_title = [](const ProjectDocument&, int) {
        return juce::String("Step sequencer (connect to a MIDI plugin)");
    };
    e.dialog_emit = [](const ProjectDocument& d, int i, juce::AlertWindow& aw) {
        aw.addTextEditor("channel", juce::String(d.step_sequencers[(size_t) i].channel),
                         "MIDI channel (1-16)");
    };
    e.dialog_apply = [](ProjectDocument& d, int i, juce::AlertWindow& aw,
                        const juce::String& new_id,
                        NodeKindEntry::RenameFn& rename) {
        auto& s = d.step_sequencers[(size_t) i];
        if (s.id != new_id) { rename(s.id, new_id); s.id = new_id; }
        s.channel = std::clamp(read_int(aw, "channel", s.channel), 1, 16);
        for (auto& p : s.lanes) p.channel = s.channel;
    };

    e.load_one = [](const ProjectDocument& d, int i,
                    minihost::PluginGraph& g,
                    std::unordered_map<std::string, MH_NodeId>& id_to_node,
                    LoadedProject& lp) {
        const auto& s = d.step_sequencers[(size_t) i];
        const auto nid = g.addMidiInput();
        id_to_node[s.id.toStdString()] = nid;
        lp.step_sequencer_node_ids.push_back(nid);
    };
    return e;
}

//============================================================
// MIDI processor kinds
//============================================================

// Shared loader for the three MIDI_PROCESSOR variants.
static MH_NodeId addProcessor(minihost::PluginGraph& g, const juce::String& id,
                              MH_MidiProcessorParams params)
{
    char err[256] = {0};
    auto nid = mh_graph_add_midi_processor(
        g.handle(), params, err, sizeof(err));
    if (nid < 0)
        throw project::ProjectError(("midi processor " + id + ": "
            + juce::String(static_cast<const char*>(err))).toStdString());
    return nid;
}

static MH_NodeId addProcessorEx(minihost::PluginGraph& g, const juce::String& id,
                                const MH_MidiProcessorParamsEx& params)
{
    char err[256] = {0};
    auto nid = mh_graph_add_midi_processor_ex(
        g.handle(), &params, err, sizeof(err));
    if (nid < 0)
        throw project::ProjectError(("midi processor " + id + ": "
            + juce::String(static_cast<const char*>(err))).toStdString());
    return nid;
}

NodeKindEntry makeMidiChannelMap()
{
    NodeKindEntry e;
    e.kind_string = "midi_channel_map";
    e.colour      = palette::kMidi;
    e.count       = count_of  <&ProjectDocument::midi_channel_maps>;
    e.id_at       = id_of     <&ProjectDocument::midi_channel_maps>;
    e.erase_by_id = erase_of  <&ProjectDocument::midi_channel_maps>;
    e.is_midi_source = true;
    e.is_midi_sink   = true;
    e.menu_label  = "Add MIDI Channel Map";

    e.parse = [](const juce::var& n, const juce::String& id,
                 ProjectDocument& d, const juce::File&) {
        project::MidiChannelMapNodeSpec s;
        s.id = id;
        if (n.getDynamicObject()->hasProperty("map"))
        {
            const auto* arr = n["map"].getArray();
            if (arr == nullptr || arr->size() != 16)
                throw project::ProjectError("map must be a list of 16 integers");
            for (int i = 0; i < 16; ++i)
            {
                const auto& v = arr->getReference(i);
                if (!(v.isInt() || v.isInt64()))
                    throw project::ProjectError("map must be a list of 16 integers");
                s.map[(size_t) i] = (int) v;
            }
        }
        d.midi_channel_maps.push_back(std::move(s));
    };
    e.serialize_all = [](const ProjectDocument& d,
                         NodeKindEntry::PushNodeFn& push) {
        for (const auto& n : d.midi_channel_maps) {
            auto* o = new juce::DynamicObject();
            juce::Array<juce::var> m;
            for (int v : n.map) m.add(v);
            o->setProperty("map", m);
            push(o, "midi_channel_map", n.id);
        }
    };

    e.canvas_info = [](const ProjectDocument& d, int i) {
        const auto& s = d.midi_channel_maps[(size_t) i];
        // Only the channels that change, as "in>out" or "in off".
        juce::StringArray parts;
        for (int c = 0; c < 16; ++c)
            if (s.map[(size_t) c] != c)
                parts.add(juce::String(c) + (s.map[(size_t) c] < 0
                    ? juce::String(" off") : ">" + juce::String(s.map[(size_t) c])));
        return CanvasNodeInfo{
            s.id + "\n(ch map" + (parts.isEmpty() ? juce::String()
                                                  : " " + parts.joinIntoString(" ")) + ")",
            1, 1
        };
    };
    e.channels_for = [](const ProjectDocument&, int, bool){ return -1; };

    e.menu_add = [](ProjectDocument& d) {
        project::MidiChannelMapNodeSpec s;
        s.id = uniqueId(d, "chmap");
        d.midi_channel_maps.push_back(std::move(s));
    };
    e.dialog_title = [](const ProjectDocument&, int) {
        return juce::String("MIDI channel map");
    };
    e.dialog_emit = [](const ProjectDocument& d, int i,
                       juce::AlertWindow& aw) {
        const auto& s = d.midi_channel_maps[(size_t) i];
        juce::StringArray m;
        for (int v : s.map) m.add(juce::String(v));
        aw.addTextEditor("map", m.joinIntoString(" "),
                         "output channel for input channels 0-15 (-1 drops)");
    };
    e.dialog_apply = [](ProjectDocument& d, int i, juce::AlertWindow& aw,
                        const juce::String& new_id,
                        NodeKindEntry::RenameFn& rename) {
        auto& s = d.midi_channel_maps[(size_t) i];
        if (s.id != new_id) { rename(s.id, new_id); s.id = new_id; }
        // Missing trailing entries keep their value; each is clamped.
        auto tokens = juce::StringArray::fromTokens(
            aw.getTextEditorContents("map"), " ,", "");
        tokens.removeEmptyStrings();
        for (int c = 0; c < 16 && c < tokens.size(); ++c)
            s.map[(size_t) c] = std::clamp(tokens[c].getIntValue(), -1, 15);
    };

    e.load_one = [](const ProjectDocument& d, int i,
                    minihost::PluginGraph& g,
                    std::unordered_map<std::string, MH_NodeId>& id_to_node,
                    LoadedProject&) {
        const auto& s = d.midi_channel_maps[(size_t) i];
        MH_MidiProcessorParamsEx p{};
        p.base.op = MH_MIDI_OP_CHANNEL_MAP;
        for (int c = 0; c < 16; ++c) p.channel_map[c] = s.map[(size_t) c];
        id_to_node[s.id.toStdString()] = addProcessorEx(g, s.id, p);
    };
    return e;
}

NodeKindEntry makeMidiCcMap()
{
    NodeKindEntry e;
    e.kind_string = "midi_cc_map";
    e.colour      = palette::kMidi;
    e.count       = count_of  <&ProjectDocument::midi_cc_maps>;
    e.id_at       = id_of     <&ProjectDocument::midi_cc_maps>;
    e.erase_by_id = erase_of  <&ProjectDocument::midi_cc_maps>;
    e.is_midi_source = true;
    e.is_midi_sink   = true;
    e.menu_label  = "Add MIDI CC Map";

    e.parse = [](const juce::var& n, const juce::String& id,
                 ProjectDocument& d, const juce::File&) {
        project::MidiCcMapNodeSpec s;
        s.id      = id;
        s.src_cc  = prop_int(n, "src_cc",  s.src_cc);
        s.dst_cc  = prop_int(n, "dst_cc",  s.dst_cc);
        s.out_min = prop_int(n, "out_min", s.out_min);
        s.out_max = prop_int(n, "out_max", s.out_max);
        d.midi_cc_maps.push_back(std::move(s));
    };
    e.serialize_all = [](const ProjectDocument& d,
                         NodeKindEntry::PushNodeFn& push) {
        for (const auto& n : d.midi_cc_maps) {
            auto* o = new juce::DynamicObject();
            o->setProperty("src_cc",  n.src_cc);
            o->setProperty("dst_cc",  n.dst_cc);
            o->setProperty("out_min", n.out_min);
            o->setProperty("out_max", n.out_max);
            push(o, "midi_cc_map", n.id);
        }
    };

    e.canvas_info = [](const ProjectDocument& d, int i) {
        const auto& s = d.midi_cc_maps[(size_t) i];
        return CanvasNodeInfo{
            s.id + "\n(CC " + juce::String(s.src_cc) + ">" + juce::String(s.dst_cc)
              + ", " + juce::String(s.out_min) + ".." + juce::String(s.out_max) + ")",
            1, 1
        };
    };
    e.channels_for = [](const ProjectDocument&, int, bool){ return -1; };

    e.menu_add = [](ProjectDocument& d) {
        project::MidiCcMapNodeSpec s;
        s.id = uniqueId(d, "ccmap");
        d.midi_cc_maps.push_back(std::move(s));
    };
    e.dialog_title = [](const ProjectDocument&, int) {
        return juce::String("MIDI CC map");
    };
    e.dialog_emit = [](const ProjectDocument& d, int i,
                       juce::AlertWindow& aw) {
        const auto& s = d.midi_cc_maps[(size_t) i];
        aw.addTextEditor("src_cc",  juce::String(s.src_cc),  "source CC (0-127)");
        aw.addTextEditor("dst_cc",  juce::String(s.dst_cc),  "output CC (0-127)");
        aw.addTextEditor("out_min", juce::String(s.out_min), "value at 0 (0-127)");
        aw.addTextEditor("out_max", juce::String(s.out_max), "value at 127 (0-127)");
    };
    e.dialog_apply = [](ProjectDocument& d, int i, juce::AlertWindow& aw,
                        const juce::String& new_id,
                        NodeKindEntry::RenameFn& rename) {
        auto& s = d.midi_cc_maps[(size_t) i];
        if (s.id != new_id) { rename(s.id, new_id); s.id = new_id; }
        s.src_cc  = std::clamp(read_int(aw, "src_cc",  s.src_cc),  0, 127);
        s.dst_cc  = std::clamp(read_int(aw, "dst_cc",  s.dst_cc),  0, 127);
        s.out_min = std::clamp(read_int(aw, "out_min", s.out_min), 0, 127);
        s.out_max = std::clamp(read_int(aw, "out_max", s.out_max), 0, 127);
    };

    e.load_one = [](const ProjectDocument& d, int i,
                    minihost::PluginGraph& g,
                    std::unordered_map<std::string, MH_NodeId>& id_to_node,
                    LoadedProject&) {
        const auto& s = d.midi_cc_maps[(size_t) i];
        MH_MidiProcessorParamsEx p{};
        p.base.op  = MH_MIDI_OP_CC_MAP;
        p.src_cc   = s.src_cc;
        p.dst_cc   = s.dst_cc;
        p.out_min  = s.out_min;
        p.out_max  = s.out_max;
        id_to_node[s.id.toStdString()] = addProcessorEx(g, s.id, p);
    };
    return e;
}

NodeKindEntry makeMidiFilter()
{
    NodeKindEntry e;
    e.kind_string = "midi_filter";
    e.colour      = palette::kMidi;
    e.count       = count_of  <&ProjectDocument::midi_filters>;
    e.id_at       = id_of     <&ProjectDocument::midi_filters>;
    e.erase_by_id = erase_of  <&ProjectDocument::midi_filters>;
    e.is_midi_source = true;
    e.is_midi_sink   = true;
    e.menu_label  = "Add MIDI Filter";

    e.parse = [](const juce::var& n, const juce::String& id,
                 ProjectDocument& d, const juce::File& project_dir) {
        project::MidiFilterNodeSpec s;
        s.id           = id;
        s.min_note     = prop_int(n, "min_note",     s.min_note);
        s.max_note     = prop_int(n, "max_note",     s.max_note);
        s.channel_mask = prop_int(n, "channel_mask", s.channel_mask);
        d.midi_filters.push_back(std::move(s));
    };
    e.serialize_all = [](const ProjectDocument& d,
                         NodeKindEntry::PushNodeFn& push) {
        for (const auto& n : d.midi_filters) {
            auto* o = new juce::DynamicObject();
            o->setProperty("min_note",     n.min_note);
            o->setProperty("max_note",     n.max_note);
            o->setProperty("channel_mask", n.channel_mask);
            push(o, "midi_filter", n.id);
        }
    };

    e.canvas_info = [](const ProjectDocument& d, int i) {
        const auto& s = d.midi_filters[(size_t) i];
        return CanvasNodeInfo{
            s.id + "\n(filter " + juce::String(s.min_note) + "-"
              + juce::String(s.max_note) + ")",
            1, 1
        };
    };
    e.channels_for = [](const ProjectDocument&, int, bool){ return -1; };

    e.menu_add = [](ProjectDocument& d) {
        project::MidiFilterNodeSpec s;
        s.id = uniqueId(d, "mfilter");
        d.midi_filters.push_back(std::move(s));
    };
    e.dialog_title = [](const ProjectDocument&, int) {
        return juce::String("MIDI filter (channel mask + note range)");
    };
    e.dialog_emit = [](const ProjectDocument& d, int i,
                       juce::AlertWindow& aw) {
        const auto& s = d.midi_filters[(size_t) i];
        aw.addTextEditor("min_note",     juce::String(s.min_note),     "min note (0-127)");
        aw.addTextEditor("max_note",     juce::String(s.max_note),     "max note (0-127)");
        aw.addTextEditor("channel_mask", juce::String(s.channel_mask), "channel mask");
    };
    e.dialog_apply = [](ProjectDocument& d, int i, juce::AlertWindow& aw,
                        const juce::String& new_id,
                        NodeKindEntry::RenameFn& rename) {
        auto& s = d.midi_filters[(size_t) i];
        if (s.id != new_id) { rename(s.id, new_id); s.id = new_id; }
        s.min_note     = std::clamp(read_int(aw, "min_note",     s.min_note), 0, 127);
        s.max_note     = std::clamp(read_int(aw, "max_note",     s.max_note), 0, 127);
        s.channel_mask = read_int(aw, "channel_mask", s.channel_mask);
    };

    e.load_one = [](const ProjectDocument& d, int i,
                    minihost::PluginGraph& g,
                    std::unordered_map<std::string, MH_NodeId>& id_to_node,
                    LoadedProject&) {
        const auto& s = d.midi_filters[(size_t) i];
        MH_MidiProcessorParams p{};
        p.op           = MH_MIDI_OP_FILTER;
        p.min_note     = s.min_note;
        p.max_note     = s.max_note;
        p.channel_mask = s.channel_mask;
        id_to_node[s.id.toStdString()] = addProcessor(g, s.id, p);
    };
    return e;
}

NodeKindEntry makeMidiTranspose()
{
    NodeKindEntry e;
    e.kind_string = "midi_transpose";
    e.colour      = palette::kMidi;
    e.count       = count_of  <&ProjectDocument::midi_transposes>;
    e.id_at       = id_of     <&ProjectDocument::midi_transposes>;
    e.erase_by_id = erase_of  <&ProjectDocument::midi_transposes>;
    e.is_midi_source = true;
    e.is_midi_sink   = true;
    e.menu_label  = "Add MIDI Transpose";

    e.parse = [](const juce::var& n, const juce::String& id,
                 ProjectDocument& d, const juce::File& project_dir) {
        project::MidiTransposeNodeSpec s;
        s.id        = id;
        s.semitones = prop_int(n, "semitones", 0);
        d.midi_transposes.push_back(std::move(s));
    };
    e.serialize_all = [](const ProjectDocument& d,
                         NodeKindEntry::PushNodeFn& push) {
        for (const auto& n : d.midi_transposes) {
            auto* o = new juce::DynamicObject();
            o->setProperty("semitones", n.semitones);
            push(o, "midi_transpose", n.id);
        }
    };

    e.canvas_info = [](const ProjectDocument& d, int i) {
        const auto& s = d.midi_transposes[(size_t) i];
        return CanvasNodeInfo{
            s.id + "\n(transpose " + juce::String(s.semitones) + ")",
            1, 1
        };
    };
    e.channels_for = [](const ProjectDocument&, int, bool){ return -1; };

    e.menu_add = [](ProjectDocument& d) {
        project::MidiTransposeNodeSpec s;
        s.id = uniqueId(d, "mtrans");
        d.midi_transposes.push_back(std::move(s));
    };
    e.dialog_title = [](const ProjectDocument&, int) {
        return juce::String("MIDI transpose (note delta)");
    };
    e.dialog_emit = [](const ProjectDocument& d, int i,
                       juce::AlertWindow& aw) {
        const auto& s = d.midi_transposes[(size_t) i];
        aw.addTextEditor("semitones", juce::String(s.semitones), "semitones (signed)");
    };
    e.dialog_apply = [](ProjectDocument& d, int i, juce::AlertWindow& aw,
                        const juce::String& new_id,
                        NodeKindEntry::RenameFn& rename) {
        auto& s = d.midi_transposes[(size_t) i];
        if (s.id != new_id) { rename(s.id, new_id); s.id = new_id; }
        s.semitones = read_int(aw, "semitones", s.semitones);
    };

    e.load_one = [](const ProjectDocument& d, int i,
                    minihost::PluginGraph& g,
                    std::unordered_map<std::string, MH_NodeId>& id_to_node,
                    LoadedProject&) {
        const auto& s = d.midi_transposes[(size_t) i];
        MH_MidiProcessorParams p{};
        p.op                  = MH_MIDI_OP_TRANSPOSE;
        p.transpose_semitones = s.semitones;
        id_to_node[s.id.toStdString()] = addProcessor(g, s.id, p);
    };
    return e;
}

NodeKindEntry makeMidiVelocityCurve()
{
    NodeKindEntry e;
    e.kind_string = "midi_velocity_curve";
    e.colour      = palette::kMidi;
    e.count       = count_of  <&ProjectDocument::midi_velocity_curves>;
    e.id_at       = id_of     <&ProjectDocument::midi_velocity_curves>;
    e.erase_by_id = erase_of  <&ProjectDocument::midi_velocity_curves>;
    e.is_midi_source = true;
    e.is_midi_sink   = true;
    e.menu_label  = "Add MIDI Velocity Curve";

    e.parse = [](const juce::var& n, const juce::String& id,
                 ProjectDocument& d, const juce::File& project_dir) {
        project::MidiVelocityCurveNodeSpec s;
        s.id    = id;
        s.gamma = (float) prop_double(n, "gamma", 1.0);
        d.midi_velocity_curves.push_back(std::move(s));
    };
    e.serialize_all = [](const ProjectDocument& d,
                         NodeKindEntry::PushNodeFn& push) {
        for (const auto& n : d.midi_velocity_curves) {
            auto* o = new juce::DynamicObject();
            o->setProperty("gamma", (double) n.gamma);
            push(o, "midi_velocity_curve", n.id);
        }
    };

    e.canvas_info = [](const ProjectDocument& d, int i) {
        const auto& s = d.midi_velocity_curves[(size_t) i];
        return CanvasNodeInfo{
            s.id + "\n(vel gamma " + juce::String(s.gamma, 2) + ")",
            1, 1
        };
    };
    e.channels_for = [](const ProjectDocument&, int, bool){ return -1; };

    e.menu_add = [](ProjectDocument& d) {
        project::MidiVelocityCurveNodeSpec s;
        s.id = uniqueId(d, "mvel");
        d.midi_velocity_curves.push_back(std::move(s));
    };
    e.dialog_title = [](const ProjectDocument&, int) {
        return juce::String("MIDI velocity curve (gamma)");
    };
    e.dialog_emit = [](const ProjectDocument& d, int i,
                       juce::AlertWindow& aw) {
        const auto& s = d.midi_velocity_curves[(size_t) i];
        aw.addTextEditor("gamma", juce::String(s.gamma, 4),
                         "gamma (1.0 = identity, <1 = compress)");
    };
    e.dialog_apply = [](ProjectDocument& d, int i, juce::AlertWindow& aw,
                        const juce::String& new_id,
                        NodeKindEntry::RenameFn& rename) {
        auto& s = d.midi_velocity_curves[(size_t) i];
        if (s.id != new_id) { rename(s.id, new_id); s.id = new_id; }
        s.gamma = std::max(0.01f, read_float(aw, "gamma", s.gamma));
    };

    e.load_one = [](const ProjectDocument& d, int i,
                    minihost::PluginGraph& g,
                    std::unordered_map<std::string, MH_NodeId>& id_to_node,
                    LoadedProject&) {
        const auto& s = d.midi_velocity_curves[(size_t) i];
        MH_MidiProcessorParams p{};
        p.op             = MH_MIDI_OP_VELOCITY_CURVE;
        p.velocity_gamma = s.gamma;
        id_to_node[s.id.toStdString()] = addProcessor(g, s.id, p);
    };
    return e;
}

NodeKindEntry makeMidiMerge()
{
    NodeKindEntry e;
    e.kind_string = "midi_merge";
    e.colour      = palette::kMidi;
    e.count       = count_of  <&ProjectDocument::midi_merges>;
    e.id_at       = id_of     <&ProjectDocument::midi_merges>;
    e.erase_by_id = erase_of  <&ProjectDocument::midi_merges>;
    e.is_midi_source = true;
    e.is_midi_sink   = true;
    e.menu_label  = "Add MIDI Merge (2 in)";

    e.parse = [](const juce::var& n, const juce::String& id,
                 ProjectDocument& d, const juce::File& project_dir) {
        project::MidiMergeNodeSpec s;
        s.id         = id;
        s.num_inputs = prop_int(n, "num_inputs", 2);
        d.midi_merges.push_back(std::move(s));
    };
    e.serialize_all = [](const ProjectDocument& d,
                         NodeKindEntry::PushNodeFn& push) {
        for (const auto& n : d.midi_merges) {
            auto* o = new juce::DynamicObject();
            o->setProperty("num_inputs", n.num_inputs);
            push(o, "midi_merge", n.id);
        }
    };

    e.canvas_info = [](const ProjectDocument& d, int i) {
        const auto& s = d.midi_merges[(size_t) i];
        return CanvasNodeInfo{
            s.id + "\n(merge " + juce::String(s.num_inputs) + ")",
            s.num_inputs, 1
        };
    };
    e.channels_for = [](const ProjectDocument&, int, bool){ return -1; };

    e.menu_add = [](ProjectDocument& d) {
        project::MidiMergeNodeSpec s;
        s.id         = uniqueId(d, "mmerge");
        s.num_inputs = 2;
        d.midi_merges.push_back(std::move(s));
    };
    e.dialog_title = [](const ProjectDocument&, int) {
        return juce::String("MIDI merge (multi-source fan-in)");
    };
    e.dialog_emit = [](const ProjectDocument& d, int i,
                       juce::AlertWindow& aw) {
        const auto& s = d.midi_merges[(size_t) i];
        aw.addTextEditor("num_inputs", juce::String(s.num_inputs),
                         "number of MIDI input ports");
    };
    e.dialog_apply = [](ProjectDocument& d, int i, juce::AlertWindow& aw,
                        const juce::String& new_id,
                        NodeKindEntry::RenameFn& rename) {
        auto& s = d.midi_merges[(size_t) i];
        if (s.id != new_id) { rename(s.id, new_id); s.id = new_id; }
        s.num_inputs = std::max(2, read_int(aw, "num_inputs", s.num_inputs));
    };

    e.load_one = [](const ProjectDocument& d, int i,
                    minihost::PluginGraph& g,
                    std::unordered_map<std::string, MH_NodeId>& id_to_node,
                    LoadedProject&) {
        const auto& s = d.midi_merges[(size_t) i];
        char err[256] = {0};
        auto nid = mh_graph_add_midi_merge(
            g.handle(), s.num_inputs, err, sizeof(err));
        if (nid < 0)
            throw project::ProjectError(("midi_merge " + s.id + ": "
                + juce::String(static_cast<const char*>(err))).toStdString());
        id_to_node[s.id.toStdString()] = nid;
    };
    return e;
}

} // namespace

//============================================================
// Registry
//
// The order of this list defines the canonical iteration order
// shared by parse, serialize, rebuildLayout, mapCanvasIndex, etc.
//
// Notes on ordering:
//   - Audio inputs (input, device_input, metronome) come before
//     plugins so input_buffers[] is laid out predictably.
//   - Audio outputs (output, device_output, meter) come after
//     plugins for the same reason on output_buffers[].
//   - The relative order of MIDI / routing / processor kinds is
//     arbitrary, but is canonicalized here so save / load
//     round-trips are byte-stable.
//============================================================

const std::vector<NodeKindEntry>& nodeRegistry()
{
    static const std::vector<NodeKindEntry> kRegistry = [] {
        std::vector<NodeKindEntry> v;
        v.push_back(makeInput());
        v.push_back(makePlugin());
        v.push_back(makeMix());
        v.push_back(makeOutput());
        v.push_back(makeMidiInput());
        v.push_back(makeMidiOutput());
        v.push_back(makeDeviceOutput());
        v.push_back(makeDeviceInput());
        v.push_back(makeMeter());
        v.push_back(makeScope());
        v.push_back(makeMidiMonitor());
        v.push_back(makeGain());
        v.push_back(makeBus());
        v.push_back(makeAudioPort<&ProjectDocument::audio_inlets>("audio_inlet", true));
        v.push_back(makeAudioPort<&ProjectDocument::audio_outlets>("audio_outlet", false));
        v.push_back(makePickChannel());
        v.push_back(makeMergeChannels());
        v.push_back(makeMetronome());
        v.push_back(makeDelay());
        v.push_back(makeTestSignal());
        v.push_back(makeMidiClock());
        v.push_back(makeSequencer());
        v.push_back(makeStepSequencer());
        v.push_back(makeMidiFilter());
        v.push_back(makeMidiTranspose());
        v.push_back(makeMidiVelocityCurve());
        v.push_back(makeMidiChannelMap());
        v.push_back(makeMidiCcMap());
        v.push_back(makeMidiMerge());
        v.push_back(makeMidiPort<&ProjectDocument::midi_inlets>("midi_inlet", true));
        v.push_back(makeMidiPort<&ProjectDocument::midi_outlets>("midi_outlet", false));
        return v;
    }();
    return kRegistry;
}

const NodeKindEntry* findKind(const juce::String& kind_string)
{
    for (const auto& e : nodeRegistry())
        if (e.kind_string == kind_string) return &e;
    return nullptr;
}

int totalNodeCount(const project::ProjectDocument& doc)
{
    int total = 0;
    for (const auto& e : nodeRegistry())
        total += e.count(doc);
    return total;
}

bool idInUse(const project::ProjectDocument& doc, const juce::String& id)
{
    for (const auto& e : nodeRegistry())
    {
        const int c = e.count ? e.count(doc) : 0;
        for (int i = 0; i < c; ++i)
            if (e.id_at(doc, i) == id) return true;
    }
    return false;
}

CanvasNodeLookup mapCanvasIndex(const project::ProjectDocument& doc,
                                int canvas_node_index)
{
    int cursor = 0;
    for (const auto& e : nodeRegistry())
    {
        const int n = e.count(doc);
        if (canvas_node_index < cursor + n)
            return { &e, canvas_node_index - cursor };
        cursor += n;
    }
    return {};
}

} // namespace minihost_desktop
