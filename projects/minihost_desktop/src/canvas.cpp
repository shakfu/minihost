// canvas.cpp -- see canvas.h for design.

#include "canvas.h"
#include "chain_library.h"
#include "quick_add.h"
#include "step_editor.h"
#include "sequencer.h"

#include "minihost_audiofile.h"
#include "node_registry.h"
#include "plugin_scanner.h"

#include <algorithm>
#include <cmath>

namespace minihost_desktop {

namespace {

juce::Colour kindColour(const juce::String& kind)
{
    if (const auto* entry = findKind(kind)) return entry->colour;
    return juce::Colour(0xff8a9bb0);
}

const juce::Colour kCanvasBg   (0xff1a1b1e);
const juce::Colour kGridDot    (0xff2c2e33);
const juce::Colour kNodeBody   (0xff2a2c31);
const juce::Colour kWell       (0xff141518);  // meter and sequencer strips
const juce::Colour kSubtitle   (0xffaab0b8);
const juce::Colour kPort       (0xffd4d8de);
const juce::Colour kMidiColour (0xffb98be0);  // MIDI edges, ports, nodes
const juce::Colour kSelection  (0xffffffff);
const juce::Colour kProblem    (0xffe5534b);
const juce::Colour kInsert     (0xff4fc3f7);  // cable a dragged node will join
constexpr float    kCorner     = 6.0f;

bool hasExtension(const juce::String& path, const juce::StringArray& exts)
{
    return exts.contains(juce::File(path).getFileExtension().toLowerCase());
}

const juce::StringArray& audioExtensions()
{ static const juce::StringArray e{ ".wav", ".flac", ".mp3", ".ogg" }; return e; }
const juce::StringArray& midiExtensions()
{ static const juce::StringArray e{ ".mid", ".midi" }; return e; }
const juce::StringArray& pluginExtensions()
{ static const juce::StringArray e{ ".vst3", ".component", ".lv2", ".clap" }; return e; }

// Clears a flag for a scope: rebuilds that restore or reparse a document
// must not move its nodes into the open chain.
struct FlagOff
{
    explicit FlagOff(bool& f) : f_(f), old_(f) { f_ = false; }
    ~FlagOff() { f_ = old_; }
    bool& f_;
    bool  old_;
};

// "fx_12" -> "fx"; the prefix for a pasted node's fresh id.
juce::String idStem(const juce::String& id, const juce::String& fallback)
{
    auto stem = id.trimCharactersAtEnd("0123456789").trimCharactersAtEnd("_");
    return stem.isEmpty() ? fallback : stem;
}

// One MIDI event as a line of the monitor: time, kind, channel, data.
juce::String describeMidi(const project::LoadedProject::MonitorEvent& e, double sr)
{
    const int hi = e.status & 0xF0;
    const juce::String ch = "ch" + juce::String((e.status & 0x0F) + 1) + " ";
    juce::String what;
    switch (hi)
    {
    case 0x80: what = "note off " + ch + juce::String(e.data1) + " v" + juce::String(e.data2); break;
    case 0x90: what = (e.data2 > 0 ? "note on  " : "note off ") + ch
                    + juce::String(e.data1) + " v" + juce::String(e.data2); break;
    case 0xA0: what = "poly AT  " + ch + juce::String(e.data1) + " " + juce::String(e.data2); break;
    case 0xB0: what = "CC       " + ch + "#" + juce::String(e.data1) + " = " + juce::String(e.data2); break;
    case 0xC0: what = "program  " + ch + juce::String(e.data1); break;
    case 0xD0: what = "chan AT  " + ch + juce::String(e.data1); break;
    case 0xE0: what = "bend     " + ch + juce::String(((e.data2 << 7) | e.data1) - 8192); break;
    default:   what = "system   0x" + juce::String::toHexString((int) e.status).toUpperCase(); break;
    }
    return juce::String((double) e.frame / std::max(1.0, sr), 3) + " s  " + what;
}

class MidiMonitorWindow : public juce::DocumentWindow, private juce::Timer
{
public:
    MidiMonitorWindow(const juce::String& id, std::function<juce::String()> text)
        : juce::DocumentWindow("MIDI monitor: " + id, juce::Colour(0xff1e2024),
                               juce::DocumentWindow::closeButton),
          text_(std::move(text))
    {
        editor_.setMultiLine(true);
        editor_.setReadOnly(true);
        editor_.setFont(juce::Font(juce::FontOptions(
            juce::Font::getDefaultMonospacedFontName(), 12.0f, juce::Font::plain)));
        setUsingNativeTitleBar(true);
        setContentNonOwned(&editor_, false);
        setResizable(true, false);
        centreWithSize(380, 420);
        refresh();
        startTimerHz(10);
    }
    ~MidiMonitorWindow() override { clearContentComponent(); }
    void closeButtonPressed() override { setVisible(false); }

private:
    void timerCallback() override { if (isVisible()) refresh(); }
    void refresh()
    {
        auto t = text_();
        if (t == last_) return;
        last_ = t;
        editor_.setText(t, false);
        editor_.moveCaretToEnd();
    }
    juce::TextEditor               editor_;
    std::function<juce::String()>  text_;
    juce::String                   last_;
};

// A scope's view at any size. The canvas owns the data; this repaints it.
class ScopeWindow : public juce::DocumentWindow, private juce::Timer
{
public:
    using Painter = std::function<void(juce::Graphics&, juce::Rectangle<float>)>;
    ScopeWindow(const juce::String& id, Painter paint)
        : juce::DocumentWindow("Scope: " + id, juce::Colour(0xff1e2024),
                               juce::DocumentWindow::closeButton),
          view_(std::move(paint))
    {
        setUsingNativeTitleBar(true);
        setContentNonOwned(&view_, false);
        setResizable(true, false);
        centreWithSize(640, 320);
        startTimerHz(30);
    }
    ~ScopeWindow() override { clearContentComponent(); }
    void closeButtonPressed() override { setVisible(false); }

private:
    struct View : juce::Component
    {
        explicit View(Painter p) : paint_fn(std::move(p)) {}
        void paint(juce::Graphics& g) override
        {
            g.fillAll(juce::Colour(0xff1e2024));
            paint_fn(g, getLocalBounds().toFloat().reduced(8.0f));
        }
        Painter paint_fn;
    };
    void timerCallback() override { if (isVisible()) view_.repaint(); }
    View view_;
};

} // namespace

// Invisible stand-in for one painted node: a focusable, accessible child
// at the node's bounds. It takes no mouse clicks; the canvas handles those.
class NodeProxy : public juce::Component
{
public:
    NodeProxy(CanvasComponent& c, juce::String id) : canvas_(c), id_(std::move(id))
    {
        setInterceptsMouseClicks(false, false);
        setWantsKeyboardFocus(true);
        setAccessible(true);
    }

    const juce::String& id() const { return id_; }

    void focusGained(FocusChangeType) override
    {
        if (canvas_.selection_ != juce::StringArray{ id_ })
            canvas_.selectOnly(id_);
    }

    bool keyPressed(const juce::KeyPress& key) override
    { return canvas_.keyPressed(key); }

    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override
    {
        using T = juce::AccessibilityActionType;
        juce::AccessibilityActions actions;
        actions.addAction(T::press, [this] {
            canvas_.selectOnly(id_);
            canvas_.keyPressed(juce::KeyPress(juce::KeyPress::returnKey));
        });
        actions.addAction(T::showMenu, [this] {
            const int i = canvas_.indexOf(id_);
            if (i >= 0) canvas_.showNodeMenu(i, getScreenBounds().getCentre());
        });
        actions.addAction(T::focus, [this] { grabKeyboardFocus(); });
        return std::make_unique<juce::AccessibilityHandler>(
            *this, juce::AccessibilityRole::group, std::move(actions));
    }

private:
    CanvasComponent& canvas_;
    juce::String     id_;
};

CanvasComponent::CanvasComponent()
{
    setOpaque(true);
    setWantsKeyboardFocus(true);
    setFocusContainerType(FocusContainerType::keyboardFocusContainer);
    setTitle("Project graph");
    setDescription("Nodes and the cables between them. Tab moves between nodes.");
}

CanvasComponent::~CanvasComponent() = default;

CanvasComponent::Clipboard& CanvasComponent::clipboard()
{
    static Clipboard c;
    return c;
}

void CanvasComponent::setDocument(project::ProjectDocument* doc)
{
    doc_ = doc;
    scope_.clear();
    drag_kind_      = DragKind::None;
    dragging_node_  = -1;
    selection_.clear();
    selected_edge_  = -1;
    add_at_.reset();
    pending_plugin_at_.reset();
    known_ids_.clear();
    quick_add_.reset();
    // A different document starts with a clean history; the old undo
    // stack refers to the previous document's state.
    undo_history_.clear();
    // An edit notification still pending belongs to the old document.
    cancelPendingUpdate();
    rebuildLayout();
    zoom_   = 1.0f;
    offset_ = {};
    fit_pending_ = true;
    resized();
    repaint();
    notifySelection();
}

void CanvasComponent::recordUndo()
{
    if (doc_ == nullptr) return;
    if (undo_group_depth_ > 0)
    {
        if (undo_group_recorded_) return;
        undo_group_recorded_ = true;
    }
    undo_history_.snapshot(*doc_);
    triggerAsyncUpdate();
}

bool CanvasComponent::undo()
{
    if (doc_ == nullptr) return false;
    if (!undo_history_.undo(*doc_)) return false;
    FlagOff no_adopt(adopting_);
    selected_edge_ = -1;
    drag_kind_     = DragKind::None;
    dragging_node_ = -1;
    rebuildLayout();
    repaint();
    if (on_document_edited_) on_document_edited_();
    notifySelection();
    return true;
}

bool CanvasComponent::redo()
{
    if (doc_ == nullptr) return false;
    if (!undo_history_.redo(*doc_)) return false;
    FlagOff no_adopt(adopting_);
    selected_edge_ = -1;
    drag_kind_     = DragKind::None;
    dragging_node_ = -1;
    rebuildLayout();
    repaint();
    if (on_document_edited_) on_document_edited_();
    notifySelection();
    return true;
}

void CanvasComponent::rebuildLayout()
{
    nodes_.clear();
    edges_.clear();
    if (doc_ == nullptr) { syncProxies(); return; }
    if (std::none_of(doc_->chains.begin(), doc_->chains.end(),
                     [this](const project::ChainSpec& c) { return c.id == scope_; }))
        scope_.clear();

    // Walk every kind in canonical registry order; each entry's
    // canvas_info supplies the node label + port counts.
    for (const auto& entry : nodeRegistry())
    {
        const int c = entry.count(*doc_);
        for (int i = 0; i < c; ++i)
        {
            const auto info = entry.canvas_info(*doc_, i);
            NodeLayout n;
            n.id    = entry.id_at(*doc_, i);
            n.kind  = entry.kind_string;
            n.label = info.label;
            n.num_input_ports  = info.num_input_ports;
            n.num_output_ports = info.num_output_ports;
            n.midi_in          = info.midi_input_port;
            if (chains::isPortKind(n.kind)) n.port_dir = n.kind.endsWith("inlet") ? 1 : -1;
            const int slots = n.num_input_ports + (n.midi_in ? 1 : 0);
            n.bounds = juce::Rectangle<float>(
                0, 0, kNodeWidth,
                std::max(minNodeHeight(n.kind), kHeaderHeight + kPortPitch * (float) slots + 6.0f));
            if (entry.visual_size.x > 0.0f)
            {
                // The saved size, else the kind's default; never below the
                // minimum or the height the ports need.
                n.visual = true;
                auto size = entry.visual_size;
                bool saved = false;
                if (auto it = doc_->layout.find(n.id.toStdString());
                    it != doc_->layout.end() && it->second.w > 0.0f && it->second.h > 0.0f)
                { size = { it->second.w, it->second.h }; saved = true; }
                n.bounds.setSize(std::max(kVisualMinWidth, size.x),
                                 std::max(minVisualHeight(n), size.y));
                if (n.kind == "step_sequencer")
                {
                    // Square cells: the height follows the width and the lanes.
                    if (!saved) n.bounds.setWidth(gridNaturalWidth(n));
                    n.bounds.setHeight(gridHeightFor(n, n.bounds.getWidth()));
                }
            }
            nodes_.push_back(std::move(n));
        }
    }

    // At the top, each chain is one box; its port nodes are the box's
    // pins, top to bottom as placed inside it (chains::pinY).
    const int registry_count = (int) nodes_.size();
    for (int i = 0; i < registry_count; ++i)
        nodes_[(size_t) i].shown = chainOf(nodes_[(size_t) i].id) == scope_;
    for (const auto& c : doc_->chains)
    {
        if (scope_.isNotEmpty()) break;
        NodeLayout b;
        bool any = false;
        for (int i = 0; i < registry_count; ++i)
        {
            const auto& m = nodes_[(size_t) i];
            if (chainOf(m.id) != c.id) continue;
            any = true;
            if (m.port_dir != 0) (m.port_dir > 0 ? b.ins : b.outs).push_back(i);
        }
        if (!any) continue;
        for (auto* list : { &b.ins, &b.outs })
            std::stable_sort(list->begin(), list->end(), [this](int x, int y) {
                return chains::pinY(doc_->layout, nodes_[(size_t) x].id)
                     < chains::pinY(doc_->layout, nodes_[(size_t) y].id);
            });
        b.id    = c.id;
        b.kind  = "chain";
        b.label = c.id + "\n(" + (c.source.isNotEmpty() ? "chain " + c.source : juce::String("chain")) + ")";
        const int box = (int) nodes_.size();
        for (size_t k = 0; k < b.ins.size(); ++k)  { nodes_[(size_t) b.ins[k]].box = box;  nodes_[(size_t) b.ins[k]].slot = (int) k; }
        for (size_t k = 0; k < b.outs.size(); ++k) { nodes_[(size_t) b.outs[k]].box = box; nodes_[(size_t) b.outs[k]].slot = (int) k; }
        const auto slots = (float) std::max(b.ins.size(), b.outs.size());
        b.bounds = { 0, 0, kNodeWidth, std::max(kNodeHeight, kHeaderHeight + kPortPitch * slots + 6.0f) };
        nodes_.push_back(std::move(b));
    }

    std::unordered_map<std::string, int> id_to_idx;
    for (size_t i = 0; i < nodes_.size(); ++i)
        id_to_idx[nodes_[i].id.toStdString()] = (int) i;

    for (size_t i = 0; i < doc_->edges.size(); ++i)
    {
        const auto& e = doc_->edges[i];
        auto src_it = id_to_idx.find(e.src.toStdString());
        auto dst_it = id_to_idx.find(e.dst.toStdString());
        if (src_it == id_to_idx.end() || dst_it == id_to_idx.end())
            continue;
        EdgeLayout edge{ src_it->second, dst_it->second, e.dst_port,
                         (int) i, e.kind, {} };
        edges_.push_back(edge);
    }

    // Nodes this canvas has not shown before: added by an edit (not a
    // freshly loaded document). They go where the user asked, if they
    // did, and become the selection.
    juce::StringArray fresh;
    if (!known_ids_.empty())
        for (const auto& n : nodes_)
            if (std::find(known_ids_.begin(), known_ids_.end(), n.id) == known_ids_.end())
                fresh.add(n.id);
    if (add_at_.has_value())
    {
        for (int k = 0; k < fresh.size(); ++k)
            storePosition(fresh[k], { add_at_->x + 24.0f * (float) k,
                                      add_at_->y + 24.0f * (float) k });
        add_at_.reset();
    }
    if (adopting_ && scope_.isNotEmpty())
    {
        juce::StringArray stray;
        for (const auto& id : fresh)
            if (chainOf(id) != scope_) stray.add(id);
        if (!stray.isEmpty()) { adoptIntoScope(stray); return; }
    }

    autoPositionNodes();
    findProblems();

    // Draw the edges of the open scope: at the top, those that reach a
    // chain's pins but not those inside it.
    auto drawable = [this](int i) { return nodes_[(size_t) i].shown || nodes_[(size_t) i].box >= 0; };
    edges_.erase(std::remove_if(edges_.begin(), edges_.end(), [&](const EdgeLayout& e) {
        const auto c = chainOf(nodes_[(size_t) e.src_node_index].id);
        return !drawable(e.src_node_index) || !drawable(e.dst_node_index)
            || (scope_.isEmpty() && c.isNotEmpty() && c == chainOf(nodes_[(size_t) e.dst_node_index].id));
    }), edges_.end());

    known_ids_.clear();
    known_ids_.push_back({});  // non-empty marks "a document is shown"
    for (const auto& n : nodes_) known_ids_.push_back(n.id);

    // Keep selected ids that still exist; select what was just added.
    juce::StringArray sel;
    for (const auto& id : selection_)
        if (indexOf(id) >= 0) sel.add(id);
    if (!fresh.isEmpty()) sel = fresh;
    const bool changed = sel != selection_;
    selection_ = sel;
    if (selected_edge_ >= (int) edges_.size()) selected_edge_ = -1;
    syncProxies();
    if (changed) notifySelection();
}
void CanvasComponent::autoPositionNodes()
{
    const int N = (int) nodes_.size();
    std::vector<int> column(N, 0);
    std::vector<std::vector<int>> predecessors(N);
    for (const auto& e : edges_)
        predecessors[(size_t) e.dst_node_index].push_back(e.src_node_index);

    bool changed = true;
    int  rounds  = 0;
    while (changed && rounds++ < N + 1)
    {
        changed = false;
        for (int i = 0; i < N; ++i)
        {
            int needed = 0;
            for (int p : predecessors[(size_t) i])
                needed = std::max(needed, column[(size_t) p] + 1);
            if (column[(size_t) i] != needed)
            {
                column[(size_t) i] = needed;
                changed = true;
            }
        }
    }

    // Saved positions first; the rest take the next free slot in their
    // column, so a node added to a laid-out project does not land on one.
    std::vector<bool> placed(N, false);
    for (int i = 0; i < N && doc_ != nullptr; ++i)
    {
        auto it = doc_->layout.find(nodes_[(size_t) i].id.toStdString());
        if (it == doc_->layout.end()) continue;
        nodes_[(size_t) i].bounds.setPosition(it->second.x, it->second.y);
        placed[(size_t) i] = true;
    }
    auto occupied = [&](const juce::Rectangle<float>& r) {
        for (int j = 0; j < N; ++j)
            if (placed[(size_t) j]
                && nodes_[(size_t) j].bounds.expanded(8.0f).intersects(r))
                return true;
        return false;
    };
    std::unordered_map<int, int> next_row_for_column;
    for (int i = 0; i < N; ++i)
    {
        if (placed[(size_t) i] || nodes_[(size_t) i].kind == "chain") continue;
        auto& b = nodes_[(size_t) i].bounds;
        const int col = column[(size_t) i];
        int& row = next_row_for_column[col];
        do
            b.setPosition(kCanvasPadding + col * kColumnWidth,
                          kCanvasPadding + row++ * kRowHeight);
        while (occupied(b));
        placed[(size_t) i] = true;
    }
    // A chain box without a saved place goes where its nodes are.
    for (int i = 0; i < N; ++i)
    {
        if (placed[(size_t) i]) continue;
        juce::Rectangle<float> r;
        for (const auto& m : nodes_)
            if (chainOf(m.id) == nodes_[(size_t) i].id)
                r = r.isEmpty() ? m.bounds : r.getUnion(m.bounds);
        nodes_[(size_t) i].bounds.setPosition(r.isEmpty() ? juce::Point<float>(kCanvasPadding, kCanvasPadding)
                                                          : r.getPosition());
    }
}

void CanvasComponent::findProblems()
{
    // The graph compiler requires every input port of a non-plugin node
    // to be fed (plugins get silence on an unwired port), and an audio
    // edge's channel counts to match.
    auto channels = [&](int idx, bool out) {
        const auto lk = mapCanvasIndex(*doc_, idx);
        return lk.entry ? lk.entry->channels_for(*doc_, lk.spec_index, out) : -1;
    };
    for (int i = 0; i < (int) nodes_.size(); ++i)
    {
        auto& n = nodes_[(size_t) i];
        if (chains::isPortKind(n.kind) && chainOf(n.id).isEmpty())
            n.problems.add("A port works only inside a chain.");
        // Plugins and chain ports with no cable in get silence.
        if (n.kind == "plugin" || n.port_dir != 0) continue;
        for (int port = 0; port < n.num_input_ports; ++port)
        {
            const bool fed = std::any_of(edges_.begin(), edges_.end(),
                [&](const EdgeLayout& e) { return e.dst_node_index == i && e.dst_port == port; });
            if (fed) continue;
            n.missing_inputs.push_back(port);
            n.problems.add(n.num_input_ports == 1
                ? juce::String("Input is not connected.")
                : "Input " + juce::String(port + 1) + " is not connected.");
        }
    }
    for (auto& e : edges_)
    {
        if (e.kind != project::EdgeKind::Audio) continue;
        const int out_ch = channels(e.src_node_index, true);
        const int in_ch  = channels(e.dst_node_index, false);
        if (out_ch < 0 || in_ch < 0 || out_ch == in_ch) continue;
        e.problem = juce::String(out_ch) + "ch > " + juce::String(in_ch) + "ch";
        auto& dst = nodes_[(size_t) e.dst_node_index];
        dst.problems.add(nodes_[(size_t) e.src_node_index].id + " sends "
                         + juce::String(out_ch) + " channels; this input takes "
                         + juce::String(in_ch) + ".");
    }
    // A chain box lists its nodes' problems.
    for (auto& b : nodes_)
        if (b.kind == "chain")
            for (const auto& m : nodes_)
                if (chainOf(m.id) == b.id)
                    for (const auto& line : m.problems)
                        b.problems.add(m.id.fromFirstOccurrenceOf("/", false, false) + ": " + line);
}

void CanvasComponent::resized()
{
    if (fit_pending_ && !getLocalBounds().isEmpty())
    {
        fit_pending_ = false;
        // Saved layouts open at 100% when they fit; only zoom out when not.
        const auto content = contentBounds().toFloat();
        if (content.getRight() > (float) getWidth()
            || content.getBottom() > (float) getHeight())
            fitToView();
    }
    syncProxies();
}

void CanvasComponent::fitToView()
{
    juce::Rectangle<float> r;
    for (const auto& n : nodes_)
        if (n.shown) r = r.isEmpty() ? n.bounds : r.getUnion(n.bounds);
    if (r.isEmpty() || getLocalBounds().isEmpty()) { resetZoom(); return; }
    r = r.expanded(kCanvasPadding);
    zoom_ = juce::jlimit(kMinZoom, 1.0f,
                         std::min((float) getWidth() / r.getWidth(),
                                  (float) getHeight() / r.getHeight()));
    offset_ = getLocalBounds().getCentre().toFloat() - r.getCentre() * zoom_;
    syncProxies();
    repaint();
}

void CanvasComponent::zoomBy(float factor, juce::Point<float> anchor)
{
    const auto c = toCanvas(anchor);
    zoom_   = juce::jlimit(kMinZoom, kMaxZoom, zoom_ * factor);
    offset_ = anchor - c * zoom_;
    syncProxies();
    repaint();
}

void CanvasComponent::resetZoom()
{
    zoom_   = 1.0f;
    offset_ = {};
    syncProxies();
    repaint();
}

int CanvasComponent::indexOf(const juce::String& id) const
{
    for (int i = 0; i < (int) nodes_.size(); ++i)
        if (nodes_[(size_t) i].id == id) return i;
    return -1;
}

juce::Path CanvasComponent::edgePath(const EdgeLayout& e) const
{
    const auto p0 = outPos(e.src_node_index);
    const auto p1 = edgeEndPos(e);
    juce::Point<float> c0, c1;
    edgeCubic(p0, p1, c0, c1);
    juce::Path path;
    path.startNewSubPath(p0);
    path.cubicTo(c0, c1, p1);
    return path;
}

void CanvasComponent::paint(juce::Graphics& g)
{
    g.fillAll(kCanvasBg);

    if (doc_ == nullptr)
    {
        g.setColour(juce::Colours::grey);
        g.setFont(juce::FontOptions(14.0f));
        g.drawText("No project loaded.",
                   getLocalBounds(), juce::Justification::centred, false);
        return;
    }

    // Dot grid, so panning and zooming have a visible reference.
    if (zoom_ >= 0.5f)
    {
        g.setColour(kGridDot);
        const float step = kGrid * zoom_;
        const float x0 = std::fmod(offset_.x, step), y0 = std::fmod(offset_.y, step);
        for (float y = y0; y < (float) getHeight(); y += step)
            for (float x = x0; x < (float) getWidth(); x += step)
                g.fillRect(x, y, 1.5f, 1.5f);
    }

    if (nodes_.empty())
    {
        g.setColour(kSubtitle);
        g.setFont(juce::FontOptions(14.0f));
        g.drawText("Empty project. Double-click or press Cmd+K to add a node, "
                   "or drop audio, MIDI or plugin files here.",
                   getLocalBounds(), juce::Justification::centred, false);
        return;
    }

    g.addTransform(viewTransform());

    // Edges (under nodes).
    for (size_t i = 0; i < edges_.size(); ++i)
    {
        const auto& e = edges_[i];
        auto path = edgePath(e);
        const bool is_sel    = ((int) i == selected_edge_);
        const bool is_midi   = (e.kind == project::EdgeKind::Midi);
        const bool is_insert = ((int) i == insert_target_);
        auto col = is_midi ? kMidiColour : juce::Colour(0xff8f949c);
        if (e.problem.isNotEmpty()) col = kProblem;
        if (is_insert)              col = kInsert;
        if (is_sel)                 col = kSelection;
        g.setColour(col);
        juce::PathStrokeType stroke(is_sel || is_insert ? 2.5f : 1.6f);
        if (is_midi)
        {
            // Dashed stroke to read as MIDI even on grayscale displays.
            const float dashes[] = { 6.0f, 4.0f };
            stroke.createDashedStroke(path, path, dashes, 2);
        }
        g.strokePath(path, stroke);

        if (e.problem.isNotEmpty())
        {
            const auto mid = path.getPointAlongPath(path.getLength() * 0.5f);
            const juce::Rectangle<float> tag(mid.x - 32.0f, mid.y - 8.0f, 64.0f, 16.0f);
            g.setColour(kProblem);
            g.fillRoundedRectangle(tag, 8.0f);
            g.setColour(juce::Colours::white);
            g.setFont(juce::FontOptions(10.5f, juce::Font::bold));
            g.drawText(e.problem, tag, juce::Justification::centred, false);
        }
    }

    // In-progress connect drag.
    if (drag_kind_ == DragKind::ConnectingFromPort
        && connect_from_node_ >= 0)
    {
        const auto p0 = outPos(connect_from_node_);
        const auto p1 = connect_to_pos_;
        juce::Point<float> c0, c1;
        edgeCubic(p0, p1, c0, c1);
        juce::Path path;
        path.startNewSubPath(p0);
        path.cubicTo(c0, c1, p1);
        g.setColour(juce::Colour(0xffd0d000));
        const float dashes[2] = { 6.0f, 4.0f };
        juce::PathStrokeType stroke(1.6f);
        juce::Path dashed;
        stroke.createDashedStroke(dashed, path, dashes, 2);
        g.fillPath(dashed);
    }

    // Nodes: dark body, category-coloured header band, id as title, the
    // kind's detail as subtitle.
    for (int i = 0; i < (int) nodes_.size(); ++i)
    {
        const auto& n = nodes_[(size_t) i];
        if (!n.shown) continue;
        const auto accent = kindColour(n.kind);
        if (n.kind == "chain")
        {
            // A second outline behind the box marks a container.
            g.setColour(juce::Colour(0xff4a4d55));
            g.drawRoundedRectangle(n.bounds.translated(4.0f, 4.0f), kCorner, 1.0f);
        }
        g.setColour(kNodeBody);
        g.fillRoundedRectangle(n.bounds, kCorner);

        auto header = n.bounds.withHeight(kHeaderHeight);
        {
            juce::Graphics::ScopedSaveState s(g);
            g.reduceClipRegion(header.toNearestInt());
            g.setColour(accent.withMultipliedBrightness(0.55f));
            g.fillRoundedRectangle(n.bounds, kCorner);
        }
        g.setColour(accent);
        g.fillRect(header.removeFromBottom(2.0f));

        const bool sel = isSelected(i);
        g.setColour(sel ? kSelection : juce::Colour(0xff4a4d55));
        g.drawRoundedRectangle(n.bounds, kCorner, sel ? 2.0f : 1.0f);

        // label is "id\n(detail)" or "id\nplugin name". Inside a chain
        // the id is shown without the chain's prefix.
        auto title = n.label.upToFirstOccurrenceOf("\n", false, false);
        if (scope_.isNotEmpty()) title = title.fromFirstOccurrenceOf(scope_ + "/", false, false);
        const auto text  = n.bounds.reduced(10.0f, 0.0f);
        auto title_area  = text.withHeight(kHeaderHeight);
        if (!n.problems.isEmpty())
        {
            // "!" badge: the node would make the render fail.
            const auto badge = title_area.removeFromRight(14.0f)
                                         .withSizeKeepingCentre(12.0f, 12.0f);
            g.setColour(kProblem);
            g.fillEllipse(badge);
            g.setColour(juce::Colours::white);
            g.setFont(juce::FontOptions(10.0f, juce::Font::bold));
            g.drawText("!", badge, juce::Justification::centred, false);
        }
        g.setColour(juce::Colours::white);
        g.setFont(juce::FontOptions(12.0f, juce::Font::bold));
        g.drawFittedText(title, title_area.toNearestInt(),
                         juce::Justification::centredLeft, 1, 0.85f);
        auto sub_area = text.withTrimmedTop(kHeaderHeight + 2.0f).withHeight(14.0f);
        if (n.kind == "plugin")
        {
            // Latency (when any) and, while Live runs, CPU share.
            juce::StringArray stats;
            const int lat = latencyOf(n.id);
            if (lat > 0) stats.add(juce::String(lat) + " smp");
            const float load = loadOf(n.id);
            if (load >= 0.0f) stats.add(juce::String(juce::roundToInt(load * 100.0f)) + "%");
            if (automationLanesOf(n.id) > 0) stats.add("auto");
            if (!stats.isEmpty())
            {
                const auto s = stats.joinIntoString(" ");
                g.setColour(load >= 0.5f ? kProblem : kSubtitle.withAlpha(0.8f));
                g.setFont(juce::FontOptions(10.0f));
                g.drawText(s, sub_area.removeFromRight(6.0f * (float) s.length() + 4.0f),
                           juce::Justification::centredRight, false);
            }
        }
        g.setColour(kSubtitle);
        g.setFont(juce::FontOptions(11.0f));
        g.drawFittedText(subtitleOf(n.id), sub_area.toNearestInt(),
                         juce::Justification::centredLeft, 1, 0.85f);

        if (n.kind == "meter")        paintMeter(g, n);
        if (n.kind == "sequencer")    paintSequencerSteps(g, n);
        if (n.kind == "scope")        paintScope(g, n);
        if (n.kind == "step_sequencer") paintStepGrid(g, n);
        if (n.kind == "midi_monitor") paintMonitor(g, n);
        if (n.visual)                 paintResizeHandle(g, n);

        juce::Colour act_col;
        juce::String act_tag;
        if (nodeActivity(n, act_col, act_tag))
        {
            g.setColour(act_col);
            g.drawRoundedRectangle(n.bounds.expanded(3.0f), kCorner + 2.0f, 2.5f);
            // Tag pill straddling the top edge.
            const float w = 12.0f + (float) act_tag.length() * 7.0f;
            const juce::Rectangle<float> pill(n.bounds.getRight() - w - 6.0f,
                                              n.bounds.getY() - 9.0f, w, 16.0f);
            g.fillRoundedRectangle(pill, 8.0f);
            g.setColour(juce::Colours::white);
            g.setFont(juce::FontOptions(11.0f, juce::Font::bold));
            g.drawText(act_tag, pill, juce::Justification::centred, false);
        }

        // Ports: a dark ring keeps them visible against an edge's end. An
        // unconnected required input is a red ring.
        auto port = [&g](juce::Point<float> p, juce::Colour c, bool square) {
            const auto r = juce::Rectangle<float>(kPortRadius * 2, kPortRadius * 2)
                               .withCentre(p);
            g.setColour(c);
            if (square) g.fillRect(r); else g.fillEllipse(r);
            g.setColour(kCanvasBg);
            if (square) g.drawRect(r, 1.5f); else g.drawEllipse(r, 1.5f);
        };
        for (int k = 0; k < n.num_input_ports && drawsInput(n); ++k)
        {
            const bool missing = std::find(n.missing_inputs.begin(), n.missing_inputs.end(), k)
                              != n.missing_inputs.end();
            port(inputPortPos(n, k), missing ? kProblem : kPort, false);
        }
        if (drawsOutput(n))
            port(outputPortPos(n), kPort, false);
        if (n.midi_in)
            port(inputPortPos(n, kMidiPort), kMidiColour, true);
        // A chain's pins: MIDI square, an unfed inlet red.
        for (int side = 0; side < 2; ++side)
        {
            const auto& pins = side == 0 ? n.ins : n.outs;
            for (size_t k = 0; k < pins.size(); ++k)
            {
                const auto& pn = nodes_[(size_t) pins[k]];
                const bool midi = pn.kind.startsWith("midi_");
                port(boxPinPos(n, (int) k, side == 1),
                     midi ? kMidiColour : kPort, midi);
            }
        }
    }

    if (drag_kind_ == DragKind::Lasso && !lasso_.isEmpty())
    {
        g.setColour(kInsert.withAlpha(0.12f));
        g.fillRect(lasso_);
        g.setColour(kInsert.withAlpha(0.7f));
        g.drawRect(lasso_, 1.0f / zoom_);
    }

    if (scope_.isNotEmpty())
    {
        // The open chain's bar, in component coordinates.
        g.addTransform(viewTransform().inverted());
        auto bar = scopeBar();
        g.setColour(juce::Colour(0xf0222428));
        g.fillRect(bar);
        g.setColour(juce::Colour(0xff4a4d55));
        g.drawLine(bar.getX(), bar.getBottom(), bar.getRight(), bar.getBottom());
        juce::String source;
        for (const auto& c : doc_->chains) if (c.id == scope_) source = c.source;
        g.setFont(juce::FontOptions(12.0f, juce::Font::bold));
        g.setColour(kInsert);
        g.drawText("< Project", bar.removeFromLeft(80.0f).withTrimmedLeft(10.0f),
                   juce::Justification::centredLeft, false);
        g.setColour(juce::Colours::white);
        g.drawText("/  chain " + scope_ + (source.isNotEmpty() && source != scope_ ? "  (" + source + ")" : juce::String())
                       + "      Esc closes", bar, juce::Justification::centredLeft, true);
    }
}
juce::var CanvasComponent::nodeBounds() const
{
    auto* o = new juce::DynamicObject();
    for (const auto& n : nodes_)
        if (n.shown) o->setProperty(n.id, juce::Array<juce::var>{ n.bounds.getX(), n.bounds.getY(),
                                                     n.bounds.getWidth(),
                                                     n.bounds.getHeight() });
    return juce::var(o);
}

juce::Rectangle<int> CanvasComponent::contentBounds() const
{
    juce::Rectangle<float> r;
    for (const auto& n : nodes_)
        if (n.shown) r = r.isEmpty() ? n.bounds : r.getUnion(n.bounds);
    if (r.isEmpty()) return {};
    return r.withPosition(0.0f, 0.0f)
            .withSize(r.getRight() + kCanvasPadding, r.getBottom() + kCanvasPadding)
            .getSmallestIntegerContainer();
}

juce::Point<float> CanvasComponent::outputPortPos(const NodeLayout& n) const
{
    return { n.bounds.getRight(), n.bounds.withTrimmedTop(kHeaderHeight).getCentreY() };
}

juce::Point<float> CanvasComponent::boxPinPos(const NodeLayout& box, int slot, bool out) const
{
    const auto body  = box.bounds.withTrimmedTop(kHeaderHeight);
    const int  slots = (int) (out ? box.outs.size() : box.ins.size());
    return { out ? body.getRight() : body.getX(),
             body.getCentreY() + kPortPitch * ((float) slot - (float) (slots - 1) / 2.0f) };
}

juce::Point<float> CanvasComponent::outPos(int i) const
{
    const auto& n = nodes_[(size_t) i];
    return n.box >= 0 ? boxPinPos(nodes_[(size_t) n.box], n.slot, true) : outputPortPos(n);
}

juce::Point<float> CanvasComponent::edgeEndPos(const EdgeLayout& e) const
{
    const auto& dst = nodes_[(size_t) e.dst_node_index];
    if (dst.box >= 0) return boxPinPos(nodes_[(size_t) dst.box], dst.slot, false);
    const bool to_midi = e.kind == project::EdgeKind::Midi && dst.midi_in;
    return inputPortPos(dst, to_midi ? kMidiPort : e.dst_port);
}

juce::Point<float> CanvasComponent::inputPortPos(const NodeLayout& n,
                                                 int port) const
{
    // Audio ports, then the MIDI port, kPortPitch apart around the body's
    // centre.
    const auto body  = n.bounds.withTrimmedTop(kHeaderHeight);
    const int  slots = n.num_input_ports + (n.midi_in ? 1 : 0);
    const int  slot  = port == kMidiPort ? slots - 1 : port;
    return { body.getX(),
             body.getCentreY() + kPortPitch * ((float) slot - (float) (slots - 1) / 2.0f) };
}

void CanvasComponent::edgeCubic(juce::Point<float> p0, juce::Point<float> p1,
                                juce::Point<float>& c0, juce::Point<float>& c1) const
{
    const float dx = std::max(40.0f, std::abs(p1.x - p0.x) * 0.4f);
    c0 = { p0.x + dx, p0.y };
    c1 = { p1.x - dx, p1.y };
}

void CanvasComponent::feedMeter(const juce::String& id, int channel, float peak, double now)
{
    auto& m = meters_[id];
    const auto c = (size_t) channel;
    if (m.level_db.size() <= c)
    {
        m.level_db.resize(c + 1, kMeterFloorDb);
        m.hold_db.resize(c + 1, kMeterFloorDb);
        m.hold_at.resize(c + 1, 0.0);
        m.last_at.resize(c + 1, now);
    }
    const float db = juce::Decibels::gainToDecibels(peak, kMeterFloorDb);
    const float dt = (float) std::max(0.0, now - m.last_at[c]);
    m.last_at[c]  = now;
    m.level_db[c] = std::max(db, std::max(kMeterFloorDb, m.level_db[c] - 24.0f * dt));
    if (db >= m.hold_db[c] || now - m.hold_at[c] > 1.5)
    {
        m.hold_db[c] = std::max(db, m.level_db[c]);
        m.hold_at[c] = now;
    }
    if (peak >= 1.0f) m.clip = true;
}

float CanvasComponent::minNodeHeight(const juce::String& kind)
{
    if (kind == "midi_monitor") return 56.0f;
    return kNodeHeight;
}

void CanvasComponent::feedScope(const juce::String& id, int channels, const float* bin)
{
    auto& v = scopes_[id];
    if (v.channels != channels)
        v = ScopeView{ channels,
                       std::vector<float>((size_t) kScopeBins * (size_t) channels * 2, 0.0f),
                       0, 0 };
    std::copy_n(bin, channels * 2, v.bins.data() + (size_t) v.head * (size_t) channels * 2);
    v.head  = (v.head + 1) % kScopeBins;
    v.count = std::min(v.count + 1, kScopeBins);
}

void CanvasComponent::paintScope(juce::Graphics& g, const NodeLayout& n) const
{
    // Below the subtitle, clear of the resize handle.
    drawScopeView(g, n.bounds.withTrimmedTop(kHeaderHeight + 15.0f)
                             .withTrimmedBottom(kResizeHandle - 4.0f).reduced(8.0f, 4.0f),
                  n.id);
}

void CanvasComponent::drawScopeView(juce::Graphics& g, juce::Rectangle<float> area,
                                    const juce::String& id) const
{
    g.setColour(kWell);
    g.fillRect(area);
    const auto it = scopes_.find(id);
    if (it != scopes_.end() && it->second.count > 0)
    {
        const auto& v  = it->second;
        const float row = area.getHeight() / (float) std::max(1, v.channels);
        const float dx  = area.getWidth() / (float) kScopeBins;
        g.setColour(juce::Colour(0xff3aa84a));
        for (int b = 0; b < v.count; ++b)
        {
            // Oldest bin on the left; the newest is at the right edge.
            const int idx = (v.head - v.count + b + kScopeBins) % kScopeBins;
            const float x = area.getRight() - dx * (float) (v.count - b);
            for (int c = 0; c < v.channels; ++c)
            {
                const float* p  = v.bins.data() + ((size_t) idx * (size_t) v.channels + (size_t) c) * 2;
                const float mid = area.getY() + row * ((float) c + 0.5f);
                const float lo  = juce::jlimit(-1.0f, 1.0f, p[0]);
                const float hi  = juce::jlimit(-1.0f, 1.0f, p[1]);
                const float y0  = mid - hi * row * 0.5f;
                const float y1  = mid - lo * row * 0.5f;
                g.fillRect(x, y0, std::max(1.0f, dx), std::max(1.0f, y1 - y0));
            }
        }
    }
    g.setColour(juce::Colour(0xff4a4d55));
    g.drawRect(area, 1.0f);
}

void CanvasComponent::paintMonitor(juce::Graphics& g, const NodeLayout& n) const
{
    const auto it = monitors_.find(n.id);
    if (it == monitors_.end() || it->second.lines.isEmpty()) return;
    const auto line = n.bounds.reduced(10.0f, 4.0f).removeFromBottom(12.0f);
    g.setColour(kSubtitle);
    g.setFont(juce::FontOptions(10.0f));
    g.drawText(juce::String(it->second.total) + ": "
                   + it->second.lines[it->second.lines.size() - 1].fromFirstOccurrenceOf("s  ", false, false),
               line, juce::Justification::centredLeft, true);
}

juce::String CanvasComponent::monitorText(const juce::String& id) const
{
    const auto it = monitors_.find(id);
    if (it == monitors_.end()) return "No events yet. Events appear while Live runs.";
    return juce::String(it->second.total) + " events\n\n"
         + it->second.lines.joinIntoString("\n");
}

int CanvasComponent::hitTestResizeHandle(juce::Point<float> p) const
{
    for (int i = (int) nodes_.size() - 1; i >= 0; --i)
    {
        const auto& n = nodes_[(size_t) i];
        if (!n.shown) continue;
        if (n.visual && resizeHandle(n).contains(p)) return i;
        if (n.bounds.contains(p)) return -1;   // covered by a node on top
    }
    return -1;
}

float CanvasComponent::minVisualHeight(const NodeLayout& n) const
{
    const int slots = n.num_input_ports + (n.midi_in ? 1 : 0);
    return std::max(kVisualMinHeight, kHeaderHeight + kPortPitch * (float) slots + 6.0f);
}

void CanvasComponent::paintResizeHandle(juce::Graphics& g, const NodeLayout& n) const
{
    // Two diagonal strokes in the corner.
    const auto r = resizeHandle(n).reduced(3.0f);
    g.setColour(kSubtitle.withAlpha(0.6f));
    for (float k : { 0.0f, 0.5f })
        g.drawLine(r.getX() + r.getWidth() * k, r.getBottom(),
                   r.getRight(), r.getY() + r.getHeight() * k, 1.2f);
}

void CanvasComponent::storePosition(const juce::String& id, juce::Point<float> p)
{
    auto& pos = doc_->layout[id.toStdString()];
    pos.x = p.x;
    pos.y = p.y;
}

void CanvasComponent::openScopeWindow(const juce::String& id)
{
    auto& w = node_windows_[id];
    if (w == nullptr)
        w = std::make_unique<ScopeWindow>(id, [this, id](juce::Graphics& g, juce::Rectangle<float> a) {
            drawScopeView(g, a, id);
        });
    w->setVisible(true);
    w->toFront(true);
}

void CanvasComponent::openMonitorWindow(const juce::String& id)
{
    auto& w = node_windows_[id];
    if (w == nullptr)
        w = std::make_unique<MidiMonitorWindow>(id, [this, id] { return monitorText(id); });
    w->setVisible(true);
    w->toFront(true);
}

void CanvasComponent::paintMeter(juce::Graphics& g, const NodeLayout& n) const
{
    int ch = 2;
    for (const auto& m : doc_->meters)
        if (m.id == n.id) ch = m.channels;
    auto box = nodeStrip(n);
    const auto it = meters_.find(n.id);
    const MeterView* mv = it == meters_.end() ? nullptr : &it->second;

    // Clip light at the right end of the strip.
    const auto light = box.removeFromRight(box.getHeight()).reduced(0.5f);
    box.removeFromRight(2.0f);
    g.setColour(mv != nullptr && mv->clip ? kProblem : kWell);
    g.fillRect(light);

    g.setColour(kWell);
    g.fillRect(box);
    auto frac = [](float db) {
        return juce::jlimit(0.0f, 1.0f, (db - kMeterFloorDb) / -kMeterFloorDb);
    };
    const float row_h = box.getHeight() / (float) std::max(1, ch);
    for (int c = 0; mv != nullptr && c < std::min(ch, (int) mv->level_db.size()); ++c)
    {
        const float db = mv->level_db[(size_t) c];
        const float y  = box.getY() + (float) c * row_h + 0.5f;
        const float h  = std::max(1.0f, row_h - 1.0f);
        if (db > kMeterFloorDb)
        {
            g.setColour(db < -12.0f ? juce::Colour(0xff3aa84a)     // green
                      : db < -3.0f  ? juce::Colour(0xffd0c020)     // yellow
                      :               juce::Colour(0xffd03030));   // red
            g.fillRect(box.getX(), y, box.getWidth() * frac(db), h);
        }
        const float hold = mv->hold_db[(size_t) c];
        if (hold > kMeterFloorDb)
        {
            g.setColour(juce::Colours::white);
            g.fillRect(box.getX() + box.getWidth() * frac(hold) - 1.0f, y, 1.5f, h);
        }
    }
    g.setColour(juce::Colour(0xff4a4d55));
    g.drawRect(box, 1.0f);

    // Highest hold, as a number, on the subtitle line.
    if (mv != nullptr && !mv->hold_db.empty())
    {
        const float top = *std::max_element(mv->hold_db.begin(), mv->hold_db.end());
        const auto text = mv->clip ? juce::String("CLIP")
                        : top <= kMeterFloorDb ? juce::String("-inf dB")
                        : juce::String(top, 1) + " dB";
        g.setColour(mv->clip ? kProblem : kSubtitle);
        g.setFont(juce::FontOptions(10.0f));
        g.drawText(text, n.bounds.reduced(10.0f, 0.0f)
                             .withTrimmedTop(kHeaderHeight + 2.0f).withHeight(14.0f),
                   juce::Justification::centredRight, false);
    }
}

void CanvasComponent::paintSequencerSteps(juce::Graphics& g,
                                          const NodeLayout& n) const
{
    const project::SequencerParams* p = nullptr;
    for (const auto& s : doc_->sequencers)
        if (s.id == n.id) p = &s.params;
    if (p == nullptr) return;

    const bool running = activity_.live && activity_.playing;
    const double bpm  = activity_.bpm > 0.0 ? activity_.bpm : doc_->effectiveBpm();
    const double step = p->rate * 60.0 * doc_->sample_rate / bpm;
    const long long cur = running && step >= 1.0
                        ? (long long) ((double) activity_.position / step) : -1;
    const long long pass_start = cur >= 0 ? (cur / p->steps) * p->steps : 0;

    const auto strip = nodeStrip(n);
    g.setColour(kWell);
    g.fillRect(strip);
    const float w = strip.getWidth() / (float) p->steps;
    for (int j = 0; j < p->steps; ++j)
    {
        const auto st = project::sequencerStep(*p, pass_start + j);
        juce::Rectangle<float> cell(strip.getX() + j * w + 0.5f, strip.getY() + 1.0f,
                                    std::max(1.0f, w - 1.0f), strip.getHeight() - 2.0f);
        if (st.on)
        {
            g.setColour(juce::Colour(0xff9ad0a8).withAlpha(0.4f + 0.6f * st.velocity / 127.0f));
            g.fillRect(cell);
        }
        if (pass_start + j == cur)
        {
            g.setColour(kSelection);
            g.drawRect(cell.expanded(0.5f), 1.0f);
        }
    }
}

bool CanvasComponent::nodeActivity(const NodeLayout& n, juce::Colour& colour,
                                   juce::String& tag) const
{
    if (doc_ == nullptr) return false;
    const juce::Colour green(0xff3aa84a), red(0xffd03030), blue(0xff3a78c8);
    if (n.kind == "input")
    {
        for (const auto& in : doc_->inputs)
        {
            if (in.id != n.id) continue;
            if (activity_.live && activity_.playing)
            {
                // Past the end of a non-looping file the input is silent.
                if (!activity_.looping && live_project_ != nullptr)
                {
                    const auto& li = live_project_->doc.inputs;
                    for (size_t k = 0; k < li.size(); ++k)
                        if (li[k].id == in.id
                            && activity_.position >= live_project_->input_frames[k])
                        {
                            colour = juce::Colour(0xff808080);
                            tag = "ENDED";
                            return true;
                        }
                }
                colour = green;
                tag = activity_.looping ? "LOOPING" : "PLAYING";
                return true;
            }
            if (activity_.preview != juce::File() && activity_.preview == in.source)
            { colour = blue; tag = "PLAY FILE"; return true; }
        }
        return false;
    }
    if (n.kind == "midi_input" && activity_.live && activity_.playing)
    {
        // Only nodes playing a .mid file; device MIDI has no transport.
        if (live_project_ == nullptr) return false;
        for (const auto& fmi : live_project_->file_midi_inputs)
        {
            if (fmi.id != n.id) continue;
            if (!activity_.looping && !fmi.events.empty()
                && activity_.position > fmi.events.back().sample_offset)
            { colour = juce::Colour(0xff808080); tag = "ENDED"; return true; }
            colour = green;
            tag = activity_.looping ? "LOOPING" : "PLAYING";
            return true;
        }
        return false;
    }
    if (n.kind == "output")
    {
        for (const auto& on : doc_->outputs)
        {
            if (on.id != n.id) continue;
            if (activity_.recording)
            { colour = red; tag = "REC"; return true; }
            if (activity_.preview != juce::File() && activity_.preview == on.sink)
            { colour = blue; tag = "PLAY FILE"; return true; }
        }
        return false;
    }
    if (n.kind == "sequencer" && activity_.live && activity_.playing)
    {
        colour = green;
        tag = activity_.looping ? "LOOPING" : "PLAYING";
        return true;
    }
    if (n.kind == "device_output" && activity_.live)
    {
        colour = activity_.playing ? green : juce::Colour(0xff808080);
        tag    = activity_.playing ? "OUT" : "LIVE";
        return true;
    }
    return false;
}

int CanvasComponent::hitTestNode(juce::Point<float> p) const
{
    for (int i = (int) nodes_.size() - 1; i >= 0; --i)
        if (nodes_[(size_t) i].shown && nodes_[(size_t) i].bounds.contains(p))
            return i;
    return -1;
}

int CanvasComponent::hitTestOutputPort(juce::Point<float> p) const
{
    for (int i = (int) nodes_.size() - 1; i >= 0; --i)
    {
        const auto& n = nodes_[(size_t) i];
        if (!n.shown) continue;
        for (size_t k = 0; k < n.outs.size(); ++k)
            if (p.getDistanceFrom(boxPinPos(n, (int) k, true)) <= kPortHitRadius) return n.outs[k];
        if (drawsOutput(n) && p.getDistanceFrom(outputPortPos(n)) <= kPortHitRadius) return i;
    }
    return -1;
}

juce::String CanvasComponent::pinTooltip(juce::Point<float> p) const
{
    int i = hitTestOutputPort(p);
    if (i < 0 || nodes_[(size_t) i].box < 0) i = hitTestInputPort(p).first;
    if (i < 0 || nodes_[(size_t) i].box < 0) return {};
    const auto& n = nodes_[(size_t) i];
    return n.id.fromFirstOccurrenceOf("/", false, false) + " "
         + n.label.fromFirstOccurrenceOf("\n", false, false);
}

juce::String CanvasComponent::getTooltip()
{
    return pinTooltip(toCanvas(getMouseXYRelative().toFloat()));
}

std::pair<int, int> CanvasComponent::hitTestInputPort(juce::Point<float> p) const
{
    for (int i = (int) nodes_.size() - 1; i >= 0; --i)
    {
        const auto& n = nodes_[(size_t) i];
        if (!n.shown) continue;
        for (size_t k = 0; k < n.ins.size(); ++k)
            if (p.getDistanceFrom(boxPinPos(n, (int) k, false)) <= kPortHitRadius)
                return { n.ins[k], 0 };
        for (int port = 0; port < n.num_input_ports && drawsInput(n); ++port)
        {
            const auto pp = inputPortPos(n, port);
            if (p.getDistanceFrom(pp) <= kPortHitRadius)
                return { i, port };
        }
        if (n.midi_in
            && p.getDistanceFrom(inputPortPos(n, kMidiPort)) <= kPortHitRadius)
            return { i, kMidiPort };
    }
    return { -1, -1 };
}

int CanvasComponent::hitTestEdge(juce::Point<float> p, float tolerance) const
{
    // Sample each edge's cubic curve and keep the minimum point-to-
    // segment distance. Cheap and good enough for click selection.
    int best = -1;
    float best_d = tolerance;
    const int kSamples = 24;
    for (size_t i = 0; i < edges_.size(); ++i)
    {
        const auto& e = edges_[i];
        const auto p0 = outPos(e.src_node_index);
        const auto p1 = edgeEndPos(e);
        juce::Point<float> c0, c1;
        edgeCubic(p0, p1, c0, c1);
        juce::Path path;
        path.startNewSubPath(p0);
        path.cubicTo(c0, c1, p1);

        const auto bounds = path.getBounds().expanded(tolerance + 2.0f);
        if (!bounds.contains(p)) continue;

        juce::Point<float> prev = p0;
        for (int s = 1; s <= kSamples; ++s)
        {
            const float t = (float) s / (float) kSamples;
            juce::Path::Iterator it(path);
            (void) it;  // unused -- we use the bezier formula directly
            const float u = 1.0f - t;
            const juce::Point<float> q
                = p0 * (u * u * u)
                + c0 * (3.0f * u * u * t)
                + c1 * (3.0f * u * t * t)
                + p1 * (t * t * t);
            const auto a = prev, b = q;
            // point-segment distance
            const auto ab = b - a;
            const float len2 = ab.x * ab.x + ab.y * ab.y;
            float u2 = 0.0f;
            if (len2 > 1e-6f)
                u2 = juce::jlimit(0.0f, 1.0f,
                    ((p.x - a.x) * ab.x + (p.y - a.y) * ab.y) / len2);
            const juce::Point<float> proj{ a.x + ab.x * u2,
                                           a.y + ab.y * u2 };
            const float d = p.getDistanceFrom(proj);
            if (d < best_d) { best_d = d; best = (int) i; }
            prev = q;
        }
    }
    return best;
}

int CanvasComponent::insertTargetFor(int node_index) const
{
    const auto& n = nodes_[(size_t) node_index];
    if (n.num_output_ports <= 0 || n.port_dir != 0) return -1;
    for (const auto& e : edges_)
        if (e.src_node_index == node_index || e.dst_node_index == node_index)
            return -1;  // only a node with no cables can be inserted
    const auto* entry = findKind(n.kind);
    const bool midi_processor = entry != nullptr && n.kind != "plugin"
                             && entry->is_midi_source && entry->is_midi_sink;
    const bool audio_through  = !midi_processor && n.num_input_ports > 0;
    if (!midi_processor && !audio_through) return -1;

    const auto centre = n.bounds.getCentre();
    const int  e = hitTestEdge(centre, std::min(24.0f, n.bounds.getHeight() * 0.5f));
    if (e < 0) return -1;
    const bool midi_edge = edges_[(size_t) e].kind == project::EdgeKind::Midi;
    return midi_edge == midi_processor ? e : -1;
}

bool CanvasComponent::insertOnEdge(int node_index, int edge_index)
{
    if (doc_ == nullptr || edge_index < 0 || edge_index >= (int) edges_.size())
        return false;
    const auto e    = edges_[(size_t) edge_index];
    const auto& n   = nodes_[(size_t) node_index];
    const auto& src = nodes_[(size_t) e.src_node_index];
    const auto& dst = nodes_[(size_t) e.dst_node_index];

    if (e.kind == project::EdgeKind::Audio)
    {
        auto channels = [&](int idx, bool out) {
            const auto lk = mapCanvasIndex(*doc_, idx);
            return lk.entry ? lk.entry->channels_for(*doc_, lk.spec_index, out) : -1;
        };
        const int a = channels(e.src_node_index, true), b = channels(node_index, false);
        const int c = channels(node_index, true),       d = channels(e.dst_node_index, false);
        if ((a >= 0 && b >= 0 && a != b) || (c >= 0 && d >= 0 && c != d))
        {
            warn("Cannot insert " + n.id,
                 src.id + " -> " + dst.id + " carries " + juce::String(a)
                     + " channels; " + n.id + " takes " + juce::String(b)
                     + " and sends " + juce::String(c) + ".");
            return false;
        }
    }

    const int port = (e.kind == project::EdgeKind::Midi && dst.midi_in) ? kMidiPort
                                                                         : e.dst_port;
    const int src_i = e.src_node_index, dst_i = e.dst_node_index;
    UndoGroup group(*this);
    recordUndo();
    removeEdgeFromDoc(e.doc_edge_index);
    rebuildLayout();
    bool ok = addEdgeToDoc(src_i, node_index, 0);
    ok = ok && addEdgeToDoc(node_index, dst_i, port);
    return ok;
}

void CanvasComponent::mouseDown(const juce::MouseEvent& e)
{
    quick_add_.reset();
    step_editor_.reset();
    grabKeyboardFocus();
    const auto p = toCanvas(e.position);
    // A press off the grid's node drops its step selection.
    if (const int h = hitTestNode(p); h < 0 || nodes_[(size_t) h].id != grid_cursor_.id)
        grid_sel_.clear();
    if (scope_.isNotEmpty() && scopeBar().contains(e.position)) { closeChain(); return; }

    if (e.mods.isMiddleButtonDown() || (e.mods.isAltDown() && e.mods.isLeftButtonDown()))
    {
        drag_kind_        = DragKind::Panning;
        pan_start_offset_ = offset_;
        return;
    }

    if (e.mods.isPopupMenu())
    {
        // Right-click on a node shows the per-node menu; on empty
        // space, the add-node menu.
        const int hit = hitTestNode(p);
        if (hit >= 0 && gridMouseDown(hit, p, true, e.getScreenPosition())) return;
        if (hit >= 0)
        {
            if (!isSelected(hit)) selectOnly(nodes_[(size_t) hit].id);
            showNodeMenu(hit, e.getScreenPosition());
            return;
        }
        showContextMenu(e.getScreenPosition(), p);
        return;
    }

    // Output port first -- start a connect drag.
    if (doc_ != nullptr)
    {
        int out_hit = hitTestOutputPort(p);
        if (out_hit >= 0)
        {
            drag_kind_         = DragKind::ConnectingFromPort;
            connect_from_node_ = out_hit;
            connect_to_pos_    = p;
            selected_edge_     = -1;
            repaint();
            return;
        }
    }

    // A visual node's corner -- resize it.
    if (doc_ != nullptr)
    {
        const int rh = hitTestResizeHandle(p);
        if (rh >= 0)
        {
            selectOnly(nodes_[(size_t) rh].id);
            selected_edge_ = -1;
            drag_kind_     = DragKind::Resizing;
            resize_node_   = rh;
            drag_start_    = p;
            resize_start_  = nodes_[(size_t) rh].bounds;
            repaint();
            return;
        }
    }

    // Node body -- select, then move the selection.
    const int hit = hitTestNode(p);
    if (hit >= 0 && gridMouseDown(hit, p, false, e.getScreenPosition(), e.mods.isShiftDown(),
                                  e.mods.isCommandDown()))
        return;
    if (hit >= 0)
    {
        const auto& id = nodes_[(size_t) hit].id;
        if (auto m = meters_.find(id); m != meters_.end()) m->second.clip = false;
        selected_edge_ = -1;
        if (e.mods.isShiftDown() || e.mods.isCommandDown())
        {
            auto sel = selection_;
            if (sel.contains(id)) { sel.removeString(id); setSelection(sel); repaint(); return; }
            sel.add(id);
            setSelection(sel);
        }
        else if (!isSelected(hit))
        {
            selectOnly(id);
        }
        startMove(hit, p);
        return;
    }

    // Edge?
    const int edge_hit = hitTestEdge(p);
    if (edge_hit >= 0)
    {
        selected_edge_ = edge_hit;
        setSelection({});
        drag_kind_     = DragKind::None;
        repaint();
        return;
    }

    // Empty space: rectangle selection.
    selected_edge_ = -1;
    lasso_base_    = e.mods.isShiftDown() ? selection_ : juce::StringArray();
    if (!e.mods.isShiftDown()) setSelection({});
    drag_kind_  = DragKind::Lasso;
    drag_start_ = p;
    lasso_      = {};
    repaint();
}

void CanvasComponent::mouseDrag(const juce::MouseEvent& e)
{
    const auto p = toCanvas(e.position);
    if (drag_kind_ == DragKind::MovingNodes)
    {
        const auto delta = p - drag_start_;
        for (const auto& [i, pos] : move_start_)
            nodes_[(size_t) i].bounds.setPosition(pos + delta);
        insert_target_ = move_start_.size() == 1 ? insertTargetFor(move_start_[0].first) : -1;
        repaint();
    }
    else if (drag_kind_ == DragKind::ConnectingFromPort)
    {
        connect_to_pos_ = p;
        repaint();
    }
    else if (drag_kind_ == DragKind::Lasso)
    {
        lasso_ = juce::Rectangle<float>(drag_start_, p);
        auto sel = lasso_base_;
        for (const auto& n : nodes_)
            if (n.shown && n.bounds.intersects(lasso_)) sel.addIfNotAlreadyThere(n.id);
        if (sel != selection_) setSelection(sel);
        repaint();
    }
    else if (drag_kind_ == DragKind::Panning)
    {
        offset_ = pan_start_offset_ + e.getOffsetFromDragStart().toFloat();
        repaint();
    }
    else if (drag_kind_ == DragKind::GridEdit)
    {
        gridMouseDrag(p);
    }
    else if (drag_kind_ == DragKind::Resizing && resize_node_ >= 0)
    {
        auto& n = nodes_[(size_t) resize_node_];
        const auto d = p - drag_start_;
        n.bounds.setSize(std::max(kVisualMinWidth, resize_start_.getWidth() + d.x),
                         std::max(minVisualHeight(n), resize_start_.getHeight() + d.y));
        if (n.kind == "step_sequencer")
        {
            // Scale, not stretch: whichever drag is larger sets the size.
            const float from_h = gridWidthForHeight(n, resize_start_.getHeight() + d.y);
            const float w = std::abs(d.x) >= std::abs(from_h - resize_start_.getWidth())
                          ? resize_start_.getWidth() + d.x : from_h;
            n.bounds.setWidth(std::max(kVisualMinWidth, w));
            n.bounds.setHeight(gridHeightFor(n, n.bounds.getWidth()));
        }
        syncProxies();
        repaint();
    }
}

void CanvasComponent::mouseMove(const juce::MouseEvent& e)
{
    setMouseCursor(hitTestResizeHandle(toCanvas(e.position)) >= 0
                       ? juce::MouseCursor::BottomRightCornerResizeCursor
                       : juce::MouseCursor::NormalCursor);
}

void CanvasComponent::mouseUp(const juce::MouseEvent& e)
{
    if (drag_kind_ == DragKind::MovingNodes && doc_ != nullptr)
    {
        // A press-without-drag also enters MovingNodes (it is how a node
        // is selected); only record an undo step if a node moved, so
        // plain clicks don't pollute the history.
        const bool moved = std::any_of(move_start_.begin(), move_start_.end(),
            [&](const auto& m) { return nodes_[(size_t) m.first].bounds.getPosition() != m.second; });
        if (moved)
        {
            const int target = insert_target_;
            UndoGroup group(*this);
            recordUndo();
            for (const auto& [i, pos] : move_start_)
            {
                const auto& n = nodes_[(size_t) i];
                storePosition(n.id, n.bounds.getPosition());
            }
            if (target >= 0)
                insertOnEdge(move_start_[0].first, target);
        }
        if (auto* proxy = proxies_.count(nodes_[(size_t) dragging_node_].id) != 0
                              ? proxies_[nodes_[(size_t) dragging_node_].id].get() : nullptr;
            proxy != nullptr && selection_.size() == 1)
            proxy->grabKeyboardFocus();
    }
    else if (drag_kind_ == DragKind::ConnectingFromPort
             && connect_from_node_ >= 0)
    {
        auto [dst_idx, dst_port] = hitTestInputPort(toCanvas(e.position));
        if (dst_idx >= 0 && dst_idx != connect_from_node_)
            addEdgeToDoc(connect_from_node_, dst_idx, dst_port);
    }
    else if (drag_kind_ == DragKind::GridEdit)
    {
        gridMouseUp();
    }
    else if (drag_kind_ == DragKind::Resizing && resize_node_ >= 0 && doc_ != nullptr)
    {
        // One undo step, and only if the size changed.
        const auto& b = nodes_[(size_t) resize_node_].bounds;
        if (b.getWidth() != resize_start_.getWidth()
            || b.getHeight() != resize_start_.getHeight())
        {
            UndoGroup group(*this);
            recordUndo();
            doc_->layout[nodes_[(size_t) resize_node_].id.toStdString()]
                = project::NodePosition{ b.getX(), b.getY(), b.getWidth(), b.getHeight() };
        }
    }
    drag_kind_         = DragKind::None;
    dragging_node_     = -1;
    resize_node_       = -1;
    connect_from_node_ = -1;
    insert_target_     = -1;
    move_start_.clear();
    lasso_ = {};
    syncProxies();
    repaint();
}

void CanvasComponent::mouseDoubleClick(const juce::MouseEvent& e)
{
    if (doc_ == nullptr) return;
    const auto p = toCanvas(e.position);
    const int hit = hitTestNode(p);
    if (hit < 0)
    {
        if (hitTestEdge(p) < 0) showQuickAdd(p);
        return;
    }
    selectOnly(nodes_[(size_t) hit].id);
    if (nodes_[(size_t) hit].kind == "plugin")     openEditorFor(nodes_[(size_t) hit].id);
    else if (nodes_[(size_t) hit].kind == "chain") openChain(nodes_[(size_t) hit].id);
    else if (nodes_[(size_t) hit].kind == "midi_monitor")
        openMonitorWindow(nodes_[(size_t) hit].id);
    else if (nodes_[(size_t) hit].kind == "scope")
        openScopeWindow(nodes_[(size_t) hit].id);
    else if (on_show_properties_)                   on_show_properties_();
}

void CanvasComponent::mouseWheelMove(const juce::MouseEvent& e,
                                     const juce::MouseWheelDetails& w)
{
    if (e.mods.isCommandDown() || e.mods.isCtrlDown())
    {
        zoomBy(std::pow(2.0f, w.deltaY * 2.0f), e.position);
        return;
    }
    // Same scale as juce::Viewport's wheel step.
    offset_ += juce::Point<float>(w.deltaX, w.deltaY) * 224.0f;
    syncProxies();
    repaint();
}

void CanvasComponent::mouseMagnify(const juce::MouseEvent& e, float scale)
{
    zoomBy(scale, e.position);
}

bool CanvasComponent::keyPressed(const juce::KeyPress& key)
{
    const auto mods = key.getModifiers();
    const int  code = key.getKeyCode();
    const bool cmd  = mods.isCommandDown();
    auto is = [&](char c) { return code == c || code == juce::CharacterFunctions::toLowerCase((juce::juce_wchar) c); };
    if (gridKeyPressed(key)) return true;

    if (key == juce::KeyPress::deleteKey || key == juce::KeyPress::backspaceKey)
    { deleteSelection(); return true; }
    if (key == juce::KeyPress::escapeKey && scope_.isNotEmpty()
        && selection_.isEmpty() && selected_edge_ < 0)
    { closeChain(); return true; }
    if (cmd && key.isKeyCode(juce::KeyPress::upKey) && scope_.isNotEmpty())
    { closeChain(); return true; }
    if (key == juce::KeyPress::escapeKey)
    {
        selected_edge_ = -1;
        setSelection({});
        grabKeyboardFocus();
        repaint();
        return true;
    }
    if (key == juce::KeyPress::returnKey)
    {
        if (selection_.size() != 1) return false;
        if (kindOf(selection_[0]) == "plugin")     openEditorFor(selection_[0]);
        else if (kindOf(selection_[0]) == "chain") openChain(selection_[0]);
        else if (on_show_properties_)              on_show_properties_();
        return true;
    }
    // Cmd/Ctrl+Z = undo; Cmd/Ctrl+Shift+Z = redo. The command modifier
    // is Cmd on macOS, Ctrl elsewhere (JUCE maps it per-platform).
    if (cmd && is('Z'))
    {
        if (mods.isShiftDown()) redo();
        else                    undo();
        return true;
    }
    if (cmd && is('C')) { copySelection();      return true; }
    if (cmd && is('X')) { cutSelection();       return true; }
    if (cmd && is('V')) { paste();              return true; }
    if (cmd && is('D')) { duplicateSelection(); return true; }
    if (cmd && is('G')) { promptSaveAsChain();  return true; }
    if (cmd && is('A')) { selectAll();          return true; }
    if (cmd && is('K')) { showQuickAdd();       return true; }
    if (cmd && code == '0') { fitToView();      return true; }
    if (cmd && code == '1') { resetZoom();      return true; }
    if (cmd && (code == '=' || code == '+')) { zoomBy(1.25f);        return true; }
    if (cmd && code == '-')                  { zoomBy(1.0f / 1.25f); return true; }

    const float step = mods.isShiftDown() ? 1.0f : 10.0f;
    if (key.isKeyCode(juce::KeyPress::leftKey))  { nudgeSelection({ -step, 0 }); return true; }
    if (key.isKeyCode(juce::KeyPress::rightKey)) { nudgeSelection({  step, 0 }); return true; }
    if (key.isKeyCode(juce::KeyPress::upKey))    { nudgeSelection({ 0, -step }); return true; }
    if (key.isKeyCode(juce::KeyPress::downKey))  { nudgeSelection({ 0,  step }); return true; }
    return false;
}

void CanvasComponent::nudgeSelection(juce::Point<float> delta)
{
    if (doc_ == nullptr || selection_.isEmpty()) return;
    recordUndo();
    for (const auto& id : selection_)
    {
        const int i = indexOf(id);
        if (i < 0) continue;
        auto& b = nodes_[(size_t) i].bounds;
        b.translate(delta.x, delta.y);
        storePosition(id, b.getPosition());
    }
    syncProxies();
    repaint();
}

// ----- selection ----- //

void CanvasComponent::setSelection(juce::StringArray ids)
{
    if (ids == selection_) return;
    selection_ = std::move(ids);
    repaint();
    notifySelection();
}

void CanvasComponent::selectOnly(const juce::String& id)
{
    selected_edge_ = -1;
    setSelection(id.isEmpty() ? juce::StringArray() : juce::StringArray{ id });
    auto it = proxies_.find(id);
    if (it != proxies_.end() && !it->second->hasKeyboardFocus(false) && isShowing())
        it->second->grabKeyboardFocus();
}

void CanvasComponent::selectAll()
{
    juce::StringArray all;
    for (const auto& n : nodes_) if (n.shown) all.add(n.id);
    selected_edge_ = -1;
    setSelection(all);
}

void CanvasComponent::deleteSelection()
{
    if (doc_ == nullptr) return;
    if (selected_edge_ >= 0 && selected_edge_ < (int) edges_.size())
    {
        recordUndo();
        removeEdgeFromDoc(edges_[(size_t) selected_edge_].doc_edge_index);
        selected_edge_ = -1;
        rebuildLayout();
        repaint();
        return;
    }
    if (selection_.isEmpty()) return;
    recordUndo();
    // removeNodeFromDoc reads nodes_, which stays as it is until the
    // rebuild below, so every index stays valid.
    // A chain box takes its nodes with it.
    for (const auto& id : selection_)
    {
        const int i = indexOf(id);
        if (i < 0) continue;
        if (nodes_[(size_t) i].kind != "chain") { removeNodeFromDoc(i); continue; }
        for (const auto& m : chainMembers(id)) removeNodeFromDoc(indexOf(m));
        doc_->layout.erase(id.toStdString());
    }
    doc_->chains.erase(std::remove_if(doc_->chains.begin(), doc_->chains.end(),
                                      [this](const project::ChainSpec& c) { return selection_.contains(c.id); }),
                       doc_->chains.end());
    selection_.clear();
    rebuildLayout();
    repaint();
    notifySelection();
}

// ----- clipboard ----- //

juce::var CanvasComponent::serializeNode(int node_index) const
{
    const auto& n = nodes_[(size_t) node_index];
    const auto* entry = findKind(n.kind);
    if (entry == nullptr) return {};
    juce::var found;
    NodeKindEntry::PushNodeFn push = [&](juce::DynamicObject* obj, const juce::String& kind,
                                         const juce::String& id) {
        juce::var v(obj);  // owns obj either way
        if (id != n.id) return;
        obj->setProperty("id", id);
        obj->setProperty("kind", kind);
        found = v;
    };
    entry->serialize_all(*doc_, push);
    return found;
}

void CanvasComponent::copySelection()
{
    if (doc_ == nullptr || selection_.isEmpty()) return;
    Clipboard c;
    for (int i = 0; i < (int) nodes_.size(); ++i)
    {
        if (!isSelected(i)) continue;
        juce::var v;
        if (nodes_[(size_t) i].kind == "chain")
        {
            // In library form, with the inner layout, under the box's id.
            try
            {
                v = chains::extract(serializedAsShown(), nodes_[(size_t) i].id, {});
                for (const auto& ch : doc_->chains)
                    if (ch.id == nodes_[(size_t) i].id) v.getDynamicObject()->setProperty("name", ch.source);
                v.getDynamicObject()->setProperty("id", nodes_[(size_t) i].id);
                v.getDynamicObject()->setProperty("kind", "chain");
            }
            catch (const std::exception&) { continue; }
        }
        else v = serializeNode(i);
        if (v.isVoid()) continue;
        c.nodes.add(v);
        // A resized visual node carries its size: [x, y, w, h].
        const auto& nb = nodes_[(size_t) i].bounds;
        juce::Array<juce::var> pos{ nb.getX(), nb.getY() };
        if (auto it = doc_->layout.find(nodes_[(size_t) i].id.toStdString());
            it != doc_->layout.end() && it->second.w > 0.0f)
        {
            pos.add(it->second.w);
            pos.add(it->second.h);
        }
        c.positions.add(pos);
    }
    // A selected box's pins count as selected.
    auto copied = [this](const juce::String& id) {
        return selection_.contains(id) || selection_.contains(chainOf(id));
    };
    for (const auto& e : doc_->edges)
    {
        if (!copied(e.src) || !copied(e.dst)) continue;
        auto* o = new juce::DynamicObject();
        o->setProperty("src", e.src);
        o->setProperty("dst", e.dst);
        o->setProperty("dst_port", e.dst_port);
        o->setProperty("midi", e.kind == project::EdgeKind::Midi);
        c.edges.add(juce::var(o));
    }
    clipboard() = std::move(c);
}

void CanvasComponent::cutSelection()
{
    copySelection();
    deleteSelection();
}

bool CanvasComponent::canPaste() const
{
    return doc_ != nullptr && !clipboard().nodes.isEmpty();
}

void CanvasComponent::paste(std::optional<juce::Point<float>> at)
{
    if (!canPaste()) return;
    auto& c = clipboard();

    juce::Point<float> top_left{ 1e9f, 1e9f };
    for (const auto& p : c.positions)
        top_left = { std::min(top_left.x, (float) p[0]), std::min(top_left.y, (float) p[1]) };
    ++c.pastes;
    const auto delta = at.has_value() ? *at - top_left
                                      : juce::Point<float>(24.0f, 24.0f) * (float) c.pastes;

    UndoGroup group(*this);
    recordUndo();
    std::map<juce::String, juce::String> renamed;  // old id -> new id, chains too
    juce::StringArray pasted;
    for (int k = 0; k < c.nodes.size(); ++k)
    {
        auto node = c.nodes[k];
        const auto old_id = node["id"].toString();
        const auto kind   = node["kind"].toString();
        const auto pos    = c.positions[k];
        const juce::Point<float> at{ (float) pos[0] + delta.x, (float) pos[1] + delta.y };
        if (scope_.isNotEmpty() && chains::forbiddenKind(kind))
        {
            warn("Cannot paste " + old_id, kind == "chain" ? juce::String("Chains cannot contain chains.")
                                                          : "A " + kind + " node cannot be inside a chain.");
            continue;
        }
        if (kind == "chain")
        {
            const auto cid = freeChainId(old_id);
            try
            {
                auto j = serializedAsShown();
                chains::insert(j, node, cid, at);
                FlagOff no_adopt(adopting_);
                *doc_ = project::parseProject(j, project_dir_, /*require_output=*/false);
            }
            catch (const std::exception& ex)
            {
                warn("Cannot paste " + old_id, ex.what());
                continue;
            }
            renamed[old_id] = cid;
            pasted.add(cid);
            continue;
        }
        const auto* entry = findKind(kind);
        if (entry == nullptr) continue;
        // The copy joins the open scope: "vox/fx_1" pasted at the top is "fx_1".
        const auto local  = old_id.fromLastOccurrenceOf("/", false, false);
        const auto new_id = idInUse(*doc_, scoped(local)) ? generateUniqueId(idStem(local, kind))
                                                          : scoped(local);
        try
        {
            entry->parse(node, new_id, *doc_, project_dir_);
        }
        catch (const std::exception& ex)
        {
            warn("Cannot paste " + old_id, ex.what());
            continue;
        }
        renamed[old_id] = new_id;
        pasted.add(new_id);
        doc_->layout[new_id.toStdString()] = pos.size() >= 4
            ? project::NodePosition{ at.x, at.y, (float) pos[2], (float) pos[3] }
            : project::NodePosition{ at.x, at.y };
    }
    // Edge ends inside a copied chain follow the chain's new id.
    auto map_id = [&](const juce::String& id) -> juce::String {
        if (auto it = renamed.find(id); it != renamed.end()) return it->second;
        const auto head = id.upToFirstOccurrenceOf("/", false, false);
        if (auto it = renamed.find(head); id.contains("/") && it != renamed.end())
            return it->second + "/" + id.fromFirstOccurrenceOf("/", false, false);
        return {};
    };
    for (const auto& ev : c.edges)
    {
        const auto s = map_id(ev["src"].toString()), d = map_id(ev["dst"].toString());
        if (s.isEmpty() || d.isEmpty()) continue;
        project::EdgeSpec e;
        e.src      = s;
        e.dst      = d;
        e.dst_port = (int) ev["dst_port"];
        e.kind     = (bool) ev["midi"] ? project::EdgeKind::Midi : project::EdgeKind::Audio;
        doc_->edges.push_back(std::move(e));
    }
    rebuildLayout();
    setSelection(pasted);
    repaint();
}

void CanvasComponent::duplicateSelection()
{
    // Duplicate keeps the clipboard as it was.
    auto saved = clipboard();
    copySelection();
    clipboard().pastes = 0;
    paste();
    clipboard() = std::move(saved);
}

// ----- accessibility ----- //

juce::String CanvasComponent::accessibleDescription(int node_index) const
{
    const auto& n = nodes_[(size_t) node_index];
    juce::StringArray parts{ kindOf(n.id) + ", " + subtitleOf(n.id) };
    juce::StringArray from, to;
    auto drawn = [this](int i) { const auto b = nodes_[(size_t) i].box; return b >= 0 ? b : i; };
    for (const auto& e : edges_)
    {
        if (drawn(e.dst_node_index) == node_index) from.add(nodes_[(size_t) drawn(e.src_node_index)].id);
        if (drawn(e.src_node_index) == node_index) to.add(nodes_[(size_t) drawn(e.dst_node_index)].id);
    }
    if (!from.isEmpty()) parts.add("Input from " + from.joinIntoString(", "));
    if (!to.isEmpty())   parts.add("Output to " + to.joinIntoString(", "));
    parts.addArray(n.problems);
    if (n.kind == "step_sequencer")
        parts.add(grid_cursor_.active && grid_cursor_.id == n.id
                      ? gridCursorText()
                      : juce::String("Return edits the steps"));
    return parts.joinIntoString(". ");
}

void CanvasComponent::syncProxies()
{
    std::map<juce::String, std::unique_ptr<juce::Component>> keep;
    for (int i = 0; i < (int) nodes_.size(); ++i)
    {
        const auto& n = nodes_[(size_t) i];
        if (!n.shown) continue;
        auto it = proxies_.find(n.id);
        std::unique_ptr<juce::Component> p;
        if (it != proxies_.end()) p = std::move(it->second);
        else
        {
            p = std::make_unique<NodeProxy>(*this, n.id);
            addAndMakeVisible(*p);
        }
        p->setBounds(n.bounds.transformedBy(viewTransform()).getSmallestIntegerContainer());
        p->setExplicitFocusOrder(i + 1);
        p->setTitle(scope_.isEmpty() ? n.id : n.id.fromFirstOccurrenceOf(scope_ + "/", false, false));
        p->setDescription(accessibleDescription(i));
        keep[n.id] = std::move(p);
    }
    proxies_ = std::move(keep);  // proxies of removed nodes are deleted here
    placeStepEditor();
}

// ----- file drops ----- //

bool CanvasComponent::isInterestedInFileDrag(const juce::StringArray& files)
{
    if (doc_ == nullptr) return false;
    for (const auto& f : files)
        if (hasExtension(f, audioExtensions()) || hasExtension(f, midiExtensions())
            || hasExtension(f, pluginExtensions()) || hasExtension(f, { ".json" })
            || hasExtension(f, { chains::kExtension }))
            return true;
    return false;
}

void CanvasComponent::filesDropped(const juce::StringArray& files, int x, int y)
{
    if (doc_ == nullptr) return;
    const auto at = toCanvas({ (float) x, (float) y });
    if (files.size() == 1 && hasExtension(files[0], { ".json" }))
    {
        if (on_open_project_file_) on_open_project_file_(juce::File(files[0]));
        return;
    }
    int k = 0;
    for (const auto& f : files)
    {
        const juce::File file(f);
        if (scope_.isNotEmpty() && !hasExtension(f, pluginExtensions()))
        {
            warn("Cannot add " + file.getFileName(),
                 "Only plugins can be dropped inside a chain. Close the chain to add files "
                 "or chains to the project.");
            continue;
        }
        add_at_ = at + juce::Point<float>(24.0f, 24.0f) * (float) k;
        if      (hasExtension(f, audioExtensions()))  { addInputFromFile(file);     ++k; }
        else if (hasExtension(f, midiExtensions()))   { addMidiInputFromFile(file); ++k; }
        else if (hasExtension(f, pluginExtensions())) { addPluginFromFile(file);    ++k; }
        else if (hasExtension(f, { chains::kExtension }))
        {
            juce::String err;
            if (insertChain(file, *add_at_, err).isEmpty()) warn("Cannot insert chain", err);
            ++k;
        }
        add_at_.reset();
    }
}

// ----- quick add ----- //

void CanvasComponent::showQuickAdd(std::optional<juce::Point<float>> at_opt)
{
    if (doc_ == nullptr) return;
    const auto at = at_opt.value_or(viewCentre());
    auto items = std::vector<QuickAddItem>{};
    auto place = [this, at] { add_at_ = at; };

    const bool inside = scope_.isNotEmpty();
    if (inside)
    {
        const char* names[] = { "Audio inlet", "Audio outlet", "MIDI inlet", "MIDI outlet" };
        for (int k = 0; k < 4; ++k)
            items.push_back({ names[k], "port chain inlet outlet",
                              [this, place, k] { place(); addPort(k >= 2, k % 2 == 0); } });
    }
    else
    {
        items.push_back({ "Input from file...", "input audio wav flac",
                          [this, place] { place(); addInputNode(); } });
        items.push_back({ "Output to file...", "output render wav flac",
                          [this, place] { place(); addOutputNode(); } });
    }
    items.push_back({ "Plugin from file...", "plugin vst3 au lv2 clap",
                      [this, place, at] {
                          place();
                          pending_plugin_at_ = at;
                          addPluginNode();
                      } });
    items.push_back({ "Channel split (stereo -> 2 mono)", "pick_channel",
                      [this, place] { place(); addChannelSplitStereo(); } });
    for (const auto& entry : nodeRegistry())
    {
        if (entry.menu_label.isEmpty() || !entry.menu_add) continue;
        if (inside && chains::forbiddenKind(entry.kind_string)) continue;
        const auto* e = &entry;
        items.push_back({ entry.menu_label.fromFirstOccurrenceOf("Add ", false, false),
                          entry.kind_string,
                          [this, place, e] { place(); addRegistryNode(*e); } });
    }
    for (const auto& name : inside ? juce::StringArray() : chains::names())
        items.push_back({ "Chain: " + name, "chain library saved",
                          [this, at, name] {
                              juce::String err;
                              if (insertChain(chains::fileFor(name), at, err).isEmpty())
                                  warn("Cannot insert chain", err);
                          } });
    if (plugin_list_)
    {
        auto plugins = plugin_list_();
        std::sort(plugins.begin(), plugins.end(), [](const auto& a, const auto& b) {
            return a.name.compareIgnoreCase(b.name) < 0;
        });
        for (const auto& pd : plugins)
            items.push_back({ pd.name,
                              pd.pluginFormatName + " " + pd.manufacturerName
                                  + (pd.isInstrument ? " instrument" : " effect"),
                              [this, place, pd] { place(); addPluginFromDescription(pd); } });
    }

    quick_add_ = std::make_unique<QuickAddPopup>(std::move(items),
        [sp = juce::Component::SafePointer<CanvasComponent>(this)] {
            // Deleting the popup from inside its own callback is unsafe.
            juce::MessageManager::callAsync([sp] { if (sp) sp->quick_add_.reset(); });
        });
    addAndMakeVisible(*quick_add_);
    const auto pos = at.transformedBy(viewTransform()).toInt();
    quick_add_->setBounds(juce::Rectangle<int>(pos.x, pos.y, 320, 280)
                              .constrainedWithin(getLocalBounds()));
    quick_add_->focus();
}

// ----- menus ----- //

void CanvasComponent::showNodeMenu(int node_index, juce::Point<int> screen_pos)
{
    if (nodes_[(size_t) node_index].kind == "chain")
    {
        showChainMenu(nodes_[(size_t) node_index].id, screen_pos);
        return;
    }
    juce::PopupMenu mn;
    enum { kEditProps = 1, kOpenEditor, kDelete, kPlayFile, kStopFile,
           kCopy, kDuplicate, kCut, kSaveChain, kToStepSequencer };
    const auto& nl = nodes_[(size_t) node_index];
    // Input nodes play their source; output nodes their sink.
    juce::File file;
    if (nl.kind == "input")
    {
        for (const auto& in : doc_->inputs)
            if (in.id == nl.id) file = in.source;
    }
    else if (nl.kind == "output")
    {
        for (const auto& on : doc_->outputs)
            if (on.id == nl.id) file = on.sink;
    }
    if (file != juce::File())
    {
        mn.addItem(kPlayFile, "Play File",
                   file.existsAsFile() && on_play_file_ != nullptr);
        mn.addItem(kStopFile, "Stop File", on_stop_file_ != nullptr);
        mn.addSeparator();
    }
    if (nl.kind == "plugin") mn.addItem(kOpenEditor, "Open Editor    Return");
    if (nl.kind == "sequencer") mn.addItem(kToStepSequencer, "Convert to Step Sequencer");
    mn.addItem(kEditProps, "Properties", on_show_properties_ != nullptr);
    mn.addSeparator();
    mn.addItem(kCut,       "Cut          Cmd+X");
    mn.addItem(kCopy,      "Copy         Cmd+C");
    mn.addItem(kDuplicate, "Duplicate    Cmd+D");
    mn.addItem(kDelete,    "Delete       Delete");
    if (scope_.isEmpty())
    {
        mn.addSeparator();
        mn.addItem(kSaveChain, "Save Selection as Chain...    Cmd+G");
    }
    juce::PopupMenu::Options opts;
    opts = opts.withTargetScreenArea({ screen_pos, screen_pos });
    const auto id = nl.id;
    mn.showMenuAsync(opts, [sp = SafePointer<CanvasComponent>(this), id, file](int chosen) {
        if (sp == nullptr) return;
        auto& c = *sp;
        if (chosen == kPlayFile && c.on_play_file_) c.on_play_file_(file);
        else if (chosen == kStopFile && c.on_stop_file_) c.on_stop_file_();
        else if (chosen == kOpenEditor) c.openEditorFor(id);
        else if (chosen == kEditProps && c.on_show_properties_) { c.selectOnly(id); c.on_show_properties_(); }
        else if (chosen == kCut)       c.cutSelection();
        else if (chosen == kCopy)      c.copySelection();
        else if (chosen == kDuplicate) c.duplicateSelection();
        else if (chosen == kDelete)    c.deleteSelection();
        else if (chosen == kSaveChain) c.promptSaveAsChain();
        else if (chosen == kToStepSequencer) c.convertToStepSequencer(id);
    });
}

void CanvasComponent::showContextMenu(juce::Point<int> screen_pos, juce::Point<float> at)
{
    // Hard-coded item ids for entries that need special handling
    // (file choosers, multi-node convenience helpers). Everything
    // else is registry-driven: any NodeKindEntry with a non-empty
    // menu_label gets a menu item that calls entry.menu_add(*doc_).
    enum {
        kAddInput  = 1,
        kAddOutput,
        kAddPlugin,
        kAddSplitStereo,
        kQuickAdd,
        kPaste,
        kFit,
        kCloseChain,
        kPortBase     = 500,   // + midi * 2 + outlet
        kRegistryBase = 1000,
        kChainBase    = 2000,
    };

    const bool inside = scope_.isNotEmpty();
    juce::PopupMenu m;
    m.addItem(kQuickAdd, "Add Node...    Cmd+K");
    m.addSeparator();
    if (inside)
    {
        m.addItem(kPortBase + 0, "Add Audio Inlet");
        m.addItem(kPortBase + 1, "Add Audio Outlet");
        m.addItem(kPortBase + 2, "Add MIDI Inlet");
        m.addItem(kPortBase + 3, "Add MIDI Outlet");
        m.addSeparator();
    }
    else
    {
        m.addItem(kAddInput,  "Add Input...");
        m.addItem(kAddOutput, "Add Output...");
    }
    m.addItem(kAddPlugin, "Add Plugin...");
    m.addSeparator();
    m.addItem(kAddSplitStereo,
              "Add Channel Split (stereo -> 2 mono)");
    m.addSeparator();
    for (int i = 0; i < (int) nodeRegistry().size(); ++i)
    {
        const auto& entry = nodeRegistry()[(size_t) i];
        if (entry.menu_label.isNotEmpty() && entry.menu_add
            && !(inside && chains::forbiddenKind(entry.kind_string)))
            m.addItem(kRegistryBase + i, entry.menu_label);
    }
    const auto library = inside ? juce::StringArray() : chains::names();
    juce::PopupMenu insert_chain;
    for (int i = 0; i < library.size(); ++i) insert_chain.addItem(kChainBase + i, library[i]);
    m.addSeparator();
    if (!inside) m.addSubMenu("Insert Chain", insert_chain, !library.isEmpty());
    else         m.addItem(kCloseChain, "Close Chain    Esc");
    m.addSeparator();
    m.addItem(kPaste, "Paste    Cmd+V", canPaste());
    m.addItem(kFit,   "Fit to Window    Cmd+0");

    juce::PopupMenu::Options opts;
    opts = opts.withTargetScreenArea({ screen_pos, screen_pos });
    m.showMenuAsync(opts,
        [sp = SafePointer<CanvasComponent>(this), at, library](int chosen) {
            if (sp == nullptr || chosen == 0) return;
            auto& c = *sp;
            if (chosen == kQuickAdd) { c.showQuickAdd(at); return; }
            if (chosen >= kChainBase && chosen < kChainBase + library.size())
            {
                juce::String err;
                if (c.insertChain(chains::fileFor(library[chosen - kChainBase]), at, err).isEmpty())
                    c.warn("Cannot insert chain", err);
                return;
            }
            if (chosen == kPaste)    { c.paste(at);        return; }
            if (chosen == kFit)      { c.fitToView();      return; }
            if (chosen == kCloseChain) { c.closeChain();   return; }
            c.add_at_ = at;
            if (chosen >= kPortBase && chosen < kPortBase + 4)
            {
                c.addPort((chosen - kPortBase) >= 2, (chosen - kPortBase) % 2 == 0);
                return;
            }
            if (chosen == kAddInput)        { c.addInputNode();          return; }
            if (chosen == kAddOutput)       { c.addOutputNode();         return; }
            if (chosen == kAddPlugin)       { c.pending_plugin_at_ = at; c.addPluginNode(); return; }
            if (chosen == kAddSplitStereo)  { c.addChannelSplitStereo(); return; }
            const int reg_idx = chosen - kRegistryBase;
            if (reg_idx >= 0 && reg_idx < (int) nodeRegistry().size())
                c.addRegistryNode(nodeRegistry()[(size_t) reg_idx]);
            c.add_at_.reset();
        });
}

// ----- properties ----- //

std::unique_ptr<juce::AlertWindow> CanvasComponent::createPropertiesFor(const juce::String& id) const
{
    if (doc_ == nullptr) return nullptr;
    const int i = indexOf(id);
    if (i < 0) return nullptr;
    const auto lookup = mapCanvasIndex(*doc_, i);
    if (lookup.entry == nullptr) return nullptr;
    std::unique_ptr<juce::AlertWindow> aw(createPropertiesDialog(*lookup.entry, lookup.spec_index));
    // A chain's node shows its id inside the chain.
    if (const auto cid = chainOf(id); cid.isNotEmpty())
        aw->getTextEditor("id")->setText(id.fromFirstOccurrenceOf(cid + "/", false, false), false);
    return aw;
}

void CanvasComponent::applyPropertiesFor(const juce::String& id, juce::AlertWindow& aw)
{
    if (doc_ == nullptr) return;
    const int i = indexOf(id);
    if (i < 0) return;
    const auto lookup = mapCanvasIndex(*doc_, i);
    if (lookup.entry == nullptr) return;
    auto* id_field = aw.getTextEditor("id");
    if (id_field->getText().contains("/"))
    {
        warn("Invalid id", "\"" + id_field->getText() + "\" contains '/'. Ids cannot contain '/'.");
        return;
    }
    if (const auto cid = chainOf(id); cid.isNotEmpty())
        id_field->setText(cid + "/" + id_field->getText().trim(), false);
    applyPropertiesDialog(aw, *lookup.entry, lookup.spec_index);
    // A rename keeps the node selected under its new id.
    const auto new_id = aw.getTextEditorContents("id").trim();
    if (new_id != id && indexOf(new_id) >= 0) selection_ = { new_id };
    notifySelection();
}

juce::String CanvasComponent::kindOf(const juce::String& id) const
{
    const int i = indexOf(id);
    return i < 0 ? juce::String() : nodes_[(size_t) i].kind;
}

juce::String CanvasComponent::subtitleOf(const juce::String& id) const
{
    const int i = indexOf(id);
    if (i < 0) return {};
    // label is "id\n(detail)" or "id\nplugin name".
    auto s = nodes_[(size_t) i].label.fromFirstOccurrenceOf("\n", false, false)
                                     .replace("\n", " ");
    if (s.startsWithChar('(') && s.endsWithChar(')'))
        s = s.substring(1, s.length() - 1);
    return s;
}

juce::StringArray CanvasComponent::problemsOf(const juce::String& id) const
{
    const int i = indexOf(id);
    return i < 0 ? juce::StringArray() : nodes_[(size_t) i].problems;
}

void CanvasComponent::openEditorFor(const juce::String& id)
{
    if (doc_ == nullptr || !on_open_plugin_editor_) return;
    for (int k = 0; k < (int) doc_->plugins.size(); ++k)
        if (doc_->plugins[(size_t) k].id == id) { on_open_plugin_editor_(k); return; }
}

void CanvasComponent::removeNodeFromDoc(int node_index)
{
    const juce::String id = nodes_[(size_t) node_index].id;
    const std::string  sid = id.toStdString();

    auto& doc = *doc_;
    // Drop any edge referencing this node from either side.
    doc.edges.erase(
        std::remove_if(doc.edges.begin(), doc.edges.end(),
            [&](const project::EdgeSpec& e) {
                return e.src == id || e.dst == id;
            }),
        doc.edges.end());

    // Sweep every kind's spec vector for an entry matching this id;
    // at most one will hit since ids are unique across the doc.
    for (const auto& entry : nodeRegistry())
        entry.erase_by_id(doc, id);
    doc.layout.erase(sid);
    doc.automation.erase(
        std::remove_if(doc.automation.begin(), doc.automation.end(),
                       [&](const project::AutomationLane& a) { return a.node == id; }),
        doc.automation.end());
}

void CanvasComponent::removeEdgeFromDoc(int doc_edge_index)
{
    if (doc_ == nullptr) return;
    if (doc_edge_index < 0
        || doc_edge_index >= (int) doc_->edges.size()) return;
    doc_->edges.erase(doc_->edges.begin() + doc_edge_index);
}

bool CanvasComponent::addEdgeToDoc(int src_node_index, int dst_node_index,
                                   int dst_port)
{
    if (doc_ == nullptr) return false;
    const auto& src_n = nodes_[(size_t) src_node_index];
    const auto& dst_n = nodes_[(size_t) dst_node_index];

    // If either endpoint is a MIDI node, this is a MIDI edge. Audio
    // channel validation is skipped; the graph compiler enforces
    // MIDI capability at load time. MIDI processors and merges are
    // both source AND dst capable.
    // MIDI source/sink classification comes straight from the
    // registry; adding a new MIDI-capable kind needs nothing here.
    const auto* src_entry = findKind(src_n.kind);
    const auto* dst_entry = findKind(dst_n.kind);
    const bool src_is_midi = src_entry && src_entry->is_midi_source;
    const bool dst_is_midi = (dst_entry && dst_entry->is_midi_sink)
                          || dst_port == kMidiPort;
    if (src_is_midi || dst_is_midi)
    {
        dst_port = 0;   // kMidiPort is canvas-only; plugins have one MIDI input
        if (!src_is_midi && src_n.kind != "plugin")
        {
            warn("MIDI edge requires a MIDI source",
                "Connect from a MIDI source (input, clock, processor, "
                "merge, or MIDI-producing plugin) into a MIDI sink "
                "(output, processor, merge, or MIDI-accepting plugin).");
            return false;
        }
        // For midi_merge, pick the lowest unconnected dst_port; for
        // other dst kinds use port 0 (single MIDI input port).
        int chosen_port = 0;
        if (dst_n.kind == "midi_merge")
        {
            // Find the merge spec to know num_inputs.
            int num_inputs = 1;
            for (const auto& mm : doc_->midi_merges)
                if (mm.id == dst_n.id) { num_inputs = mm.num_inputs; break; }
            chosen_port = -1;
            for (int p = 0; p < num_inputs; ++p)
            {
                bool used = false;
                for (const auto& e : doc_->edges)
                    if (e.kind == project::EdgeKind::Midi
                        && e.dst == dst_n.id && e.dst_port == p)
                    { used = true; break; }
                if (!used) { chosen_port = p; break; }
            }
            if (chosen_port < 0)
            {
                warn("Merge full",
                    "All input ports on this midi_merge are already "
                    "connected. Edit the merge to increase num_inputs.");
                return false;
            }
            // Past every rejection: this edge will be added.
            recordUndo();
        }
        else
        {
            // Single-port consumer: replace any existing edge at port 0.
            recordUndo();
            const auto dst_id = dst_n.id;
            doc_->edges.erase(
                std::remove_if(doc_->edges.begin(), doc_->edges.end(),
                    [&](const project::EdgeSpec& e) {
                        return e.dst == dst_id
                            && e.kind == project::EdgeKind::Midi
                            && e.dst_port == 0;
                    }),
                doc_->edges.end());
        }
        project::EdgeSpec e;
        e.src      = src_n.id;
        e.dst      = dst_n.id;
        e.dst_port = chosen_port;
        e.kind     = project::EdgeKind::Midi;
        doc_->edges.push_back(std::move(e));
        rebuildLayout();
        return true;
    }

    // Connect-time channel validation. For non-plugin kinds the
    // channel count is on the doc spec; for plugin nodes use the
    // cached probe (-1 means "unknown", skip validation). Order must
    // match rebuildLayout's section order.
    // Channel count for the canvas node at `idx`. The registry's
    // channels_for hook is asymmetric (pick_channel / merge_channels
    // return different values for src vs dst), so we pass through
    // is_output_port.
    auto channels_for = [&](int idx, bool is_output_port) -> int {
        const auto lk = mapCanvasIndex(*doc_, idx);
        return lk.entry ? lk.entry->channels_for(*doc_, lk.spec_index,
                                                 is_output_port)
                        : -1;
    };

    const int src_ch = channels_for(src_node_index, /*is_output_port=*/true);
    const int dst_ch = channels_for(dst_node_index, /*is_output_port=*/false);
    if (src_ch >= 0 && dst_ch >= 0 && src_ch != dst_ch)
    {
        warn("Channel mismatch",
            "Cannot connect "
                + src_n.id + " (" + juce::String(src_ch) + "ch out)"
                + " -> " + dst_n.id
                + " (" + juce::String(dst_ch) + "ch in).\n\n"
                "Channel counts must match. Insert a mix or use a "
                "differently-configured plugin.");
        return false;
    }

    const auto src_id = src_n.id;
    const auto dst_id = dst_n.id;

    // Past channel validation: this edge will be added.
    recordUndo();

    // One audio edge per (dst_node, dst_port): replace any existing. A
    // plugin's MIDI edge also has dst_port 0 and must survive.
    doc_->edges.erase(
        std::remove_if(doc_->edges.begin(), doc_->edges.end(),
            [&](const project::EdgeSpec& e) {
                return e.dst == dst_id && e.dst_port == dst_port
                    && e.kind == project::EdgeKind::Audio;
            }),
        doc_->edges.end());

    project::EdgeSpec e;
    e.src      = src_id;
    e.dst      = dst_id;
    e.dst_port = dst_port;
    doc_->edges.push_back(std::move(e));
    rebuildLayout();
    return true;
}

void CanvasComponent::addRegistryNode(const NodeKindEntry& entry)
{
    if (!entry.menu_add || doc_ == nullptr) return;
    recordUndo();
    entry.menu_add(*doc_);
    rebuildLayout();
    repaint();
}

namespace {
enum ChainMenuId { kChainSave = 1, kChainUpdate, kChainUngroup, kChainOpen,
                   kChainCut, kChainCopy, kChainDuplicate, kChainDelete };
}

bool CanvasComponent::saveAsChainScripted(const juce::var& op, juce::DynamicObject& result)
{
    const auto suggested = saveAsChainSuggestion();
    result.setProperty("shown", suggested.has_value());
    if (!suggested) return true;
    result.setProperty("suggested", *suggested);
    if (!op.hasProperty("name")) return true;
    bool asked = false;
    saveAsChainAnswered(op["name"].toString(), [&](std::function<void()> save) {
        asked = true;
        if ((bool) op["replace"]) save();
    });
    result.setProperty("asked_replace", asked);
    return true;
}

void CanvasComponent::warn(const juce::String& title, const juce::String& message)
{
    if (script_warnings_ != nullptr)
        script_warnings_->add(title + ": " + message);
    else
        juce::AlertWindow::showMessageBoxAsync(
            juce::AlertWindow::WarningIcon, title, message);
}

bool CanvasComponent::applyScriptOp(const juce::var& op,
                                    juce::StringArray& warnings,
                                    juce::String& error,
                                    juce::DynamicObject& result)
{
    if (doc_ == nullptr) { error = "no document"; return false; }
    const auto name = op["op"].toString();
    auto node_index = [this, &error](const juce::var& id) {
        const int i = indexOf(id.toString());
        if (i < 0) error = "no node " + id.toString();
        return i;
    };
    auto point = [&op]() -> std::optional<juce::Point<float>> {
        if (!op.hasProperty("x")) return std::nullopt;
        return juce::Point<float>((float) (double) op["x"], (float) (double) op["y"]);
    };
    // Warnings land in `warnings` instead of opening dialogs.
    script_warnings_ = &warnings;
    struct Reset { juce::StringArray*& p; ~Reset() { p = nullptr; } } reset{ script_warnings_ };

    if (name == "connect")
    {
        const int src = node_index(op["src"]);
        const int dst = node_index(op["dst"]);
        if (src < 0 || dst < 0) return false;
        const auto port = op["port"];
        addEdgeToDoc(src, dst, port.toString() == "midi" ? kMidiPort
                                                         : (int) port);
        return true;
    }
    if (name == "add")
    {
        add_at_ = point();
        if (op["kind"].toString() == "channel_split")
        { addChannelSplitStereo(); return true; }
        if (const auto k = op["kind"].toString(); chains::isPortKind(k))
        {
            if (scope_.isEmpty()) { add_at_.reset(); error = "open a chain to add a port"; return false; }
            addPort(k.startsWith("midi_"), k.endsWith("inlet"));
            return true;
        }
        if (const auto* entry = findKind(op["kind"].toString()))
        { addRegistryNode(*entry); return true; }
        add_at_.reset();
        error = "no addable kind " + op["kind"].toString();
        return false;
    }
    if (name == "delete")
    {
        const int i = node_index(op["id"]);
        if (i < 0) return false;
        selected_edge_ = -1;
        selection_ = { nodes_[(size_t) i].id };
        deleteSelection();
        return true;
    }
    if (name == "properties")
    {
        const auto id = op["id"].toString();
        if (node_index(id) < 0) return false;
        auto aw = createPropertiesFor(id);
        if (aw == nullptr) { error = "no registry entry"; return false; }
        // Fields are set as the user would type or pick them.
        if (auto* fields = op["fields"].getDynamicObject())
            for (const auto& f : fields->getProperties())
            {
                const auto key = f.name.toString();
                if (auto* te = aw->getTextEditor(key))
                    te->setText(f.value.toString(), false);
                else if (auto* cb = aw->getComboBoxComponent(key))
                    cb->setText(f.value.toString(), juce::dontSendNotification);
                else { error = "no field " + key; return false; }
            }
        applyPropertiesFor(id, *aw);
        return true;
    }
    if (name == "undo") { undo(); return true; }
    if (name == "redo") { redo(); return true; }
    if (name == "select")
    {
        juce::StringArray ids;
        if (const auto* arr = op["ids"].getArray())
            for (const auto& id : *arr)
            {
                if (node_index(id) < 0) return false;
                ids.add(id.toString());
            }
        setSelection(ids);
        return true;
    }
    if (name == "select_all")       { selectAll();          return true; }
    if (name == "copy")             { copySelection();      return true; }
    if (name == "cut")              { cutSelection();       return true; }
    if (name == "paste")            { paste(point());       return true; }
    if (name == "duplicate")        { duplicateSelection(); return true; }
    if (name == "delete_selection") { deleteSelection();    return true; }
    if (name == "move")
    {
        // A drag release: the same steps as mouseUp after MovingNodes.
        const int i = node_index(op["id"]);
        if (i < 0) return false;
        const auto to = point();
        if (!to) { error = "move needs x and y"; return false; }
        nodes_[(size_t) i].bounds.setPosition(*to);
        const int target = insertTargetFor(i);
        UndoGroup group(*this);
        recordUndo();
        storePosition(nodes_[(size_t) i].id, *to);
        if (target >= 0) insertOnEdge(i, target);
        rebuildLayout();
        return true;
    }
    if (name == "drop")
    {
        juce::StringArray files;
        if (const auto* arr = op["files"].getArray())
            for (const auto& f : *arr) files.add(f.toString());
        if (!isInterestedInFileDrag(files)) { error = "no usable file"; return false; }
        const auto at = point().value_or(juce::Point<float>());
        const auto pos = at.transformedBy(viewTransform());
        filesDropped(files, juce::roundToInt(pos.x), juce::roundToInt(pos.y));
        return true;
    }
    if (name == "quick_add")
    {
        showQuickAdd(point());
        const bool ran = quick_add_ != nullptr && quick_add_->runFirstMatch(op["query"].toString());
        quick_add_.reset();
        if (!ran) error = "nothing matches " + op["query"].toString();
        return ran;
    }
    if (name == "bounds")   { result.setProperty("bounds", nodeBounds()); return true; }
    if (name == "view")
    {
        // Component = canvas * zoom + offset.
        result.setProperty("zoom", zoom_);
        result.setProperty("offset", juce::Array<juce::var>{ offset_.x, offset_.y });
        return true;
    }
    if (name == "chain_save")
    {
        if (op.hasProperty("chain"))
            return saveChainToLibrary(op["chain"].toString(), op["name"].toString(), error);
        if (!saveSelectionAsChain(op["name"].toString(), error)) return false;
        result.setProperty("id", selection_[0]);
        return true;
    }
    if (name == "chain_insert")
    {
        const auto file = op.hasProperty("file") ? juce::File(op["file"].toString())
                                                 : chains::fileFor(op["name"].toString());
        const auto cid = insertChain(file, point().value_or(viewCentre()), error);
        result.setProperty("id", cid);
        return cid.isNotEmpty();
    }
    if (name == "chain_ungroup") return ungroupChain(op["chain"].toString(), error);
    if (name == "key")
    {
        const auto key = juce::KeyPress::createFromDescription(op["key"].toString());
        if (!key.isValid()) { error = "bad key " + op["key"].toString(); return false; }
        result.setProperty("handled", keyPressed(key));
        return true;
    }
    if (name == "chain_menu")
    {
        // A right-click on the box: lists the menu, then runs "choose".
        const int i = node_index(op["chain"]);
        if (i < 0) return false;
        if (nodes_[(size_t) i].kind != "chain") { error = "not a chain: " + nodes_[(size_t) i].id; return false; }
        const auto cid = nodes_[(size_t) i].id;
        if (!isSelected(i)) selectOnly(cid);
        juce::Array<juce::var> items;
        int chosen = 0;
        bool enabled = false;
        for (const auto& item : chainMenuItems(cid))
        {
            if (item.id == 0) continue;
            auto* o = new juce::DynamicObject();
            o->setProperty("text", item.text);
            o->setProperty("enabled", item.enabled);
            items.add(juce::var(o));
            if (op.hasProperty("choose") && item.text.startsWith(op["choose"].toString()))
            { chosen = item.id; enabled = item.enabled; }
        }
        result.setProperty("items", items);
        if (!op.hasProperty("choose")) return true;
        if (chosen == 0) { error = "no menu item " + op["choose"].toString(); return false; }
        if (!enabled) { error = "menu item disabled: " + op["choose"].toString(); return false; }
        if (chosen == kChainSave) { selectOnly(cid); return saveAsChainScripted(op, result); }
        runChainMenuItem(cid, chosen);
        return true;
    }
    if (name == "save_as_chain") return saveAsChainScripted(op, result);
    if (name == "open_chain")
    {
        const auto cid = op["chain"].toString();
        if (chainMembers(cid).isEmpty()) { error = "no chain " + cid; return false; }
        openChain(cid);
        return true;
    }
    if (name == "close_chain") { closeChain(); return true; }
    if (name == "chain_update")  return updateChainFromLibrary(op["chain"].toString(), error);
    if (name == "chains")
    {
        juce::Array<juce::var> list;
        for (const auto& c : doc_->chains)
        {
            auto* o = new juce::DynamicObject();
            o->setProperty("id", c.id);
            o->setProperty("source", c.source);
            juce::Array<juce::var> members;
            for (const auto& m : chainMembers(c.id)) members.add(m);
            o->setProperty("members", members);
            if (const int b = indexOf(c.id); b >= 0)
            {
                const auto& n = nodes_[(size_t) b];
                o->setProperty("box", juce::Array<juce::var>{ n.bounds.getX(), n.bounds.getY(),
                                                              n.bounds.getWidth(), n.bounds.getHeight() });
                juce::Array<juce::var> ins, outs;
                for (int i : n.ins)  ins.add(nodes_[(size_t) i].id);
                for (int i : n.outs) outs.add(nodes_[(size_t) i].id);
                o->setProperty("inlets", ins);
                o->setProperty("outlets", outs);
            }
            list.add(juce::var(o));
        }
        result.setProperty("chains", list);
        result.setProperty("open", scope_);
        juce::Array<juce::var> library;
        for (const auto& n : chains::names()) library.add(n);
        result.setProperty("library", library);
        return true;
    }
    if (name == "problems")
    {
        auto* o = new juce::DynamicObject();
        for (const auto& n : nodes_)
            if (!n.problems.isEmpty())
            {
                juce::Array<juce::var> lines;
                for (const auto& s : n.problems) lines.add(s);
                o->setProperty(n.id, lines);
            }
        result.setProperty("problems", juce::var(o));
        return true;
    }
    if (name == "meter")
    {
        const auto id = op["id"].toString();
        if (node_index(id) < 0) return false;
        if (const auto* peaks = op["peaks"].getArray())
            for (int c = 0; c < peaks->size(); ++c)
                feedMeter(id, c, (float) (double) (*peaks)[c], (double) op["t"]);
        return true;
    }
    if (name == "scope")
    {
        // Feeds bins as Live's timer does: "bins" is a list of
        // [lo, hi] * channels, oldest first.
        const auto id = op["id"].toString();
        if (node_index(id) < 0) return false;
        int channels = 0;
        for (const auto& s : doc_->scopes)
            if (s.id == id) channels = s.channels;
        if (channels == 0) { error = id + " is not a scope"; return false; }
        if (const auto* bins = op["bins"].getArray())
            for (const auto& b : *bins)
            {
                const auto* vals = b.getArray();
                if (vals == nullptr || vals->size() != channels * 2)
                {
                    error = "each bin needs " + juce::String(channels * 2) + " values";
                    return false;
                }
                std::vector<float> bin;
                for (const auto& x : *vals) bin.push_back((float) (double) x);
                feedScope(id, channels, bin.data());
            }
        return true;
    }
    if (name == "meter_state")
    {
        const auto id = op["id"].toString();
        if (node_index(id) < 0) return false;
        const auto& m = meters_[id];
        juce::Array<juce::var> level, hold;
        for (float v : m.level_db) level.add(v);
        for (float v : m.hold_db)  hold.add(v);
        result.setProperty("level_db", level);
        result.setProperty("hold_db", hold);
        result.setProperty("clip", m.clip);
        return true;
    }
    if (name == "tooltip")
    {
        // At canvas point x, y, or at port `id`'s pin on its chain box.
        juce::Point<float> at;
        if (const auto xy = point()) at = *xy;
        else
        {
            const int i = node_index(op["id"]);
            if (i < 0 || nodes_[(size_t) i].box < 0) { error = "no pin " + op["id"].toString(); return false; }
            const auto& n = nodes_[(size_t) i];
            at = boxPinPos(nodes_[(size_t) n.box], n.slot, n.port_dir < 0);
        }
        result.setProperty("tooltip", pinTooltip(at));
        return true;
    }
    if (name == "drag")
    {
        // A left-button drag between canvas points "from" and "to",
        // through mouseDown, mouseDrag and mouseUp.
        const auto* from = op["from"].getArray();
        const auto* to   = op["to"].getArray();
        if (from == nullptr || to == nullptr || from->size() != 2 || to->size() != 2)
        { error = "drag needs from: [x, y] and to: [x, y]"; return false; }
        const juce::Point<float> a((float) (double) (*from)[0], (float) (double) (*from)[1]);
        const juce::Point<float> b((float) (double) (*to)[0],   (float) (double) (*to)[1]);
        // "shift": true / "cmd": true hold Shift / Cmd through the drag.
        const juce::ModifierKeys mods(juce::ModifierKeys::leftButtonModifier
                                      | ((bool) op["shift"] ? juce::ModifierKeys::shiftModifier : 0)
                                      | ((bool) op["cmd"] ? juce::ModifierKeys::commandModifier : 0));
        auto src = juce::Desktop::getInstance().getMainMouseSource();
        const auto down = a.transformedBy(viewTransform());
        auto event = [&](juce::Point<float> canvas_pos) {
            const auto pos = canvas_pos.transformedBy(viewTransform());
            return juce::MouseEvent(src, pos, mods, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f,
                                    this, this, juce::Time::getCurrentTime(), down,
                                    juce::Time::getCurrentTime(), 1, false);
        };
        mouseDown(event(a));
        mouseDrag(event(b));
        if (!op.hasProperty("release") || (bool) op["release"]) mouseUp(event(b));   // false: hold, for a snapshot
        return true;
    }
    if (name == "click")
    {
        // A node's centre, canvas point x, y, or the open chain's bar.
        juce::Point<float> pos;
        if ((bool) op["bar"])
        {
            if (scope_.isEmpty()) { error = "no chain is open"; return false; }
            pos = scopeBar().getCentre();
        }
        else if (const auto xy = point()) pos = xy->transformedBy(viewTransform());
        else
        {
            const int i = node_index(op["id"]);
            if (i < 0) return false;
            pos = nodes_[(size_t) i].bounds.getCentre().transformedBy(viewTransform());
        }
        // "cmd": true holds Cmd.
        const juce::ModifierKeys mods(juce::ModifierKeys::leftButtonModifier
                                      | ((bool) op["cmd"] ? juce::ModifierKeys::commandModifier : 0));
        auto src = juce::Desktop::getInstance().getMainMouseSource();
        const juce::MouseEvent ev(src, pos, mods, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f,
                                  this, this, juce::Time::getCurrentTime(), pos,
                                  juce::Time::getCurrentTime(), 1, false);
        mouseDown(ev);
        mouseUp(ev);
        return true;
    }
    if (name == "grid")
    {
        // A step_sequencer's geometry, for scripted clicks: "cells" [lane][step]
        // and "labels" [lane] as [x, y, w, h]; "add"; "on" [lane][step];
        // "velocity" [lane][step]; "notes" [lane][step]; "cursor" text.
        const int i = node_index(op["id"]);
        if (i < 0) return false;
        const auto& n = nodes_[(size_t) i];
        const auto* sp = stepSpec(n.id);
        if (sp == nullptr) { error = n.id + " is not a step_sequencer"; return false; }
        auto rect = [](juce::Rectangle<float> r) {
            return juce::var(juce::Array<juce::var>{ r.getX(), r.getY(), r.getWidth(), r.getHeight() });
        };
        juce::Array<juce::var> cells, labels, on, vel, notes, mutes, solos;
        for (int k = 0; k < (int) sp->lanes.size(); ++k)
        {
            juce::Array<juce::var> c, o, v, nt;
            for (int j = 0; j < sp->lanes[(size_t) k].steps; ++j)
            {
                c.add(rect(gridCell(n, k, j)));
                o.add(gridCellOn(n.id, k, j));
                v.add(gridCellVelocity(n.id, k, j));
                nt.add(gridCellNote(n.id, k, j));
            }
            cells.add(c); on.add(o); vel.add(v); notes.add(nt);
            labels.add(rect(gridLabel(n, k)));
            mutes.add(rect(gridToggle(n, k, false)));
            solos.add(rect(gridToggle(n, k, true)));
        }
        result.setProperty("cells", cells);
        result.setProperty("labels", labels);
        result.setProperty("on", on);
        result.setProperty("velocity", vel);
        result.setProperty("notes", notes);
        result.setProperty("mute", mutes);
        result.setProperty("solo", solos);
        result.setProperty("add", rect(gridRow(n, (int) sp->lanes.size())));

        result.setProperty("cursor", gridCursorText());
        juce::Array<juce::var> sel;
        if (grid_cursor_.id == n.id)
            for (const auto& [l, j] : grid_sel_) sel.add(juce::Array<juce::var>{ l, j });
        result.setProperty("selected", sel);
        return true;
    }
    if (name == "midi_note")
    {
        // A note-on from the MIDI input, as the app's note-entry poll delivers it.
        result.setProperty("handled", gridNoteIn((int) op["note"],
                                                 op.hasProperty("velocity") ? (int) op["velocity"] : 100));
        return true;
    }
    if (name == "step_editor")
    {
        // The open step editor: "open", and its "note" and "velocity" text.
        // Given "note" and "velocity", it types them and presses Return;
        // "error" names an invalid field.
        result.setProperty("open", step_editor_ != nullptr);
        if (step_editor_ == nullptr) return true;
        result.setProperty("note", step_editor_->note());
        result.setProperty("velocity", step_editor_->velocity());
        if (!(op.hasProperty("note") && op.hasProperty("velocity"))) return true;
        step_editor_->setFields(op["note"].toString(), op["velocity"].toString());
        const auto bad = step_editor_->submit();
        if (bad.isEmpty()) step_editor_.reset();   // what the queued close does
        result.setProperty("open", step_editor_ != nullptr);
        if (bad.isNotEmpty()) { error = "invalid " + bad; return false; }
        return true;
    }
    if (name == "lane_menu")
    {
        // A right-click on a lane, or on its step "step": result "items"
        // [{text, enabled}]; runs the item whose text starts with "choose",
        // with "fields" for its dialog.
        const int i = node_index(op["id"]);
        if (i < 0) return false;
        const auto id = nodes_[(size_t) i].id;
        const int lane = (int) op["lane"];
        const auto* sp = stepSpec(id);
        if (sp == nullptr || lane < 0 || lane >= (int) sp->lanes.size())
        { error = "no lane " + juce::String(lane) + " in " + id; return false; }
        juce::Array<juce::var> items;
        int chosen = 0;
        const auto choose = op["choose"].toString();
        const int step = op.hasProperty("step") ? (int) op["step"] : -1;
        for (const auto& item : laneMenuItems(id, lane, step))
        {
            if (item.id == 0) continue;
            auto* o = new juce::DynamicObject();
            o->setProperty("text", item.text);
            o->setProperty("enabled", item.enabled);
            items.add(juce::var(o));
            if (choose.isNotEmpty() && item.text.startsWith(choose) && item.enabled)
                chosen = item.id;
        }
        result.setProperty("items", items);
        if (choose.isNotEmpty())
        {
            if (chosen == 0) { error = "no enabled item " + choose; return false; }
            if (!runLaneMenuItem(id, lane, chosen,
                                 op["fields"].isObject() ? op["fields"]
                                                         : juce::var(new juce::DynamicObject()),
                                 step))
            { error = "invalid fields for " + choose; return false; }
        }
        return true;
    }
    if (name == "convert_to_step_sequencer")
    {
        const int i = node_index(op["id"]);
        if (i < 0) return false;
        if (!convertToStepSequencer(nodes_[(size_t) i].id))
        { error = op["id"].toString() + " is not a sequencer"; return false; }
        return true;
    }
    if (name == "fit")
    {
        fitToView();
        result.setProperty("zoom", zoom_);
        return true;
    }
    error = "unknown op " + name;
    return false;
}

void CanvasComponent::setLiveProject(project::LoadedProject* lp)
{
    live_project_ = lp;
    loads_.clear();
    if (lp != nullptr) startTimerHz(30);
    else               stopTimer();
    repaint();
}

void CanvasComponent::timerCallback()
{
    // Meters: the highest peak since the last tick, per channel. Live's
    // meter_states follow the document it compiled, so match by id.
    if (live_project_ != nullptr)
    {
        const double now = juce::Time::getMillisecondCounterHiRes() * 0.001;
        const auto& meters = live_project_->doc.meters;
        for (size_t k = 0; k < meters.size() && k < live_project_->meter_states.size(); ++k)
        {
            auto* st = live_project_->meter_states[k].get();
            for (int c = 0; c < (int) st->held.size(); ++c)
                feedMeter(meters[k].id, c, st->take(c), now);
        }

        // Scopes: append the queued bins to each view's ring.
        const auto& scopes = live_project_->doc.scopes;
        for (size_t k = 0; k < scopes.size() && k < live_project_->scope_states.size(); ++k)
        {
            auto& st = *live_project_->scope_states[k];
            const auto r = st.fifo.read(st.fifo.getNumReady());
            r.forEach([&](int index) {
                feedScope(scopes[k].id, st.channels,
                          st.bins.data() + (size_t) index * (size_t) st.channels * 2);
            });
        }

        // MIDI monitors: the newest kMonitorLines events as text.
        const auto& mons = live_project_->doc.midi_monitors;
        const double sr  = (double) live_project_->doc.sample_rate;
        for (size_t k = 0; k < mons.size() && k < live_project_->monitor_states.size(); ++k)
        {
            auto& st = *live_project_->monitor_states[k];
            auto& v  = monitors_[mons[k].id];
            const auto r = st.fifo.read(st.fifo.getNumReady());
            r.forEach([&](int index) { v.lines.add(describeMidi(st.events[(size_t) index], sr)); });
            if (v.lines.size() > kMonitorLines)
                v.lines.removeRange(0, v.lines.size() - kMonitorLines);
            v.total = st.total.load(std::memory_order_relaxed);
        }
    }
    // Plugin load: processing time over the real time rendered, sampled
    // every 15 ticks (0.5 s).
    if (live_project_ != nullptr && live_project_->graph != nullptr
        && ++load_ticks_ >= 15)
    {
        load_ticks_ = 0;
        const double sr = (double) live_project_->doc.sample_rate;
        for (const auto& p : live_project_->doc.plugins)
        {
            auto it = live_project_->node_ids.find(p.id.toStdString());
            if (it == live_project_->node_ids.end()) continue;
            const auto [seconds, frames] = live_project_->graph->nodeTime(it->second);
            auto& m = loads_[p.id];
            if (frames > m.frames && m.frames > 0)
                m.load = (float) ((seconds - m.seconds) / ((double) (frames - m.frames) / sr));
            m.seconds = seconds;
            m.frames  = frames;
        }
    }
    repaint();
}

int CanvasComponent::latencyOf(const juce::String& id) const
{
    if (live_project_ != nullptr)
        for (size_t k = 0; k < live_project_->doc.plugins.size(); ++k)
            if (live_project_->doc.plugins[k].id == id && k < live_project_->plugins.size()
                && live_project_->plugins[k] != nullptr)
                return std::max(0, mh_get_latency_samples_rt(live_project_->plugins[k]));
    if (doc_ != nullptr)
        for (const auto& p : doc_->plugins)
            if (p.id == id) return p.probed_latency;
    return -1;
}

float CanvasComponent::loadOf(const juce::String& id) const
{
    if (live_project_ == nullptr) return -1.0f;
    auto it = loads_.find(id);
    return it == loads_.end() ? -1.0f : it->second.load;
}

juce::AlertWindow* CanvasComponent::createPropertiesDialog(
    const NodeKindEntry& entry, int spec_index) const
{
    auto* aw = new juce::AlertWindow(
        "Node properties",
        entry.dialog_title(*doc_, spec_index),
        juce::AlertWindow::QuestionIcon);
    // Every kind shares an editable id field.
    aw->addTextEditor("id", entry.id_at(*doc_, spec_index), "id");
    entry.dialog_emit(*doc_, spec_index, *aw);
    return aw;
}

void CanvasComponent::applyPropertiesDialog(juce::AlertWindow& aw,
                                            const NodeKindEntry& entry,
                                            int spec_index)
{
    if (doc_ == nullptr) return;
    const auto new_id = aw.getTextEditorContents("id").trim();
    if (new_id.isEmpty()) return;
    // A duplicate id merges two nodes on the canvas and makes the saved
    // file fail to load.
    if (new_id != entry.id_at(*doc_, spec_index) && idInUse(*doc_, new_id))
    {
        warn("Id already in use",
             "Another node is already called \"" + new_id
                 + "\". Node ids must be unique.");
        return;
    }
    // A typed relative path resolves against the project folder, as the
    // loader resolves one read from the file. juce::File needs it absolute.
    for (const char* key : { "source", "sink" })
        if (auto* te = aw.getTextEditor(key))
        {
            const auto text = te->getText().trim();
            if (text.isEmpty() || juce::File::isAbsolutePath(text)) continue;
            if (project_dir_ == juce::File())
            {
                warn("Path is relative",
                     "\"" + text + "\" is relative and the project is not saved "
                     "yet. Enter an absolute path, or save the project first.");
                return;
            }
            te->setText(project_dir_.getChildFile(text).getFullPathName(), false);
        }

    NodeKindEntry::RenameFn rename =
        [this](const juce::String& old_id, const juce::String& nid) {
            for (auto& e : doc_->edges)
            {
                if (e.src == old_id) e.src = nid;
                if (e.dst == old_id) e.dst = nid;
            }
            for (auto& a : doc_->automation)
                if (a.node == old_id) a.node = nid;
            auto it = doc_->layout.find(old_id.toStdString());
            if (it != doc_->layout.end())
            {
                doc_->layout[nid.toStdString()] = it->second;
                doc_->layout.erase(it);
            }
            if (on_node_renamed_) on_node_renamed_(old_id, nid);
        };

    recordUndo();
    entry.dialog_apply(*doc_, spec_index, aw, new_id, rename);
    FlagOff no_adopt(adopting_);
    rebuildLayout();
    repaint();
}

void CanvasComponent::addChannelSplitStereo()
{
    if (doc_ == nullptr) return;
    // "Channel split" is two pick_channel nodes (one per channel).
    // No grouped doc-level entity -- they're independent specs.
    auto unique_id = [&](const juce::String& prefix) -> juce::String {
        int n = 1;
        juce::String id;
        do { id = prefix + juce::String(n++); }
        while (idInUse(*doc_, id));
        return id;
    };
    recordUndo();
    for (int c = 0; c < 2; ++c)
    {
        project::PickChannelNodeSpec s;
        s.id = unique_id(c == 0 ? "L" : "R");
        s.in_channels   = 2;
        s.channel_index = c;
        doc_->pick_channels.push_back(std::move(s));
    }
    rebuildLayout();
    repaint();
}

void CanvasComponent::addInputNode()
{
    chooser_ = std::make_unique<juce::FileChooser>(
        "Choose an input WAV/FLAC source",
        juce::File(),
        "*.wav;*.flac;*.mp3;*.ogg");
    const int flags = juce::FileBrowserComponent::openMode
                    | juce::FileBrowserComponent::canSelectFiles;
    chooser_->launchAsync(flags,
        [this, at = std::exchange(add_at_, std::nullopt)](const juce::FileChooser& fc) {
            const auto file = fc.getResult();
            if (file == juce::File() || doc_ == nullptr) return;
            add_at_ = at;
            addInputFromFile(file);
        });
}

void CanvasComponent::addInputFromFile(const juce::File& file)
{
    const auto at = std::exchange(add_at_, std::nullopt);
    if (doc_ == nullptr) return;
    // Probe the file to take its actual channel count + sr.
    char err[256] = {0};
    MH_AudioFileInfo info{};
    if (!mh_audio_get_file_info(file.getFullPathName().toRawUTF8(),
                                &info, err, sizeof(err)))
    {
        warn("Failed to read audio file", juce::String(err));
        return;
    }
    // Commit the input node with a chosen resample flag.
    auto commit = [this, file, at, ch = (int) info.channels](bool resample) {
        if (doc_ == nullptr) return;
        project::InputNodeSpec n;
        n.id       = generateUniqueId("in");
        n.channels = ch;
        n.source   = file;
        n.resample = resample;
        recordUndo();
        doc_->inputs.push_back(std::move(n));
        add_at_ = at;
        rebuildLayout();
        repaint();
    };

    if ((int) info.sample_rate != doc_->sample_rate && script_warnings_ == nullptr)
    {
        // Offer to resample instead of adding a node that will
        // fail at render (both loaders reject a rate mismatch
        // unless the input opts into resampling).
        juce::AlertWindow::showOkCancelBox(
            juce::AlertWindow::WarningIcon,
            "Sample rate mismatch",
            "File is " + juce::String((int) info.sample_rate)
          + " Hz but the project is "
          + juce::String(doc_->sample_rate)
          + " Hz.\n\nResample the input to the project rate on "
            "render? (Otherwise the node is added as-is and the "
            "render will fail until rates match.)",
            "Resample", "Add as-is",
            /*associatedComponent=*/nullptr,
            juce::ModalCallbackFunction::create(
                [commit](int result) { commit(result == 1); }));
    }
    else
    {
        // Scripted: resample, as the dialog's default button does.
        commit((int) info.sample_rate != doc_->sample_rate);
    }
}

void CanvasComponent::addMidiInputFromFile(const juce::File& file)
{
    if (doc_ == nullptr) return;
    project::MidiInputNodeSpec n;
    n.id     = generateUniqueId("midi");
    n.source = file;
    recordUndo();
    doc_->midi_inputs.push_back(std::move(n));
    rebuildLayout();
    repaint();
}

void CanvasComponent::addOutputNode()
{
    chooser_ = std::make_unique<juce::FileChooser>(
        "Choose an output WAV/FLAC file",
        juce::File(),
        "*.wav;*.flac");
    const int flags = juce::FileBrowserComponent::saveMode
                    | juce::FileBrowserComponent::canSelectFiles
                    | juce::FileBrowserComponent::warnAboutOverwriting;
    chooser_->launchAsync(flags,
        [this, at = std::exchange(add_at_, std::nullopt)](const juce::FileChooser& fc) {
            const auto file = fc.getResult();
            if (file == juce::File() || doc_ == nullptr) return;

            add_at_ = at;
            project::OutputNodeSpec n;
            n.id        = generateUniqueId("out");
            n.channels  = 2;     // sensible default; user can edit JSON
            n.bit_depth = 24;
            n.sink      = file;
            recordUndo();
            doc_->outputs.push_back(std::move(n));
            rebuildLayout();
            repaint();
        });
}

juce::String CanvasComponent::generateUniqueId(const juce::String& prefix) const
{
    if (doc_ == nullptr) return prefix + "_1";
    for (int i = 1;; ++i)
    {
        const auto candidate = scoped(prefix + "_" + juce::String(i));
        if (!idInUse(*doc_, candidate)) return candidate;
    }
}


void CanvasComponent::addPluginNode()
{
    // Prefer the application's shared library picker (scanned list +
    // browse + scan). Fall back to a raw file chooser when the canvas is
    // used standalone (no application wired the callback). The position
    // waits in pending_plugin_at_ until the plugin arrives.
    add_at_.reset();
    if (on_add_plugin_requested_)
    {
        on_add_plugin_requested_();
        return;
    }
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
            addPluginFromFile(file);
        });
}

void CanvasComponent::addPluginFromFile(const juce::File& file,
                                       std::optional<bool> is_instrument)
{
    if (doc_ == nullptr || file == juce::File()) return;
    if (pending_plugin_at_) add_at_ = std::exchange(pending_plugin_at_, std::nullopt);
    project::PluginNodeSpec p;
    p.path = file;
    probeAndAddPlugin(std::move(p), /*probe_desc_xml=*/{}, is_instrument);
}

void CanvasComponent::addPluginFromDescription(const juce::PluginDescription& pd)
{
    if (doc_ == nullptr) return;
    if (pending_plugin_at_) add_at_ = std::exchange(pending_plugin_at_, std::nullopt);

    // isInstrument is the plugin's own declared category (VST3 kInstrument,
    // AU 'aumu', LV2 InstrumentPlugin) and is the only reliable synth-vs-fx
    // signal -- an instantiated instrument can look exactly like an effect
    // (Surge XT is an instrument whose sole input bus is a stereo audio in).
    // A scanned description carries it; the "Browse to file..." fallback
    // synthesizes a description holding nothing but a path, so its
    // isInstrument is a meaningless default. A non-empty name is what tells
    // the two apart -- only then is the flag worth trusting.
    const std::optional<bool> is_instrument
        = pd.name.isNotEmpty() ? std::optional<bool>(pd.isInstrument)
                               : std::nullopt;

    // Path-based formats (VST3, LV2, CLAP, or a browsed file) keep loading
    // by path. AudioUnits (no file) and one plugin of several in a .clap
    // take the descriptor route.
    const juce::File f(pd.fileOrIdentifier);
    if (loadsByPath(pd))
    {
        addPluginFromFile(f, is_instrument);
        return;
    }

    project::PluginNodeSpec p;
    p.display_name = pd.name;
    juce::String pd_xml;
    if (auto xml = pd.createXml())
    {
        pd_xml = xml->toString();
        juce::MemoryOutputStream os;
        juce::Base64::convertToBase64(os, pd_xml.toRawUTF8(),
                                      pd_xml.getNumBytesAsUTF8());
        p.descriptor = os.toString();
    }
    probeAndAddPlugin(std::move(p), pd_xml, is_instrument);
}

// Shared tail for both add paths: probe the plugin (via descriptor when
// `probe_desc_xml` is set, else by path), cache channel/MIDI info for
// connect-time validation, name it, and push it as an undoable edit.
void CanvasComponent::probeAndAddPlugin(project::PluginNodeSpec p,
                                        const juce::String& probe_desc_xml,
                                        std::optional<bool> is_instrument)
{
    // Use the project's sample_rate / block_size so prepareToPlay matches
    // what loadProject will request later.
    char err[256] = {0};
    const bool via_desc = probe_desc_xml.isNotEmpty();
    MH_Plugin* probe = via_desc
        ? mh_open_desc(probe_desc_xml.toRawUTF8(),
                       (double) doc_->sample_rate, doc_->block_size,
                       /*req_in=*/0, /*req_out=*/0, err, sizeof(err))
        : mh_open(p.path.getFullPathName().toRawUTF8(),
                  (double) doc_->sample_rate, doc_->block_size,
                  /*req_in=*/0, /*req_out=*/0, err, sizeof(err));
    // Default to "fx"; "synth" when the plugin is an instrument.
    juce::String id_prefix = "fx";
    if (is_instrument.has_value())
        id_prefix = *is_instrument ? "synth" : "fx";
    if (probe != nullptr)
    {
        MH_Info info{};
        if (mh_get_info(probe, &info))
        {
            p.probed_in_channels  = info.num_input_ch;
            p.probed_out_channels = info.num_output_ch;
            p.accepts_midi        = info.accepts_midi != 0;
            p.produces_midi       = info.produces_midi != 0;
            p.probed_latency      = std::max(0, mh_get_latency_samples(probe));
            // Fallback for callers with no declared category (the raw
            // file-chooser path). An instantiated plugin does not expose its
            // category, so this only guesses: "no audio in, or pure MIDI"
            // catches classic synths but misses instruments that also take
            // audio in, and every MIDI-driven effect would break the
            // converse test on accepts_midi. Measured over 36 installed
            // plugins this errs on 6, all instruments-with-audio-in.
            if (! is_instrument.has_value()
                && (info.num_input_ch == 0 || info.is_midi_effect))
                id_prefix = "synth";
        }
        mh_close(probe);
    }
    else
    {
        juce::AlertWindow::showMessageBoxAsync(
            juce::AlertWindow::WarningIcon,
            "Could not probe plugin",
            juce::String(via_desc ? "mh_open_desc failed: "
                                  : "mh_open failed: ")
                + juce::String(static_cast<const char*>(err))
                + "\n\nAdding the node anyway; channel "
                  "validation at connect time will be disabled "
                  "until the next load.");
    }
    p.id = generateUniqueId(id_prefix);
    recordUndo();
    doc_->plugins.push_back(std::move(p));
    rebuildLayout();
    repaint();
}

} // namespace minihost_desktop

// ----- chains ----- //

namespace minihost_desktop {

juce::String CanvasComponent::chainOf(const juce::String& node_id) const
{
    if (doc_ == nullptr) return {};
    for (const auto& c : doc_->chains)
    {
        const auto rest = node_id.fromFirstOccurrenceOf(c.id + "/", false, false);
        if (node_id.startsWith(c.id + "/") && rest.isNotEmpty() && !rest.contains("/"))
            return c.id;
    }
    return {};
}

juce::StringArray CanvasComponent::chainMembers(const juce::String& cid) const
{
    juce::StringArray out;
    for (const auto& n : nodes_)
        if (chainOf(n.id) == cid) out.add(n.id);
    return out;
}

void CanvasComponent::openChain(const juce::String& cid)
{
    if (doc_ == nullptr || cid == scope_ || chainMembers(cid).isEmpty()) return;
    if (scope_.isEmpty()) { top_zoom_ = zoom_; top_offset_ = offset_; }
    scope_ = cid;
    selected_edge_ = -1;
    selection_.clear();
    known_ids_.clear();  // a scope change adds nothing
    rebuildLayout();
    fitToView();
    notifySelection();
}

void CanvasComponent::closeChain()
{
    if (scope_.isEmpty()) return;
    const auto cid = scope_;
    scope_.clear();
    selected_edge_ = -1;
    selection_.clear();
    known_ids_.clear();
    rebuildLayout();
    zoom_   = top_zoom_;
    offset_ = top_offset_;
    syncProxies();
    selectOnly(cid);
    repaint();
}

void CanvasComponent::adoptIntoScope(const juce::StringArray& fresh)
{
    for (const auto& id : fresh)
    {
        const int i = indexOf(id);
        if (i < 0) continue;
        const auto kind = nodes_[(size_t) i].kind;
        if (chains::forbiddenKind(kind))
        {
            removeNodeFromDoc(i);
            warn("Cannot add " + id, "A " + kind + " node cannot be inside a chain. "
                 "Close the chain to add it to the project.");
            continue;
        }
        const auto local = id.fromLastOccurrenceOf("/", false, false);
        auto to = scoped(local);
        for (int k = 2; idInUse(*doc_, to); ++k) to = scoped(local + "_" + juce::String(k));
        renameNode(id, to);
    }
    rebuildLayout();
}

void CanvasComponent::renameNode(const juce::String& from, const juce::String& to)
{
    const int i = indexOf(from);
    const auto* entry = i >= 0 ? findKind(nodes_[(size_t) i].kind) : nullptr;
    const auto v = i >= 0 ? serializeNode(i) : juce::var();
    if (entry == nullptr || v.isVoid()) return;
    entry->erase_by_id(*doc_, from);
    try { entry->parse(v, to, *doc_, project_dir_); }
    catch (const std::exception& e) { warn("Cannot add " + to, e.what()); return; }
    for (auto& e : doc_->edges)
    {
        if (e.src == from) e.src = to;
        if (e.dst == from) e.dst = to;
    }
    for (auto& a : doc_->automation)
        if (a.node == from) a.node = to;
    if (auto it = doc_->layout.find(from.toStdString()); it != doc_->layout.end())
    {
        doc_->layout[to.toStdString()] = it->second;
        doc_->layout.erase(from.toStdString());
    }
}

void CanvasComponent::addPort(bool midi, bool in)
{
    if (doc_ == nullptr || scope_.isEmpty()) { add_at_.reset(); return; }
    recordUndo();
    if (midi)
    {
        project::MidiPortNodeSpec p;
        p.id = generateUniqueId(in ? "midi_inlet" : "midi_outlet");
        (in ? doc_->midi_inlets : doc_->midi_outlets).push_back(std::move(p));
    }
    else
    {
        project::AudioPortNodeSpec p;
        p.id = generateUniqueId(in ? "inlet" : "outlet");
        (in ? doc_->audio_inlets : doc_->audio_outlets).push_back(std::move(p));
    }
    rebuildLayout();
    repaint();
}

void CanvasComponent::startMove(int node_index, juce::Point<float> p)
{
    drag_kind_     = DragKind::MovingNodes;
    dragging_node_ = node_index;
    drag_start_    = p;
    move_start_.clear();
    for (int i = 0; i < (int) nodes_.size(); ++i)
        if (isSelected(i)) move_start_.push_back({ i, nodes_[(size_t) i].bounds.getPosition() });
    repaint();
}

juce::String CanvasComponent::freeChainId(const juce::String& name) const
{
    juce::String stem;
    for (auto ch : name.toLowerCase())
        stem << (juce::CharacterFunctions::isLetterOrDigit(ch) ? juce::String::charToString(ch) : "_");
    stem = stem.trimCharactersAtStart("_").trimCharactersAtEnd("_");
    if (stem.isEmpty()) stem = "chain";
    auto taken = [this](const juce::String& id) {
        if (idInUse(*doc_, id)) return true;
        for (const auto& c : doc_->chains) if (c.id == id) return true;
        for (const auto& n : nodes_) if (n.id.startsWith(id + "/")) return true;
        return false;
    };
    if (!taken(stem)) return stem;
    for (int i = 2;; ++i)
        if (!taken(stem + "_" + juce::String(i))) return stem + "_" + juce::String(i);
}

juce::var CanvasComponent::serializedAsShown() const
{
    // Auto-placed nodes have no layout entry; record where they are drawn,
    // so ids that change keep their place.
    auto j = juce::JSON::parse(project::serializeProject(*doc_));
    if (!j["layout"].isObject())
        j.getDynamicObject()->setProperty("layout", juce::var(new juce::DynamicObject()));
    auto* layout = j["layout"].getDynamicObject();
    for (const auto& n : nodes_)
        if (!layout->hasProperty(n.id))
        {
            auto* o = new juce::DynamicObject();
            o->setProperty("x", (double) n.bounds.getX());
            o->setProperty("y", (double) n.bounds.getY());
            layout->setProperty(n.id, juce::var(o));
        }
    return j;
}

bool CanvasComponent::editAsJson(const std::function<void(juce::var&)>& fn, juce::String& error)
{
    if (doc_ == nullptr) { error = "no document"; return false; }
    try
    {
        auto j = serializedAsShown();
        fn(j);
        auto next = project::parseProject(j, project_dir_, /*require_output=*/false);
        UndoGroup group(*this);
        recordUndo();
        *doc_ = std::move(next);
    }
    catch (const std::exception& e)
    {
        error = e.what();
        return false;
    }
    selected_edge_ = -1;
    FlagOff no_adopt(adopting_);
    rebuildLayout();
    repaint();
    return true;
}

bool CanvasComponent::saveChainToLibrary(const juce::String& cid, const juce::String& name,
                                         juce::String& error)
{
    if (!chains::validName(name)) { error = "invalid chain name '" + name + "'"; return false; }
    try
    {
        const auto j = serializedAsShown();
        chains::writeChain(chains::fileFor(name), chains::extract(j, cid, name));
    }
    catch (const std::exception& e)
    {
        error = e.what();
        return false;
    }
    for (auto& c : doc_->chains)
        if (c.id == cid && c.source != name)
        {
            recordUndo();
            c.source = name;
        }
    repaint();
    return true;
}

bool CanvasComponent::saveSelectionAsChain(const juce::String& name, juce::String& error)
{
    if (doc_ == nullptr || selection_.isEmpty()) { error = "select the nodes to save"; return false; }
    if (!chains::validName(name)) { error = "invalid chain name '" + name + "'"; return false; }
    if (selection_.size() == 1 && kindOf(selection_[0]) == "chain")
        return saveChainToLibrary(selection_[0], name, error);
    if (scope_.isNotEmpty()) { error = "chains cannot contain chains"; return false; }

    const auto cid = freeChainId(name);
    UndoGroup group(*this);
    auto channels_of = [this](const juce::String& id) {
        const auto lk = mapCanvasIndex(*doc_, indexOf(id));
        return lk.entry ? lk.entry->channels_for(*doc_, lk.spec_index, true) : -1;
    };
    if (!editAsJson([&](juce::var& j) { chains::group(j, selection_, cid, name, channels_of); },
                    error))
        return false;
    if (!saveChainToLibrary(cid, name, error)) return false;
    setSelection({ cid });
    return true;
}

juce::String CanvasComponent::insertChain(const juce::File& file, juce::Point<float> at,
                                          juce::String& error)
{
    if (doc_ == nullptr) { error = "no document"; return {}; }
    if (scope_.isNotEmpty()) { error = "chains cannot contain chains"; return {}; }
    juce::var chain;
    try { chain = chains::readChain(file); }
    catch (const std::exception& e) { error = e.what(); return {}; }
    const auto cid = freeChainId(chain["name"].toString().isNotEmpty()
                                     ? chain["name"].toString()
                                     : file.getFileNameWithoutExtension());
    if (!editAsJson([&](juce::var& j) { chains::insert(j, chain, cid, at); }, error))
        return {};
    setSelection({ cid });
    return cid;
}

bool CanvasComponent::ungroupChain(const juce::String& cid, juce::String& error)
{
    return editAsJson([&](juce::var& j) { chains::ungroup(j, cid); }, error);
}

bool CanvasComponent::updateChainFromLibrary(const juce::String& cid, juce::String& error)
{
    juce::String source;
    for (const auto& c : doc_->chains) if (c.id == cid) source = c.source;
    if (source.isEmpty()) { error = "chain " + cid + " has no library source"; return false; }
    juce::var chain;
    try { chain = chains::readChain(chains::fileFor(source)); }
    catch (const std::exception& e) { error = e.what(); return false; }
    return editAsJson([&](juce::var& j) { chains::replace(j, cid, chain); }, error);
}

std::optional<juce::String> CanvasComponent::saveAsChainSuggestion()
{
    if (doc_ == nullptr || selection_.isEmpty()) return std::nullopt;
    if (scope_.isNotEmpty() && !(selection_.size() == 1 && kindOf(selection_[0]) == "chain"))
    {
        warn("Cannot save chain", "Chains cannot contain chains. Close the chain to group nodes.");
        return std::nullopt;
    }
    juce::String suggested = kindOf(selection_[0]) == "chain" ? selection_[0] : juce::String();
    for (const auto& c : doc_->chains)
        if (c.id == suggested && c.source.isNotEmpty()) suggested = c.source;
    return suggested;
}

void CanvasComponent::saveAsChainAnswered(
    const juce::String& raw, const std::function<void(std::function<void()>)>& ask_replace)
{
    const auto name = raw.trim();
    auto save = [sp = SafePointer<CanvasComponent>(this), name] {
        if (sp == nullptr) return;
        juce::String err;
        if (!sp->saveSelectionAsChain(name, err)) sp->warn("Cannot save chain", err);
    };
    if (chains::validName(name) && chains::fileFor(name).existsAsFile()) ask_replace(save);
    else save();
}

void CanvasComponent::promptSaveAsChain()
{
    const auto suggested = saveAsChainSuggestion();
    if (!suggested) return;
    auto* aw = new juce::AlertWindow("Save as Chain",
        "Save the selected nodes to the chain library.", juce::MessageBoxIconType::NoIcon, this);
    aw->addTextEditor("name", *suggested, "Name:");
    aw->addButton("Save", 1, juce::KeyPress(juce::KeyPress::returnKey));
    aw->addButton("Cancel", 0, juce::KeyPress(juce::KeyPress::escapeKey));
    aw->enterModalState(true, juce::ModalCallbackFunction::create(
        [sp = SafePointer<CanvasComponent>(this), aw](int r) {
            if (sp == nullptr || r != 1) return;
            const auto name = aw->getTextEditorContents("name").trim();
            sp->saveAsChainAnswered(name,
                [sp, name](std::function<void()> save) {
                    juce::AlertWindow::showOkCancelBox(juce::MessageBoxIconType::QuestionIcon,
                        "Replace chain?", "The library already has a chain named \"" + name
                            + "\". Projects that use it keep their copy.",
                        "Replace", "Cancel", sp.getComponent(),
                        juce::ModalCallbackFunction::create([save](int ok) { if (ok) save(); }));
                });
        }), /*deleteWhenDismissed=*/true);
}

std::vector<CanvasComponent::MenuItem> CanvasComponent::chainMenuItems(const juce::String& cid) const
{
    juce::String source;
    for (const auto& c : doc_->chains) if (c.id == cid) source = c.source;
    const bool in_library = source.isNotEmpty() && chains::fileFor(source).existsAsFile();
    return {
        { kChainOpen, "Open Chain    Return", true },
        { 0, {}, false },
        { kChainSave, "Save to Library...", true },
        { kChainUpdate, "Update from Library"
              + (source.isNotEmpty() ? " (" + source + ")" : juce::String()), in_library },
        { kChainUngroup, "Ungroup", true },
        { 0, {}, false },
        { kChainCut,       "Cut          Cmd+X", true },
        { kChainCopy,      "Copy         Cmd+C", true },
        { kChainDuplicate, "Duplicate    Cmd+D", true },
        { kChainDelete,    "Delete       Delete", true },
    };
}

void CanvasComponent::runChainMenuItem(const juce::String& cid, int chosen)
{
    juce::String err;
    switch (chosen)
    {
        case kChainOpen:      openChain(cid);       return;
        case kChainCut:       cutSelection();       return;
        case kChainCopy:      copySelection();      return;
        case kChainDuplicate: duplicateSelection(); return;
        case kChainDelete:    deleteSelection();    return;
        case kChainSave:      selectOnly(cid); promptSaveAsChain(); return;
        case kChainUpdate:    if (!updateChainFromLibrary(cid, err)) warn("Chain " + cid, err); return;
        case kChainUngroup:   if (!ungroupChain(cid, err)) warn("Chain " + cid, err); return;
        default: return;
    }
}

void CanvasComponent::showChainMenu(const juce::String& cid, juce::Point<int> screen_pos)
{
    juce::PopupMenu m;
    for (const auto& item : chainMenuItems(cid))
        if (item.id == 0) m.addSeparator();
        else m.addItem(item.id, item.text, item.enabled);
    m.showMenuAsync(juce::PopupMenu::Options().withTargetScreenArea({ screen_pos, screen_pos }),
        [sp = SafePointer<CanvasComponent>(this), cid](int chosen) {
            if (sp != nullptr && chosen != 0) sp->runChainMenuItem(cid, chosen);
        });
}


// ----- step sequencer grid ----- //

namespace {
enum LaneItem {
    kLaneEuclid = 1, kLaneRandom, kLaneReroll, kLaneClear, kLaneSteps,
    kLaneNote, kLaneScale, kLaneRename, kLaneAdd, kLaneDelete, kLaneSetNote
};

// MIDI note names with 36 = C2 (middle C 60 = C4), as the note dialogs say.
juce::String noteName(int note)
{
    static const char* names[] = { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };
    return juce::String(names[note % 12]) + juce::String(note / 12 - 1);
}

// "39", "Eb2", "d#2", "C-1" -> 0-127; nullopt for anything else.
std::optional<int> parseNote(const juce::String& text)
{
    const auto t = text.trim();
    if (t.isEmpty()) return std::nullopt;
    int note = 0;
    if (t.containsOnly("0123456789"))
    {
        if (t.length() > 3) return std::nullopt;
        note = t.getIntValue();
    }
    else
    {
        static const int base[] = { 9, 11, 0, 2, 4, 5, 7 };   // A-G
        const auto letter = juce::CharacterFunctions::toUpperCase(t[0]);
        if (letter < 'A' || letter > 'G') return std::nullopt;
        int i = 1, semi = base[letter - 'A'];
        if (t[i] == '#') { ++semi; ++i; }
        else if (t[i] == 'b') { --semi; ++i; }
        const auto octave = t.substring(i);
        const auto digits = octave.startsWithChar('-') ? octave.substring(1) : octave;
        if (digits.isEmpty() || digits.length() > 2 || !digits.containsOnly("0123456789"))
            return std::nullopt;
        note = (octave.getIntValue() + 1) * 12 + semi;
    }
    if (note < 0 || note > 127) return std::nullopt;
    return note;
}
// The grid at scale 1; gridScale multiplies all of it.
constexpr float kGridLabelWidth = 76.0f;
constexpr float kGridCell       = 28.0f;   // square
constexpr float kGridAddRow     = 16.0f;
constexpr float kGridFont       = 11.0f;
constexpr int   kGridWrap       = 16;      // steps per row; a longer lane takes more rows
int laneRows(int steps) { return std::max(1, (steps + kGridWrap - 1) / kGridWrap); }
constexpr float kGridToggle     = 12.0f;
constexpr int   kStepVelocity   = 100;   // a step turned on by hand
constexpr int   kStepNote       = 48;    // C3: a new lane's note
const juce::Colour kMuteOn(0xffe5a04b);
const juce::Colour kSoloOn(0xffe8d44d);
const juce::Colour kCellOn(0xff9ad0a8);
const juce::Colour kCellOff(0xff23262b);
} // namespace


project::StepSequencerNodeSpec* CanvasComponent::stepSpec(const juce::String& id) const
{
    if (doc_ == nullptr) return nullptr;
    for (auto& s : doc_->step_sequencers)
        if (s.id == id) return &s;
    return nullptr;
}

juce::Rectangle<float> CanvasComponent::gridArea(const NodeLayout& n) const
{
    // Below the subtitle, clear of the resize handle, as a scope.
    return n.bounds.withTrimmedTop(kHeaderHeight + 15.0f)
                   .withTrimmedBottom(kResizeHandle - 4.0f).reduced(8.0f, 4.0f);
}

namespace {
// Width and height of a step sequencer's grid at scale 1.
juce::Point<float> gridNatural(const project::StepSequencerNodeSpec* s)
{
    int rows = 0, cols = 1;
    if (s != nullptr)
        for (const auto& l : s->lanes)
        {
            rows += laneRows(l.steps);
            cols = std::max(cols, std::min(l.steps, kGridWrap));
        }
    return { kGridLabelWidth + kGridCell * (float) cols, kGridCell * (float) rows + kGridAddRow };
}
} // namespace

float CanvasComponent::gridScale(const NodeLayout& n) const
{
    const auto nat = gridNatural(stepSpec(n.id));
    const auto a = gridArea(n);
    return std::max(0.05f, std::min(a.getWidth() / nat.x, a.getHeight() / nat.y));
}

float CanvasComponent::gridHeightFor(const NodeLayout& n, float width) const
{
    const auto nat = gridNatural(stepSpec(n.id));
    const auto a = gridArea(n);
    const float chrome_w = n.bounds.getWidth() - a.getWidth();
    const float chrome_h = n.bounds.getHeight() - a.getHeight();
    return chrome_h + nat.y * (width - chrome_w) / nat.x;
}

float CanvasComponent::gridWidthForHeight(const NodeLayout& n, float height) const
{
    const auto nat = gridNatural(stepSpec(n.id));
    const auto a = gridArea(n);
    const float chrome_w = n.bounds.getWidth() - a.getWidth();
    const float chrome_h = n.bounds.getHeight() - a.getHeight();
    return chrome_w + nat.x * (height - chrome_h) / nat.y;
}

float CanvasComponent::gridNaturalWidth(const NodeLayout& n) const
{
    return gridNatural(stepSpec(n.id)).x + n.bounds.getWidth() - gridArea(n).getWidth();
}

juce::Rectangle<float> CanvasComponent::gridRow(const NodeLayout& n, int lane) const
{
    // A lane's block: one row per kGridWrap steps. Past the last lane, the "+" row.
    const auto* s = stepSpec(n.id);
    const int lanes = s != nullptr ? (int) s->lanes.size() : 0;
    const float k = gridScale(n);
    const auto a = gridArea(n);
    const float w = gridNatural(s).x * k, cell = kGridCell * k;
    int top = 0;
    for (int i = 0; i < std::min(lane, lanes); ++i) top += laneRows(s->lanes[(size_t) i].steps);
    if (lane >= lanes) return { a.getX(), a.getY() + cell * (float) top, w, kGridAddRow * k };
    return { a.getX(), a.getY() + cell * (float) top, w,
             cell * (float) laneRows(s->lanes[(size_t) lane].steps) };
}

juce::Rectangle<float> CanvasComponent::gridLabel(const NodeLayout& n, int lane) const
{
    return gridRow(n, lane).removeFromLeft(kGridLabelWidth * gridScale(n));
}

juce::Rectangle<float> CanvasComponent::gridCell(const NodeLayout& n, int lane, int step) const
{
    const auto* s = stepSpec(n.id);
    if (s == nullptr || lane < 0 || lane >= (int) s->lanes.size()) return {};
    const auto row = gridRow(n, lane);
    const float k = gridScale(n), cell = kGridCell * k;
    return { row.getX() + kGridLabelWidth * k + cell * (float) (step % kGridWrap),
             row.getY() + cell * (float) (step / kGridWrap), cell, cell };
}

int CanvasComponent::gridStepAt(const NodeLayout& n, int lane, juce::Point<float> p, bool clamp) const
{
    const auto* s = stepSpec(n.id);
    if (s == nullptr || lane < 0 || lane >= (int) s->lanes.size()) return -1;
    const int steps = s->lanes[(size_t) lane].steps;
    const auto first = gridCell(n, lane, 0);
    int col = (int) std::floor((p.x - first.getX()) / first.getWidth());
    int row = (int) std::floor((p.y - first.getY()) / first.getHeight());
    if (clamp)
    {
        col = juce::jlimit(0, kGridWrap - 1, col);
        row = juce::jlimit(0, laneRows(steps) - 1, row);
        return std::min(row * kGridWrap + col, steps - 1);
    }
    if (col < 0 || col >= kGridWrap || row < 0) return -1;
    const int j = row * kGridWrap + col;
    return j < steps ? j : -1;
}

juce::Rectangle<float> CanvasComponent::gridToggle(const NodeLayout& n, int lane, bool solo) const
{
    // In the lane's first row.
    const auto label = gridLabel(n, lane);
    const float k = gridScale(n);
    const float size = kGridToggle * k;
    const float x = label.getRight() - 2.0f * k - (solo ? 1 : 2) * (size + 2.0f * k);
    return { x, label.getY() + kGridCell * k / 2.0f - size / 2.0f, size, size };
}

bool CanvasComponent::laneSilenced(const project::StepSequencerNodeSpec& s, int lane) const
{
    bool any_solo = false;
    for (const auto& l : s.lanes) any_solo |= l.solo != 0;
    const auto& l = s.lanes[(size_t) lane];
    return l.mute != 0 || (any_solo && l.solo == 0);
}

void CanvasComponent::toggleLaneFlag(const juce::String& id, int lane, bool solo)
{
    auto* s = stepSpec(id);
    if (s == nullptr || lane < 0 || lane >= (int) s->lanes.size()) return;
    recordUndo();
    auto& l = s->lanes[(size_t) lane];
    int& flag = solo ? l.solo : l.mute;
    flag = flag ? 0 : 1;
    repaint();
}

CanvasComponent::GridHit CanvasComponent::hitTestGrid(const NodeLayout& n,
                                                      juce::Point<float> p) const
{
    GridHit h;
    const auto* s = stepSpec(n.id);
    if (s == nullptr || !gridArea(n).contains(p)) return h;
    const int lanes = (int) s->lanes.size();

    for (int k = 0; k <= lanes; ++k)
    {
        if (!gridRow(n, k).contains(p)) continue;
        if (k == lanes) { h.add = true; return h; }
        h.lane = k;
        // The toggles' hit areas span the row's height.
        for (bool solo : { false, true })
            if (gridToggle(n, k, solo).expanded(1.0f, 4.0f).contains(p))
            { (solo ? h.solo : h.mute) = true; return h; }
        if (gridLabel(n, k).contains(p)) { h.label = true; return h; }
        h.step = gridStepAt(n, k, p, false);
        if (h.step < 0) return {};   // past a shorter lane's last step
        return h;
    }
    return h;
}

long long CanvasComponent::gridPassStart(const project::SequencerParams& lane) const
{
    if (!(activity_.live && activity_.playing) || doc_ == nullptr) return 0;
    const double bpm  = activity_.bpm > 0.0 ? activity_.bpm : doc_->effectiveBpm();
    const double step = lane.rate * 60.0 * doc_->sample_rate / bpm;
    if (step < 1.0) return 0;
    const long long cur = (long long) ((double) activity_.position / step);
    return (cur / lane.steps) * lane.steps;
}

void CanvasComponent::paintStepGrid(juce::Graphics& g, const NodeLayout& n) const
{
    const auto* s = stepSpec(n.id);
    if (s == nullptr) return;
    const float sc = gridScale(n);
    g.setColour(kWell);
    g.fillRect(gridArea(n));
    const bool running = activity_.live && activity_.playing;
    const double bpm = activity_.bpm > 0.0 ? activity_.bpm : doc_->effectiveBpm();
    for (int k = 0; k < (int) s->lanes.size(); ++k)
    {
        const auto& lane = s->lanes[(size_t) k];
        // Label, with the rhythm when it is generated.
        const auto label = gridLabel(n, k);
        g.setColour(kSubtitle);
        g.setFont(juce::FontOptions(kGridFont * sc));
        juce::String text = s->names[(size_t) k].isNotEmpty() ? s->names[(size_t) k]
                                                              : "lane " + juce::String(k + 1);
        if (lane.rhythm == MH_SEQ_RHYTHM_EUCLIDEAN) text << " E" << lane.hits;
        if (lane.rhythm == MH_SEQ_RHYTHM_RANDOM)    text << " ~";
        auto text_area = label.withHeight(kGridCell * sc).reduced(3.0f * sc, 0.0f);
        text_area.setRight(gridToggle(n, k, false).getX() - sc);
        g.drawFittedText(text, text_area.toNearestInt(),
                         juce::Justification::centredLeft, 1, 0.8f);
        for (bool solo : { false, true })
        {
            const auto box = gridToggle(n, k, solo);
            const bool on = (solo ? lane.solo : lane.mute) != 0;
            g.setColour(on ? (solo ? kSoloOn : kMuteOn) : kCellOff.brighter(0.3f));
            g.fillRoundedRectangle(box, 2.0f * sc);
            g.setColour(on ? juce::Colours::black : kSubtitle);
            g.setFont(juce::FontOptions(box.getHeight() - 3.0f * sc, juce::Font::bold));
            g.drawText(solo ? "S" : "M", box, juce::Justification::centred, false);
        }
        const float alpha = laneSilenced(*s, k) ? 0.35f : 1.0f;
        // A wrapped lane: each further row says which steps it holds, and
        // a line sets the lane apart from its neighbours.
        const int rows = laneRows(lane.steps);
        g.setColour(kSubtitle.withAlpha(0.6f));
        g.setFont(juce::FontOptions(kGridFont * sc * 0.9f));
        for (int r = 1; r < rows; ++r)
            g.drawText(juce::String(r * kGridWrap + 1) + "-"
                           + juce::String(std::min(lane.steps, (r + 1) * kGridWrap)),
                       label.withTrimmedTop(kGridCell * sc * (float) r).withHeight(kGridCell * sc)
                            .reduced(3.0f * sc, 0.0f),
                       juce::Justification::centredRight, false);
        if (k > 0 && (rows > 1 || laneRows(s->lanes[(size_t) k - 1].steps) > 1))
        {
            g.setColour(kSubtitle.withAlpha(0.35f));
            g.fillRect(label.getX(), label.getY() - 0.5f * sc, gridRow(n, k).getWidth(), sc);
        }

        const long long pass = gridPassStart(lane);
        const double step_len = lane.rate * 60.0 * doc_->sample_rate / bpm;
        const long long cur = running && step_len >= 1.0
                            ? (long long) ((double) activity_.position / step_len) : -1;
        const int beat = std::max(1, (int) std::lround(1.0 / lane.rate));
        for (int j = 0; j < lane.steps; ++j)
        {
            const auto cell = gridCell(n, k, j).reduced(sc);
            const auto st = project::sequencerStep(lane, pass + j);
            g.setColour(j % beat == 0 ? kCellOff.brighter(0.15f) : kCellOff);
            g.fillRect(cell);
            if (st.on)
            {
                // The note in the cell, the velocity as a bar along its bottom.
                g.setColour(kCellOn.withMultipliedAlpha(alpha));
                g.fillRect(cell);
                auto text_area = cell;
                const auto track = text_area.removeFromBottom(cell.getHeight() * 0.2f)
                                            .reduced(2.0f * sc, sc);
                g.setColour(kCellOn.darker(0.6f).withMultipliedAlpha(alpha));
                g.fillRect(track);
                g.setColour(kCellOff.withMultipliedAlpha(alpha));
                g.fillRect(track.withWidth(track.getWidth() * (float) st.velocity / 127.0f));
                const juce::Font font(juce::FontOptions(kGridFont * sc));
                auto name = noteName(st.note);
                if (juce::GlyphArrangement::getStringWidth(font, name) > text_area.getWidth() - 2.0f)
                    name = name.trimCharactersAtEnd("-0123456789");   // C#3 -> C#
                if (juce::GlyphArrangement::getStringWidth(font, name) <= text_area.getWidth() - 2.0f)
                {
                    g.setColour(juce::Colours::black.withMultipliedAlpha(alpha));
                    g.setFont(font);
                    g.drawText(name, text_area, juce::Justification::centred, false);
                }
            }
            if (pass + j == cur)
            {
                g.setColour(kSelection.withAlpha(0.7f));
                g.drawRect(cell, sc);
            }
        }
        if (grid_cursor_.id == n.id)
            for (const auto& [l, j] : grid_sel_)
                if (l == k && j < lane.steps)
                {
                    const auto cell = gridCell(n, k, j);
                    g.setColour(kSelection.withAlpha(0.3f));
                    g.fillRect(cell);
                    g.setColour(kSelection.withAlpha(0.8f));
                    g.drawRect(cell.reduced(sc), sc);
                }
        if (grid_cursor_.active && grid_cursor_.id == n.id && grid_cursor_.lane == k)
        {
            g.setColour(kSelection);
            g.drawRect(gridCell(n, k, grid_cursor_.step), 2.0f * sc);
        }
    }
    // While a bar is dragged, its value above it.
    const auto& d = grid_drag_;
    if (d.id == n.id && (d.mode == GridGesture::Mode::Pitch || d.mode == GridGesture::Mode::Velocity))
    {
        const auto& lane = s->lanes[(size_t) d.lane];
        const auto st = project::sequencerStep(lane, gridPassStart(lane) + d.start_step);
        const auto text = d.mode == GridGesture::Mode::Pitch
                        ? noteName(st.note) + " (" + juce::String(st.note) + ")"
                        : "vel " + juce::String(st.velocity);
        const juce::Font font(juce::FontOptions(12.0f * sc, juce::Font::bold));
        const float w = juce::GlyphArrangement::getStringWidth(font, text) + 10.0f * sc;
        const auto cell = gridCell(n, d.lane, d.start_step);
        auto box = juce::Rectangle<float>(w, 18.0f * sc)
                       .withCentre({ cell.getCentreX(), cell.getY() - 11.0f * sc });
        box = box.constrainedWithin(n.bounds);
        g.setColour(juce::Colours::black.withAlpha(0.85f));
        g.fillRoundedRectangle(box, 3.0f);
        g.setColour(juce::Colours::white);
        g.setFont(font);
        g.drawText(text, box, juce::Justification::centred, false);
    }
    const auto add = gridRow(n, (int) s->lanes.size());
    g.setColour(kSubtitle.withAlpha((int) s->lanes.size() < project::StepSequencerNodeSpec::kMaxLanes
                                        ? 0.8f : 0.3f));
    g.setFont(juce::FontOptions(kGridFont * sc));
    g.drawText("+ lane", add.reduced(3.0f * sc, 0.0f), juce::Justification::centredLeft, false);
}

void CanvasComponent::gridEdit()
{
    if (grid_drag_.recorded) { triggerAsyncUpdate(); return; }
    if (drag_kind_ == DragKind::GridEdit) grid_drag_.recorded = true;
    recordUndo();
}

void CanvasComponent::makeLaneDrawn(project::SequencerParams& lane) const
{
    if (lane.rhythm == MH_SEQ_RHYTHM_STEPS) return;
    // The cells the lane showed: its first pass, without mutation.
    auto base = lane;
    base.mutate = 0.0;
    uint64_t cells = 0;
    for (int j = 0; j < lane.steps; ++j)
        if (project::sequencerStep(base, j).on) cells |= 1ull << j;
    lane.cells  = cells;
    lane.rhythm = MH_SEQ_RHYTHM_STEPS;
}

bool CanvasComponent::convertToStepSequencer(const juce::String& id)
{
    const int i = indexOf(id);
    auto& seqs = doc_->sequencers;
    const auto it = std::find_if(seqs.begin(), seqs.end(),
                                 [&id](const auto& s) { return s.id == id; });
    if (i < 0 || it == seqs.end()) return false;
    recordUndo();
    // Same id, so cables, chain membership and selection carry over. The
    // node keeps its place but takes the step sequencer's default size.
    project::StepSequencerNodeSpec s;
    s.id      = id;
    s.channel = it->params.channel;
    s.names.push_back("lane 1");
    s.lanes.push_back(it->params);
    seqs.erase(it);
    doc_->step_sequencers.push_back(std::move(s));
    auto& pos = doc_->layout[id.toStdString()];
    pos = { nodes_[(size_t) i].bounds.getX(), nodes_[(size_t) i].bounds.getY(), 0.0f, 0.0f };
    FlagOff no_adopt(adopting_);
    rebuildLayout();
    repaint();
    return true;
}

bool CanvasComponent::gridCellOn(const juce::String& id, int lane, int step) const
{
    const auto* s = stepSpec(id);
    if (s == nullptr) return false;
    const auto& p = s->lanes[(size_t) lane];
    return project::sequencerStep(p, gridPassStart(p) + step).on != 0;
}

int CanvasComponent::gridCellVelocity(const juce::String& id, int lane, int step) const
{
    const auto* s = stepSpec(id);
    if (s == nullptr) return 0;
    const auto& p = s->lanes[(size_t) lane];
    return project::sequencerStep(p, gridPassStart(p) + step).velocity;
}

void CanvasComponent::setGridCell(const juce::String& id, int lane, int step, bool on)
{
    auto* s = stepSpec(id);
    if (s == nullptr || gridCellOn(id, lane, step) == on) return;
    gridEdit();
    auto& p = s->lanes[(size_t) lane];
    makeLaneDrawn(p);
    if (on)
    {
        p.cells |= 1ull << step;
        p.cell_velocity[step] = (unsigned char) kStepVelocity;
    }
    else p.cells &= ~(1ull << step);
    repaint();
}

void CanvasComponent::makeLanePitched(project::SequencerParams& lane) const
{
    if (lane.pitch == MH_SEQ_PITCH_STEPS) return;
    auto base = lane;
    base.mutate = 0.0;
    for (int j = 0; j < lane.steps; ++j)
        lane.cell_note[j] = (unsigned char) project::sequencerStep(base, j).note;
    lane.pitch = MH_SEQ_PITCH_STEPS;
}

int CanvasComponent::gridCellNote(const juce::String& id, int lane, int step) const
{
    const auto* s = stepSpec(id);
    if (s == nullptr) return 0;
    const auto& p = s->lanes[(size_t) lane];
    return project::sequencerStep(p, gridPassStart(p) + step).note;
}

void CanvasComponent::setGridNote(const juce::String& id, int lane, int step, int note)
{
    auto* s = stepSpec(id);
    note = juce::jlimit(0, 127, note);
    if (s == nullptr || gridCellNote(id, lane, step) == note) return;
    gridEdit();
    auto& p = s->lanes[(size_t) lane];
    makeLanePitched(p);
    p.cell_note[step] = (unsigned char) note;
    repaint();
}

void CanvasComponent::setGridVelocity(const juce::String& id, int lane, int step, int velocity)
{
    auto* s = stepSpec(id);
    velocity = juce::jlimit(1, 127, velocity);
    if (s == nullptr || s->lanes[(size_t) lane].cell_velocity[step] == velocity) return;
    gridEdit();
    s->lanes[(size_t) lane].cell_velocity[step] = (unsigned char) velocity;
    repaint();
}

void CanvasComponent::addLane(const juce::String& id)
{
    auto* s = stepSpec(id);
    if (s == nullptr || (int) s->lanes.size() >= project::StepSequencerNodeSpec::kMaxLanes)
        return;
    recordUndo();
    // A drawn, empty lane with the last lane's grid, at C3.
    project::SequencerParams p;
    const auto& last = s->lanes.back();
    p.steps   = last.steps;
    p.rate    = last.rate;
    p.channel = s->channel;
    p.rhythm  = MH_SEQ_RHYTHM_STEPS;
    p.pitch   = MH_SEQ_PITCH_FIXED;
    p.note    = kStepNote;
    s->lanes.push_back(p);
    s->names.push_back("lane " + juce::String((int) s->lanes.size()));
    FlagOff no_adopt(adopting_);
    rebuildLayout();
    repaint();
}

bool CanvasComponent::gridMouseDown(int node_index, juce::Point<float> p, bool popup,
                                    juce::Point<int> screen_pos, bool shift, bool cmd)
{
    const auto& n = nodes_[(size_t) node_index];
    if (n.kind != "step_sequencer") return false;
    const auto hit = hitTestGrid(n, p);
    if (hit.lane < 0 && !hit.add) return false;
    const auto id = n.id;
    const bool on_step = hit.step >= 0 && !hit.label && !hit.mute && !hit.solo;
    // Off a step, Shift and Cmd keep their canvas meaning (extend the
    // node selection); so does Shift on an off step.
    if ((shift || cmd) && !on_step) return false;
    if (shift && !cmd && !gridCellOn(id, hit.lane, hit.step)) return false;
    if (grid_cursor_.id != id) grid_sel_.clear();
    selectOnly(id);
    const GridStep here { hit.lane, hit.step };
    if (popup)
    {
        if (hit.lane < 0) return false;
        if (!grid_sel_.count(here)) grid_sel_.clear();
        showLaneMenu(id, hit.lane, screen_pos, hit.label ? -1 : hit.step);
        return true;
    }
    if (hit.add) { addLane(id); return true; }
    if (hit.mute || hit.solo) { toggleLaneFlag(id, hit.lane, hit.solo); return true; }
    if (hit.label) return false;   // the label moves the node, as the header does
    // A click on a cell also takes the keyboard, so a note can be typed.
    grid_cursor_ = { id, hit.lane, hit.step, true };
    grid_drag_ = {};
    grid_drag_.id = id;
    grid_drag_.lane = hit.lane;
    grid_drag_.start_step = grid_drag_.last_step = hit.step;
    grid_drag_.start = p;
    drag_kind_ = DragKind::GridEdit;
    if (cmd)
    {
        // Toggle this step; a drag then adds the range from it.
        if (grid_sel_.erase(here) == 0) grid_sel_.insert(here);
        grid_sel_base_ = grid_sel_;
        grid_sel_base_.erase(here);
        grid_anchor_ = here;
        grid_drag_.mode = GridGesture::Mode::Select;
    }
    else if (shift)
    {
        // Moves every selected on step if this one is selected, else this one.
        if (!grid_sel_.count(here)) grid_sel_.clear();
        grid_drag_.mode = GridGesture::Mode::Adjust;
        for (const auto& [l, j] : gridTargets())
            if (gridCellOn(id, l, j))
                grid_drag_.starts.push_back({ l, j, gridCellNote(id, l, j), gridCellVelocity(id, l, j) });
    }
    else
    {
        grid_sel_.clear();
        if (gridCellOn(id, hit.lane, hit.step))
            grid_drag_.mode = GridGesture::Mode::Pending;   // a click turns it off, a drag erases
        else
        {
            grid_drag_.mode     = GridGesture::Mode::Paint;
            grid_drag_.paint_on = true;
            setGridCell(id, hit.lane, hit.step, true);
        }
    }
    syncProxies();
    repaint();
    return true;
}

std::set<CanvasComponent::GridStep> CanvasComponent::gridRange(const juce::String& id,
                                                                GridStep a, GridStep b) const
{
    std::set<GridStep> out;
    const auto* s = stepSpec(id);
    if (s == nullptr) return out;
    for (int l = std::min(a.first, b.first); l <= std::max(a.first, b.first); ++l)
        if (l >= 0 && l < (int) s->lanes.size())
            for (int j = std::min(a.second, b.second);
                 j <= std::max(a.second, b.second) && j < s->lanes[(size_t) l].steps; ++j)
                out.insert({ l, j });
    return out;
}

std::vector<CanvasComponent::GridStep> CanvasComponent::gridTargets() const
{
    const auto* s = stepSpec(grid_cursor_.id);
    if (s == nullptr) return {};
    auto valid = [s](GridStep t) {
        return t.first >= 0 && t.first < (int) s->lanes.size()
            && t.second >= 0 && t.second < s->lanes[(size_t) t.first].steps;
    };
    std::vector<GridStep> out;
    for (const auto& t : grid_sel_) if (valid(t)) out.push_back(t);
    if (out.empty() && valid({ grid_cursor_.lane, grid_cursor_.step }))
        out.push_back({ grid_cursor_.lane, grid_cursor_.step });
    return out;
}

void CanvasComponent::gridMouseDrag(juce::Point<float> p)
{
    auto& d = grid_drag_;
    const int i = indexOf(d.id);
    if (i < 0) return;
    const auto& n = nodes_[(size_t) i];
    const auto delta = p - d.start;
    const bool moved = std::max(std::abs(delta.x), std::abs(delta.y)) >= 3.0f;
    if (d.mode == GridGesture::Mode::Pending)
    {
        if (!moved) return;
        d.mode = GridGesture::Mode::Paint;
        d.paint_on = false;
        setGridCell(d.id, d.lane, d.start_step, false);
    }
    if (d.mode == GridGesture::Mode::Adjust)
    {
        // The first movement picks the value: up/down the note, left/right the velocity.
        if (!moved) return;
        d.mode = std::abs(delta.y) > std::abs(delta.x) ? GridGesture::Mode::Pitch
                                                       : GridGesture::Mode::Velocity;
    }
    if (d.mode == GridGesture::Mode::Pitch)
    {
        // A semitone per 4 pixels, up is higher; every moved step by the same.
        const int dn = -(int) std::lround(delta.y / 4.0f);
        for (const auto& st : d.starts) setGridNote(d.id, st.lane, st.step, st.note + dn);
        return;
    }
    if (d.mode == GridGesture::Mode::Velocity)
    {
        // One velocity step per pixel, right is louder.
        const int dv = (int) std::lround(delta.x);
        for (const auto& st : d.starts) setGridVelocity(d.id, st.lane, st.step, st.velocity + dv);
        return;
    }
    if (d.mode == GridGesture::Mode::Select)
    {
        if (!moved) return;
        const auto h = hitTestGrid(n, p);
        if (h.lane < 0 || h.step < 0) return;
        grid_sel_ = grid_sel_base_;
        for (const auto& t : gridRange(d.id, grid_anchor_, { h.lane, h.step })) grid_sel_.insert(t);
        grid_cursor_.lane = h.lane;
        grid_cursor_.step = h.step;
        repaint();
        return;
    }
    // Paint along the lane, every step between the last one and here.
    const int to = gridStepAt(n, d.lane, p, true);
    for (int j = std::min(d.last_step, to); j <= std::max(d.last_step, to); ++j)
        setGridCell(d.id, d.lane, j, d.paint_on);
    d.last_step = to;
    grid_cursor_.step = to;
}

void CanvasComponent::gridMouseUp()
{
    auto& d = grid_drag_;
    if (d.mode == GridGesture::Mode::Pending)   // a click on an on cell
        setGridCell(d.id, d.lane, d.start_step, false);
    grid_drag_ = {};
    repaint();
}

std::vector<CanvasComponent::MenuItem> CanvasComponent::laneMenuItems(const juce::String& id,
                                                                     int lane, int step) const
{
    const auto* s = stepSpec(id);
    const bool many = s != nullptr && s->lanes.size() > 1;
    const bool room = s != nullptr && (int) s->lanes.size() < project::StepSequencerNodeSpec::kMaxLanes;
    juce::ignoreUnused(lane);
    std::vector<MenuItem> items;
    if (step >= 0)
        items = { { kLaneSetNote, grid_sel_.size() > 1 && grid_sel_.count({ lane, step })
                                      ? "Edit " + juce::String((int) grid_sel_.size()) + " Steps..."
                                      : "Edit Step " + juce::String(step + 1) + "...", true },
                  { 0, {}, false } };
    std::vector<MenuItem> rest {
        { kLaneEuclid, "Euclidean...", true },
        { kLaneRandom, "Random...", true },
        { kLaneReroll, "Re-roll Seed", true },
        { kLaneClear,  "Clear", true },
        { 0, {}, false },
        { kLaneSteps,  "Steps and Rate...", true },
        { kLaneNote,   "Fixed Note...", true },
        { kLaneScale,  "Scale Pitch...", true },
        { kLaneRename, "Rename...", true },
        { 0, {}, false },
        { kLaneAdd,    "Add Lane", room },
        { kLaneDelete, "Delete Lane", many },
    };
    items.insert(items.end(), rest.begin(), rest.end());
    return items;
}

void CanvasComponent::showLaneMenu(const juce::String& id, int lane, juce::Point<int> screen_pos,
                                   int step)
{
    juce::PopupMenu m;
    for (const auto& item : laneMenuItems(id, lane, step))
        if (item.id == 0) m.addSeparator();
        else m.addItem(item.id, item.text, item.enabled);
    m.showMenuAsync(juce::PopupMenu::Options().withTargetScreenArea({ screen_pos, screen_pos }),
        [sp = SafePointer<CanvasComponent>(this), id, lane, step](int chosen) {
            if (sp != nullptr && chosen != 0) sp->runLaneMenuItem(id, lane, chosen, {}, step);
        });
}

bool CanvasComponent::runLaneMenuItem(const juce::String& id, int lane, int chosen,
                                      const juce::var& fields, int step)
{
    const auto* s = stepSpec(id);
    if (s == nullptr || lane < 0 || lane >= (int) s->lanes.size()) return false;
    const auto& p = s->lanes[(size_t) lane];
    if (fields.isObject()) return applyLaneItem(id, lane, chosen, fields, step);

    // Items without settings apply now; the rest ask in a small dialog.
    juce::String title;
    auto* aw = new juce::AlertWindow({}, {}, juce::MessageBoxIconType::NoIcon, this);
    switch (chosen)
    {
        case kLaneEuclid:
            title = "Euclidean rhythm";
            aw->addTextEditor("hits", juce::String(p.hits), "hits (0-" + juce::String(p.steps) + ")");
            aw->addTextEditor("rotate", juce::String(p.rotate), "rotate (steps)");
            break;
        case kLaneRandom:
            title = "Random rhythm";
            aw->addTextEditor("density", juce::String(p.density, 2), "density: chance a step plays (0-1)");
            break;
        case kLaneSteps:
        {
            title = "Steps and rate";
            aw->addTextEditor("steps", juce::String(p.steps), "steps (1-64)");
            juce::StringArray rates;
            int idx = 3;
            for (size_t r = 0; r < project::sequencerRates().size(); ++r)
            {
                rates.add(project::sequencerRates()[r].first);
                if (std::abs(project::sequencerRates()[r].second - p.rate) < 1e-9) idx = (int) r;
            }
            aw->addComboBox("rate", rates, "step length");
            aw->getComboBoxComponent("rate")->setSelectedItemIndex(idx);
            break;
        }
        case kLaneNote:
            title = "Fixed note";
            aw->addTextEditor("note", juce::String(p.note), "MIDI note (36 = C2 kick)");
            break;
        case kLaneScale:
            title = "Scale pitch";
            aw->addComboBox("scale", project::scaleNames(), "scale");
            aw->getComboBoxComponent("scale")->setSelectedItemIndex(p.scale);
            aw->addTextEditor("root", juce::String(p.root), "root note (MIDI)");
            aw->addTextEditor("octaves", juce::String(p.octaves), "octaves (1-4)");
            break;
        case kLaneRename:
            title = "Rename lane";
            aw->addTextEditor("name", s->names[(size_t) lane], "name");
            break;
        case kLaneSetNote:
            delete aw;
            if (step < 0 || step >= p.steps) return false;
            openStepEditor(id, lane, step);
            return true;
        default:
            delete aw;
            return applyLaneItem(id, lane, chosen, juce::var(new juce::DynamicObject()), step);
    }
    aw->setName(title);
    aw->addButton("OK", 1, juce::KeyPress(juce::KeyPress::returnKey));
    aw->addButton("Cancel", 0, juce::KeyPress(juce::KeyPress::escapeKey));
    aw->enterModalState(true, juce::ModalCallbackFunction::create(
        [sp = SafePointer<CanvasComponent>(this), aw, id, lane, chosen, step](int r) {
            if (sp == nullptr || r != 1) return;
            auto* o = new juce::DynamicObject();
            for (const char* key : { "hits", "rotate", "density", "steps", "note",
                                     "root", "octaves", "name" })
                if (auto* te = aw->getTextEditor(key)) o->setProperty(key, te->getText());
            if (auto* cb = aw->getComboBoxComponent("rate"))
                o->setProperty("rate", project::sequencerRates()[(size_t) juce::jmax(0,
                                   cb->getSelectedItemIndex())].second);
            if (auto* cb = aw->getComboBoxComponent("scale"))
                o->setProperty("scale", project::scaleNames()[juce::jmax(0, cb->getSelectedItemIndex())]);
            sp->applyLaneItem(id, lane, chosen, juce::var(o), step);
        }), /*deleteWhenDismissed=*/true);
    return true;
}

bool CanvasComponent::applyLaneItem(const juce::String& id, int lane, int chosen,
                                    const juce::var& f, int step)
{
    auto* s = stepSpec(id);
    if (s == nullptr || lane < 0 || lane >= (int) s->lanes.size()) return false;
    if (chosen == kLaneSetNote)
    {
        // Sets the step's note and velocity, either optional, and turns it
        // on, as one undo step.
        if (step < 0 || step >= s->lanes[(size_t) lane].steps) return false;
        std::optional<int> note, velocity;
        if (f.hasProperty("note") && (note = parseNote(f["note"].toString())) == std::nullopt)
            return false;
        if (f.hasProperty("velocity"))
        {
            const auto v = f["velocity"].toString().trim();
            if (v.isEmpty() || v.length() > 3 || !v.containsOnly("0123456789")
                || v.getIntValue() < 1 || v.getIntValue() > 127)
                return false;
            velocity = v.getIntValue();
        }
        UndoGroup group(*this);
        setGridCell(id, lane, step, true);
        if (note) setGridNote(id, lane, step, *note);
        if (velocity) setGridVelocity(id, lane, step, *velocity);
        if (grid_cursor_.id == id) syncProxies();
        return true;
    }
    auto num = [&](const char* key, double dflt) {
        const auto v = f[key];
        return v.isVoid() ? dflt : (v.isString() ? v.toString().getDoubleValue() : (double) v);
    };
    if (chosen == kLaneAdd) { addLane(id); return true; }
    if (chosen == kLaneDelete && s->lanes.size() <= 1) return false;
    recordUndo();
    auto& p = s->lanes[(size_t) lane];
    switch (chosen)
    {
        case kLaneEuclid:
            p.rhythm = MH_SEQ_RHYTHM_EUCLIDEAN;
            p.hits   = (int) num("hits", p.hits);
            p.rotate = (int) num("rotate", p.rotate);
            break;
        case kLaneRandom:
            p.rhythm  = MH_SEQ_RHYTHM_RANDOM;
            p.density = num("density", p.density);
            break;
        case kLaneReroll:
            p.seed = (uint32_t) juce::Random::getSystemRandom().nextInt();
            if (f.hasProperty("seed")) p.seed = (uint32_t) (juce::int64) f["seed"];
            break;
        case kLaneClear:
            p.rhythm = MH_SEQ_RHYTHM_STEPS;
            p.cells  = 0;
            std::fill(std::begin(p.cell_velocity), std::end(p.cell_velocity), 0);
            break;
        case kLaneSteps:
            p.steps = (int) num("steps", p.steps);
            p.rate  = num("rate", p.rate);
            break;
        case kLaneNote:
            p.pitch = MH_SEQ_PITCH_FIXED;
            p.note  = (int) num("note", p.note);
            break;
        case kLaneScale:
        {
            p.pitch = MH_SEQ_PITCH_SCALE;
            const int sc = project::scaleNames().indexOf(f["scale"].toString());
            if (sc >= 0) p.scale = sc;
            p.root    = (int) num("root", p.root);
            p.octaves = (int) num("octaves", p.octaves);
            break;
        }
        case kLaneRename:
            s->names[(size_t) lane] = f["name"].toString().trim();
            break;
        case kLaneDelete:
            s->lanes.erase(s->lanes.begin() + lane);
            s->names.erase(s->names.begin() + lane);
            if (grid_cursor_.id == id)
                grid_cursor_.lane = std::min(grid_cursor_.lane, (int) s->lanes.size() - 1);
            break;
        default:
            return false;
    }
    for (auto& l : s->lanes) { l.channel = s->channel; project::clampSequencerParams(l); }
    if (grid_cursor_.id == id && grid_cursor_.lane < (int) s->lanes.size())
        grid_cursor_.step = std::min(grid_cursor_.step, s->lanes[(size_t) grid_cursor_.lane].steps - 1);
    FlagOff no_adopt(adopting_);
    rebuildLayout();
    repaint();
    return true;
}

void CanvasComponent::openStepEditor(const juce::String& id, int lane, int step)
{
    const int i = indexOf(id);
    if (i < 0) return;
    // The selection, if this step is in it; else this step alone.
    if (grid_cursor_.id != id || !grid_sel_.count({ lane, step })) grid_sel_.clear();
    grid_cursor_ = { id, lane, step, true };
    const auto targets = gridTargets();
    auto close = [sp = SafePointer<CanvasComponent>(this)] {
        // Not from inside the editor's own callback.
        juce::MessageManager::callAsync([sp] {
            if (sp == nullptr) return;
            sp->step_editor_.reset();
            sp->grabKeyboardFocus();
            sp->repaint();
        });
    };
    // An empty field leaves each step's value; the first step's result
    // stands for all, since the checks do not depend on the step.
    auto apply = [this, id, targets](const juce::String& note, const juce::String& vel) {
        if (note.trim().isNotEmpty() && !parseNote(note)) return juce::String("note");
        auto* o = new juce::DynamicObject();
        if (note.trim().isNotEmpty()) o->setProperty("note", note);
        if (vel.trim().isNotEmpty()) o->setProperty("velocity", vel);
        const juce::var fields(o);
        UndoGroup group(*this);
        for (const auto& [l, j] : targets)
            if (!applyLaneItem(id, l, kLaneSetNote, fields, j)) return juce::String("velocity");
        return juce::String();
    };
    // A field shows the value its steps share; else it is empty ("mixed").
    juce::StringArray notes, vels;
    for (const auto& [l, j] : targets)
    {
        notes.addIfNotAlreadyThere(noteName(gridCellNote(id, l, j)));
        vels.addIfNotAlreadyThere(juce::String(gridCellOn(id, l, j) ? gridCellVelocity(id, l, j) : 100));
    }
    step_editor_ = std::make_unique<StepEditor>(notes.size() == 1 ? notes[0] : juce::String(),
                                                 vels.size() == 1 ? vels[0] : juce::String(),
                                                 apply, close);
    addAndMakeVisible(*step_editor_);
    step_editor_at_ = { id, lane, step };
    placeStepEditor();
    step_editor_->focus();
    repaint();
}

void CanvasComponent::placeStepEditor()
{
    if (step_editor_ == nullptr) return;
    const int i = indexOf(step_editor_at_.id);
    if (i < 0) { step_editor_->setVisible(false); return; }
    const auto cell = gridCell(nodes_[(size_t) i], step_editor_at_.lane, step_editor_at_.step);
    const auto at = cell.getBottomLeft().transformedBy(viewTransform()).toInt();
    auto r = juce::Rectangle<int>(at.x, at.y + 2, 186, 30);
    if (!getLocalBounds().isEmpty()) r = r.constrainedWithin(getLocalBounds());
    step_editor_->setBounds(r);
    step_editor_->setVisible(true);
}

bool CanvasComponent::gridKeyPressed(const juce::KeyPress& key)
{
    if (selection_.size() != 1 || kindOf(selection_[0]) != "step_sequencer") return false;
    const auto id = selection_[0];
    auto* s = stepSpec(id);
    if (s == nullptr) return false;
    auto& c = grid_cursor_;
    if (!c.active || c.id != id)
    {
        if (key != juce::KeyPress::returnKey) return false;
        c = { id, 0, 0, true };
    }
    else if (key == juce::KeyPress::escapeKey)
    {
        // First drops the step selection, then leaves the grid.
        if (!grid_sel_.empty()) grid_sel_.clear();
        else c.active = false;
    }
    else if (key.getModifiers().isCommandDown()) return false;   // undo, save, ...
    else
    {
        const int lanes = (int) s->lanes.size();
        c.lane = juce::jlimit(0, lanes - 1, c.lane);
        const int steps = s->lanes[(size_t) c.lane].steps;
        const bool alt = key.getModifiers().isAltDown();
        const bool shift = key.getModifiers().isShiftDown();
        auto letter = [&](char ch) {
            return juce::CharacterFunctions::toUpperCase((juce::juce_wchar) key.getKeyCode()) == ch;
        };
        auto pitchClassKey = [&]() {
            static const int base[] = { 9, 11, 0, 2, 4, 5, 7 };   // A-G
            for (char ch = 'A'; ch <= 'G'; ++ch)
                if (letter(ch) && !shift && !alt) return base[ch - 'A'];
            return -1;
        };
        auto digit = [&]() {
            const int k = key.getKeyCode();
            return k >= '0' && k <= '9' && !shift && !alt ? k - '0' : -1;
        };
        const bool arrow = key.isKeyCode(juce::KeyPress::leftKey) || key.isKeyCode(juce::KeyPress::rightKey)
                        || key.isKeyCode(juce::KeyPress::upKey) || key.isKeyCode(juce::KeyPress::downKey);
        // Each edit below applies to every selected step, as one undo step.
        auto each = [&](auto&& fn) {
            UndoGroup group(*this);
            for (const auto& [l, j] : gridTargets()) fn(l, j);
        };
        if (alt && arrow)
        {
            // Up/Down a semitone, Left/Right velocity by 8.
            const int dn = key.isKeyCode(juce::KeyPress::upKey) ? 1
                         : key.isKeyCode(juce::KeyPress::downKey) ? -1 : 0;
            const int dv = key.isKeyCode(juce::KeyPress::rightKey) ? 8
                         : key.isKeyCode(juce::KeyPress::leftKey) ? -8 : 0;
            each([&](int l, int j) {
                if (dn != 0) setGridNote(id, l, j, gridCellNote(id, l, j) + dn);
                if (dv != 0) setGridVelocity(id, l, j, gridCellVelocity(id, l, j) + dv);
            });
        }
        else if (const int pc = pitchClassKey(); pc >= 0 || digit() >= 0)
        {
            // A-G set the pitch in each note's octave, 0-9 the octave; off
            // steps turn on.
            each([&](int l, int j) {
                const int cur = gridCellNote(id, l, j);
                setGridCell(id, l, j, true);
                setGridNote(id, l, j, pc >= 0 ? cur / 12 * 12 + pc : (digit() + 1) * 12 + cur % 12);
            });
        }
        else if (arrow)
        {
            // Shift extends the selection from where it started; a plain
            // arrow drops it.
            if (shift && grid_sel_.empty()) grid_anchor_ = { c.lane, c.step };
            if (key.isKeyCode(juce::KeyPress::leftKey))  c.step = (c.step + steps - 1) % steps;
            else if (key.isKeyCode(juce::KeyPress::rightKey)) c.step = (c.step + 1) % steps;
            else if (key.isKeyCode(juce::KeyPress::upKey))
            {
                // Through a wrapped lane's rows, then to the lane above, same column.
                if (c.step >= kGridWrap) c.step -= kGridWrap;
                else if (c.lane > 0)
                {
                    const int above = s->lanes[(size_t) --c.lane].steps;
                    c.step = std::min(above - 1, (laneRows(above) - 1) * kGridWrap + c.step);
                }
            }
            else
            {
                if (c.step + kGridWrap < steps) c.step += kGridWrap;
                else if (c.step / kGridWrap + 1 < laneRows(steps)) c.step = steps - 1;   // short last row
                else if (c.lane < lanes - 1) c.step %= kGridWrap, ++c.lane;
            }
            c.step = std::min(c.step, s->lanes[(size_t) c.lane].steps - 1);
            if (shift) grid_sel_ = gridRange(id, grid_anchor_, { c.lane, c.step });
            else grid_sel_.clear();
        }
        else if (key == juce::KeyPress::spaceKey)
        {
            // Off steps among them turn on; if all are on, all turn off.
            const auto t = gridTargets();
            const bool any_off = std::any_of(t.begin(), t.end(), [&](const GridStep& x) {
                return !gridCellOn(id, x.first, x.second); });
            each([&](int l, int j) { setGridCell(id, l, j, any_off); });
        }
        else if (letter('N') || key == juce::KeyPress::returnKey) openStepEditor(id, c.lane, c.step);
        else if (letter('M')) toggleLaneFlag(id, c.lane, false);
        else if (letter('S')) toggleLaneFlag(id, c.lane, true);
        else if (letter('L'))
        {
            if (auto it = proxies_.find(id); it != proxies_.end())
                showLaneMenu(id, c.lane, it->second->getScreenBounds().getCentre(), c.step);
        }
        else if (key == juce::KeyPress::deleteKey || key == juce::KeyPress::backspaceKey)
            each([&](int l, int j) { setGridCell(id, l, j, false); });
        else return false;
        if (c.lane < (int) s->lanes.size())
            c.step = std::min(c.step, s->lanes[(size_t) c.lane].steps - 1);
    }
    syncProxies();
    if (auto it = proxies_.find(id); it != proxies_.end())
        if (auto* h = it->second->getAccessibilityHandler())
            h->notifyAccessibilityEvent(juce::AccessibilityEvent::valueChanged);
    repaint();
    return true;
}

bool CanvasComponent::gridNoteIn(int note, int velocity)
{
    auto& c = grid_cursor_;
    auto* s = stepSpec(c.id);
    if (s == nullptr || !c.active || selection_.size() != 1 || selection_[0] != c.id) return false;
    if (step_editor_ != nullptr)
    {
        step_editor_->setNote(noteName(juce::jlimit(0, 127, note)));
        return true;
    }
    {
        UndoGroup group(*this);
        for (const auto& [l, j] : gridTargets())
        {
            setGridCell(c.id, l, j, true);
            setGridNote(c.id, l, j, note);
            setGridVelocity(c.id, l, j, velocity);
        }
    }
    // Step entry: without a selection, the next note goes to the next step.
    if (grid_sel_.empty() && c.lane < (int) s->lanes.size())
        c.step = (c.step + 1) % s->lanes[(size_t) c.lane].steps;
    syncProxies();
    repaint();
    return true;
}

juce::String CanvasComponent::gridCursorText() const
{
    const auto* s = stepSpec(grid_cursor_.id);
    if (!grid_cursor_.active || s == nullptr || grid_cursor_.lane >= (int) s->lanes.size())
        return {};
    const int k = grid_cursor_.lane, j = grid_cursor_.step;
    const auto name = s->names[(size_t) k].isNotEmpty() ? s->names[(size_t) k]
                                                        : "lane " + juce::String(k + 1);
    const auto& p = s->lanes[(size_t) k];
    const auto st = project::sequencerStep(p, gridPassStart(p) + j);
    juce::String text = name + ", step " + juce::String(j + 1) + ", "
         + (st.on ? "on, velocity " + juce::String(st.velocity) : juce::String("off"));
    if (st.on) text << ", note " << noteName(st.note);
    if (grid_sel_.size() > 1) text << ", " << (int) grid_sel_.size() << " steps selected";
    if (p.mute) text << ", lane muted";
    else if (p.solo) text << ", lane soloed";
    else if (laneSilenced(*s, k)) text << ", lane silenced by solo";
    return text;
}

} // namespace minihost_desktop
