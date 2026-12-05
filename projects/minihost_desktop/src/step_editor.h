// Inline editor for one step of a step_sequencer: note and velocity.
#pragma once

#include <juce_gui_basics/juce_gui_basics.h>

#include <functional>

namespace minihost_desktop {

// Inline editor for one or more steps: note and velocity. `apply` returns
// "" or the name of the field that is invalid.
class StepEditor : public juce::Component
{
public:
    using Apply = std::function<juce::String(const juce::String& note, const juce::String& velocity)>;

    // An empty field shows "mixed": its steps differ, and it is left as is.
    StepEditor(const juce::String& note, const juce::String& velocity, Apply apply,
               std::function<void()> close)
        : apply_(std::move(apply)), close_(std::move(close))
    {
        for (auto* e : { &note_, &velocity_ })
        {
            addAndMakeVisible(*e);
            e->setJustification(juce::Justification::centredLeft);
            e->setSelectAllWhenFocused(true);
            e->onReturnKey = [this] { submit(); };
            e->onEscapeKey = [this] { close_(); };
            e->setTextToShowWhenEmpty("mixed", juce::Colours::grey);
        }
        note_.setText(note, false);
        note_.setTitle("Note");
        note_.setTooltip("Note: a name such as Eb2, or 0-127 (C2 = 36)");
        velocity_.setText(velocity, false);
        velocity_.setTitle("Velocity");
        velocity_.setTooltip("Velocity: 1-127");
        velocity_.setInputRestrictions(3, "0123456789");
        setWantsKeyboardFocus(false);
    }

    void focus() { note_.grabKeyboardFocus(); }

    // Returns "" when applied, else the invalid field's name.
    juce::String submit()
    {
        const auto bad = apply_(note_.getText(), velocity_.getText());
        for (auto* e : { &note_, &velocity_ })
            e->setColour(juce::TextEditor::outlineColourId,
                         bad == (e == &note_ ? "note" : "velocity") ? juce::Colours::red
                                                                    : juce::Colours::grey);
        if (bad.isEmpty()) close_();
        else (bad == "note" ? note_ : velocity_).grabKeyboardFocus();
        repaint();
        return bad;
    }
    juce::String note() const     { return note_.getText(); }
    void setNote(const juce::String& note) { note_.setText(note, false); }
    juce::String velocity() const { return velocity_.getText(); }
    void setFields(const juce::String& note, const juce::String& velocity)
    {
        note_.setText(note, false);
        velocity_.setText(velocity, false);
    }

    void paint(juce::Graphics& g) override
    {
        g.setColour(juce::Colour(0xf0101215));
        g.fillRoundedRectangle(getLocalBounds().toFloat(), 4.0f);
        g.setColour(juce::Colours::grey);
        g.setFont(juce::FontOptions(11.0f));
        g.drawText("note", label_note_, juce::Justification::centredLeft, false);
        g.drawText("vel", label_vel_, juce::Justification::centredLeft, false);
    }

    void resized() override
    {
        auto r = getLocalBounds().reduced(4);
        label_note_ = r.removeFromLeft(30);
        note_.setBounds(r.removeFromLeft(56));
        r.removeFromLeft(6);
        label_vel_ = r.removeFromLeft(24);
        velocity_.setBounds(r.removeFromLeft(54));
    }

private:
    juce::TextEditor note_, velocity_;
    juce::Rectangle<int> label_note_, label_vel_;
    Apply apply_;
    std::function<void()> close_;
};

} // namespace minihost_desktop
