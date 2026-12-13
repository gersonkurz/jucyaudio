#include <UI/ThemeBrowserDialog.h>
#include <UI/CustomColourIds.h>
#include <format>
#include <spdlog/spdlog.h>

namespace jucyaudio
{
    namespace ui
    {
        namespace
        {
            constexpr int kDefaultWidth = 740;
            constexpr int kDefaultHeight = 520;
            constexpr int kMargin = 16;
            constexpr int kPreviewCardHeight = 62;
            constexpr int kRowHeight = 28;
            constexpr int kButtonHeight = 32;
        } // namespace

        // ---- SwatchListModel --------------------------------------------------

        ThemeBrowserDialog::SwatchListModel::SwatchListModel(ThemeBrowserDialog &owner,
            const std::vector<JucyTheme> &themes,
            std::vector<size_t> indices,
            std::function<void(int)> onSelect,
            std::function<void(int)> onDoubleClick)
            : m_owner{owner},
              m_themes{themes},
              m_indices{std::move(indices)},
              m_onSelect{std::move(onSelect)},
              m_onDoubleClick{std::move(onDoubleClick)}
        {
        }

        int ThemeBrowserDialog::SwatchListModel::getNumRows()
        {
            return static_cast<int>(m_indices.size());
        }

        size_t ThemeBrowserDialog::SwatchListModel::themeIndexForRow(int row) const
        {
            return m_indices.at(static_cast<size_t>(row));
        }

        int ThemeBrowserDialog::SwatchListModel::rowForThemeIndex(size_t themeIndex) const
        {
            for (size_t i = 0; i < m_indices.size(); ++i)
            {
                if (m_indices[i] == themeIndex)
                {
                    return static_cast<int>(i);
                }
            }
            return -1;
        }

        void ThemeBrowserDialog::SwatchListModel::paintListBoxItem(int rowNumber, juce::Graphics &g, int width, int height, bool rowIsSelected)
        {
            if (rowNumber < 0 || rowNumber >= getNumRows())
            {
                return;
            }
            const auto &theme = m_themes[m_indices[static_cast<size_t>(rowNumber)]];

            const auto bg = m_owner.resolveThemeColour(mainBackgroundColourId, juce::ListBox::backgroundColourId);
            const auto altBg = m_owner.resolveThemeColour(alternateBackgroundColourId, juce::ListBox::backgroundColourId);
            const auto fg = m_owner.resolveThemeColour(mainForegroundColourId, juce::ListBox::textColourId);
            const auto accent = m_owner.resolveThemeColour(accentColourId, juce::TextButton::buttonOnColourId);

            if (rowIsSelected)
            {
                g.setColour(accent.withAlpha(0.18f));
                g.fillRect(0, 0, width, height);
                g.setColour(accent);
                g.fillRect(0, 0, 3, height);
            }
            else if (rowNumber % 2 == 1)
            {
                g.setColour(altBg.interpolatedWith(bg, 0.45f));
                g.fillRect(0, 0, width, height);
            }
            else
            {
                g.setColour(bg);
                g.fillRect(0, 0, width, height);
            }

            g.setColour(fg.withAlpha(0.06f));
            g.drawHorizontalLine(height - 1, 0.0f, static_cast<float>(width));

            // 16-colour swatch strip on the right (base00..base0F).
            constexpr int swatchCount = 16;
            constexpr int swatchWidth = 9;
            constexpr int pad = 8;
            const int stripWidth = swatchCount * swatchWidth;
            const int stripX = width - pad - stripWidth;
            const int swatchHeight = juce::jmin(16, height - 8);
            const int swatchY = (height - swatchHeight) / 2;
            for (int i = 0; i < swatchCount; ++i)
            {
                g.setColour(theme.palette[static_cast<size_t>(i)]);
                g.fillRect(stripX + i * swatchWidth, swatchY, swatchWidth - 1, swatchHeight);
            }

            // Theme name on the left.
            g.setColour(fg);
            g.setFont(juce::Font{juce::FontOptions{}.withHeight(13.5f)}.withStyle(rowIsSelected ? juce::Font::bold : juce::Font::plain));
            g.drawText(juce::String::fromUTF8(theme.name.c_str()), pad + 2, 0, stripX - pad - 8, height, juce::Justification::centredLeft, true);
        }

        void ThemeBrowserDialog::SwatchListModel::selectedRowsChanged(int lastRowSelected)
        {
            if (lastRowSelected >= 0 && m_onSelect)
            {
                m_onSelect(lastRowSelected);
            }
        }

        void ThemeBrowserDialog::SwatchListModel::listBoxItemDoubleClicked(int row, const juce::MouseEvent & /*event*/)
        {
            if (row >= 0 && m_onDoubleClick)
            {
                m_onDoubleClick(row);
            }
        }

        // ---- ThemeBrowserDialog ----------------------------------------------

        ThemeBrowserDialog::ThemeBrowserDialog(const std::vector<JucyTheme> &themes,
            size_t currentIndex,
            PreviewFn onPreview,
            CommitFn onCommit,
            RestoreFn onRestore)
            : m_themes{themes},
              m_openingIndex{currentIndex},
              m_selectedIndex{currentIndex},
              m_onPreview{std::move(onPreview)},
              m_onCommit{std::move(onCommit)},
              m_onRestore{std::move(onRestore)},
              m_titleLabel{"titleLabel", "Select Theme"},
              m_subtitleLabel{"subtitleLabel", "Click any theme to preview it live. Double-click or press OK to apply."}
        {
            std::vector<size_t> lightIndices;
            std::vector<size_t> darkIndices;
            for (size_t i = 0; i < m_themes.size(); ++i)
            {
                (m_themes[i].isDark ? darkIndices : lightIndices).push_back(i);
            }

            m_lightModel = std::make_unique<SwatchListModel>(*this,
                m_themes,
                lightIndices,
                [this](int row)
                {
                    selectThemeFrom(m_lightList, *m_lightModel, m_darkList, row);
                },
                [this](int row)
                {
                    selectThemeFrom(m_lightList, *m_lightModel, m_darkList, row);
                    close(true);
                });
            m_darkModel = std::make_unique<SwatchListModel>(*this,
                m_themes,
                darkIndices,
                [this](int row)
                {
                    selectThemeFrom(m_darkList, *m_darkModel, m_lightList, row);
                },
                [this](int row)
                {
                    selectThemeFrom(m_darkList, *m_darkModel, m_lightList, row);
                    close(true);
                });

            m_titleLabel.setFont(juce::Font{juce::FontOptions{}.withHeight(20.0f)}.boldened());
            m_titleLabel.setJustificationType(juce::Justification::centredLeft);
            addAndMakeVisible(m_titleLabel);

            m_subtitleLabel.setFont(juce::Font{juce::FontOptions{}.withHeight(13.0f)});
            m_subtitleLabel.setJustificationType(juce::Justification::centredLeft);
            addAndMakeVisible(m_subtitleLabel);

            m_lightLabel.setText(juce::String{std::format("Light ({})", lightIndices.size())}, juce::dontSendNotification);
            m_darkLabel.setText(juce::String{std::format("Dark ({})", darkIndices.size())}, juce::dontSendNotification);
            m_lightLabel.setFont(juce::Font{juce::FontOptions{}.withHeight(13.0f)}.boldened());
            m_darkLabel.setFont(juce::Font{juce::FontOptions{}.withHeight(13.0f)}.boldened());
            addAndMakeVisible(m_lightLabel);
            addAndMakeVisible(m_darkLabel);

            m_lightList.setModel(m_lightModel.get());
            m_darkList.setModel(m_darkModel.get());
            m_lightList.setRowHeight(kRowHeight);
            m_darkList.setRowHeight(kRowHeight);
            m_lightList.setOutlineThickness(0);
            m_darkList.setOutlineThickness(0);
            addAndMakeVisible(m_lightList);
            addAndMakeVisible(m_darkList);

            m_okButton.setButtonText("OK");
            m_cancelButton.setButtonText("Cancel");
            m_okButton.onClick = [this]
            {
                close(true);
            };
            m_cancelButton.onClick = [this]
            {
                close(false);
            };
            addAndMakeVisible(m_okButton);
            addAndMakeVisible(m_cancelButton);

            applyThemeToDialog(currentIndex);

            // Highlight the currently-active theme in whichever column it belongs to.
            if (const int lightRow = m_lightModel->rowForThemeIndex(currentIndex); lightRow >= 0)
            {
                m_lightList.selectRow(lightRow);
                m_lightList.scrollToEnsureRowIsOnscreen(lightRow);
            }
            else if (const int darkRow = m_darkModel->rowForThemeIndex(currentIndex); darkRow >= 0)
            {
                m_darkList.selectRow(darkRow);
                m_darkList.scrollToEnsureRowIsOnscreen(darkRow);
            }

            setSize(kDefaultWidth, kDefaultHeight);
        }

        ThemeBrowserDialog::~ThemeBrowserDialog()
        {
            // Detach models before they are destroyed while the ListBoxes still reference them.
            m_lightList.setModel(nullptr);
            m_darkList.setModel(nullptr);
            setLookAndFeel(nullptr);

            // Any close path that isn't an explicit OK restores the opening theme. This covers the
            // Cancel button, Esc, and the window close button (all of which destroy the dialog).
            if (!m_committed && m_onRestore)
            {
                m_onRestore(m_openingIndex);
            }
        }

        juce::Colour ThemeBrowserDialog::resolveThemeColour(int customColourId, int fallbackColourId) const
        {
            const auto &lf = getLookAndFeel();
            if (lf.isColourSpecified(customColourId))
            {
                return lf.findColour(customColourId);
            }
            return lf.findColour(fallbackColourId);
        }

        void ThemeBrowserDialog::applyThemeToDialog(size_t themeIndex)
        {
            theThemeManager.applyTheme(m_lookAndFeel, themeIndex, this, false);

            const auto bg = resolveThemeColour(mainBackgroundColourId, juce::ResizableWindow::backgroundColourId);
            const auto fg = resolveThemeColour(mainForegroundColourId, juce::Label::textColourId);
            const auto muted = resolveThemeColour(disabledForegroundColourId, juce::Label::textColourId);

            m_titleLabel.setColour(juce::Label::textColourId, fg);
            m_subtitleLabel.setColour(juce::Label::textColourId, muted);
            m_lightLabel.setColour(juce::Label::textColourId, fg);
            m_darkLabel.setColour(juce::Label::textColourId, fg);

            if (auto *dw = findParentComponentOfClass<juce::DialogWindow>())
            {
                dw->setBackgroundColour(bg);
            }

            m_lightList.repaint();
            m_darkList.repaint();
            repaint();
        }

        void ThemeBrowserDialog::paint(juce::Graphics &g)
        {
            const auto bg = resolveThemeColour(mainBackgroundColourId, juce::ResizableWindow::backgroundColourId);
            const auto altBg = resolveThemeColour(alternateBackgroundColourId, juce::ListBox::backgroundColourId);
            const auto fg = resolveThemeColour(mainForegroundColourId, juce::Label::textColourId);
            const auto muted = resolveThemeColour(disabledForegroundColourId, juce::Label::textColourId);
            const auto accent = resolveThemeColour(accentColourId, juce::TextButton::buttonOnColourId);

            g.fillAll(bg);

            // Active / previewed theme summary card
            if (!m_previewCardBounds.isEmpty() && m_selectedIndex < m_themes.size())
            {
                const auto &theme = m_themes[m_selectedIndex];
                const auto cardBounds = m_previewCardBounds.toFloat();
                g.setColour(altBg.interpolatedWith(bg, 0.25f));
                g.fillRoundedRectangle(cardBounds, 6.0f);
                g.setColour(fg.withAlpha(0.12f));
                g.drawRoundedRectangle(cardBounds.reduced(0.5f), 6.0f, 1.0f);

                auto inner = m_previewCardBounds.reduced(14, 9);

                // Right side: larger 16-colour base16 palette preview
                constexpr int swatchCount = 16;
                constexpr int swatchW = 14;
                const int stripW = swatchCount * swatchW;
                const auto swatchArea = inner.removeFromRight(stripW);
                const int swatchH = 22;
                const int swatchY = swatchArea.getY() + (swatchArea.getHeight() - swatchH) / 2;
                for (int i = 0; i < swatchCount; ++i)
                {
                    g.setColour(theme.palette[static_cast<size_t>(i)]);
                    g.fillRoundedRectangle(static_cast<float>(swatchArea.getX() + i * swatchW),
                        static_cast<float>(swatchY),
                        static_cast<float>(swatchW - 2),
                        static_cast<float>(swatchH),
                        2.0f);
                }
                inner.removeFromRight(12);

                g.setColour(muted);
                g.setFont(juce::Font{juce::FontOptions{}.withHeight(11.0f)}.boldened());
                g.drawText(theme.isDark ? "PREVIEWING (DARK)" : "PREVIEWING (LIGHT)",
                    inner.removeFromTop(15),
                    juce::Justification::centredLeft,
                    false);

                g.setColour(accent);
                g.setFont(juce::Font{juce::FontOptions{}.withHeight(17.0f)}.boldened());
                g.drawText(juce::String::fromUTF8(theme.name.c_str()), inner, juce::Justification::centredLeft, true);
            }

            // Subtle frames around both list boxes
            g.setColour(fg.withAlpha(0.14f));
            if (!m_lightFrameBounds.isEmpty())
            {
                g.drawRoundedRectangle(m_lightFrameBounds.toFloat().reduced(0.5f), 4.0f, 1.0f);
            }
            if (!m_darkFrameBounds.isEmpty())
            {
                g.drawRoundedRectangle(m_darkFrameBounds.toFloat().reduced(0.5f), 4.0f, 1.0f);
            }
        }

        void ThemeBrowserDialog::selectThemeFrom(juce::ListBox &source, SwatchListModel &model, juce::ListBox &other, int row)
        {
            juce::ignoreUnused(source);
            if (row < 0 || row >= model.getNumRows())
            {
                return;
            }
            // Single logical selection across both columns: clear the other column. Deselecting it
            // fires selectedRowsChanged(-1), which the model ignores, so there is no feedback loop.
            other.deselectAllRows();

            m_selectedIndex = model.themeIndexForRow(row);
            if (m_onPreview)
            {
                m_onPreview(m_selectedIndex);
            }
            // Re-theme this dialog itself to match the previewed theme.
            applyThemeToDialog(m_selectedIndex);
        }

        void ThemeBrowserDialog::close(bool commit)
        {
            if (commit)
            {
                m_committed = true;
                if (m_onCommit)
                {
                    m_onCommit(m_selectedIndex);
                }
            }
            if (auto *dw = findParentComponentOfClass<juce::DialogWindow>())
            {
                dw->exitModalState(commit ? 1 : 0);
            }
        }

        void ThemeBrowserDialog::resized()
        {
            auto area = getLocalBounds().reduced(kMargin);

            // Header
            m_titleLabel.setBounds(area.removeFromTop(26));
            m_subtitleLabel.setBounds(area.removeFromTop(18));
            area.removeFromTop(12);

            // Preview card
            m_previewCardBounds = area.removeFromTop(kPreviewCardHeight);
            area.removeFromTop(12);

            // Footer buttons
            auto buttonRow = area.removeFromBottom(kButtonHeight);
            area.removeFromBottom(10);
            m_cancelButton.setBounds(buttonRow.removeFromRight(96));
            buttonRow.removeFromRight(10);
            m_okButton.setBounds(buttonRow.removeFromRight(96));

            // Two columns: Light | Dark
            const int columnWidth = (area.getWidth() - 12) / 2;
            auto lightColumn = area.removeFromLeft(columnWidth);
            area.removeFromLeft(12);
            auto darkColumn = area;

            m_lightLabel.setBounds(lightColumn.removeFromTop(22));
            lightColumn.removeFromTop(4);
            m_lightFrameBounds = lightColumn;
            m_lightList.setBounds(m_lightFrameBounds.reduced(1));

            m_darkLabel.setBounds(darkColumn.removeFromTop(22));
            darkColumn.removeFromTop(4);
            m_darkFrameBounds = darkColumn;
            m_darkList.setBounds(m_darkFrameBounds.reduced(1));
        }

        void ThemeBrowserDialog::launch(juce::Component *parent,
            const std::vector<JucyTheme> &themes,
            size_t currentIndex,
            PreviewFn onPreview,
            CommitFn onCommit,
            RestoreFn onRestore)
        {
            auto *content = new ThemeBrowserDialog{themes, currentIndex, std::move(onPreview), std::move(onCommit), std::move(onRestore)};

            juce::DialogWindow::LaunchOptions options;
            options.content.setOwned(content);
            options.dialogTitle = "Select Theme";
            options.componentToCentreAround = parent;
            options.escapeKeyTriggersCloseButton = true;
            options.useNativeTitleBar = true;
            options.resizable = true;
            options.launchAsync();
        }

    } // namespace ui
} // namespace jucyaudio
