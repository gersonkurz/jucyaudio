#pragma once

#include <juce_gui_basics/juce_gui_basics.h>

namespace jucyaudio
{
    namespace ui
    {
        // The options of a confirmation box, with the keys a user expects: Escape picks the cancel button, and in a
        // two-button box Return picks the other one. JUCE 9.0.7's AlertWindow::showOkCancelBox and
        // showYesNoCancelBox set neither, so Escape and Return did nothing in them (#235); its makeOptions...
        // factories still do, but are deprecated. The result codes are the ones those helpers return:
        // OK 1, Cancel 0; Yes 1, No 2, Cancel 0.

        inline juce::MessageBoxOptions okCancelOptions(juce::MessageBoxIconType icon,
            const juce::String &title,
            const juce::String &message,
            const juce::String &okText = "OK",
            const juce::String &cancelText = "Cancel")
        {
            return juce::MessageBoxOptions{}
                .withIconType(icon)
                .withTitle(title)
                .withMessage(message)
                .withButton(juce::MessageBoxButtonOptions{okText, 1}.withPreferredAction())
                .withButton(juce::MessageBoxButtonOptions{cancelText, 0}.withRole(juce::MessageBoxButtonRole::cancel));
        }

        // Like okCancelOptions, but Return does nothing, so a destructive action cannot be confirmed by a stray key.
        // Escape still cancels.
        inline juce::MessageBoxOptions destructiveOptions(juce::MessageBoxIconType icon,
            const juce::String &title,
            const juce::String &message,
            const juce::String &actionText,
            const juce::String &cancelText = "Cancel")
        {
            return juce::MessageBoxOptions{}
                .withIconType(icon)
                .withTitle(title)
                .withMessage(message)
                .withButton(actionText, 1)
                .withButton(juce::MessageBoxButtonOptions{cancelText, 0}.withRole(juce::MessageBoxButtonRole::cancel));
        }

        inline juce::MessageBoxOptions yesNoCancelOptions(juce::MessageBoxIconType icon,
            const juce::String &title,
            const juce::String &message,
            const juce::String &yesText,
            const juce::String &noText,
            const juce::String &cancelText = "Cancel")
        {
            return juce::MessageBoxOptions{}
                .withIconType(icon)
                .withTitle(title)
                .withMessage(message)
                .withButton(yesText, 1)
                .withButton(noText, 2)
                .withButton(juce::MessageBoxButtonOptions{cancelText, 0}.withRole(juce::MessageBoxButtonRole::cancel));
        }
    } // namespace ui
} // namespace jucyaudio
