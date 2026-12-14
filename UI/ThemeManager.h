#pragma once

#include <UI/JucyLookAndFeel.h>
#include <array>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <toml++/toml.h>
#include <unordered_map>
#include <juce_gui_basics/juce_gui_basics.h>

namespace jucyaudio
{
    namespace ui
    {
        struct JucyTheme
        {
            std::string name;
            std::unordered_map<int, juce::Colour> colours;
            // Raw base16 palette (base00..base0F) for swatch previews, and the light/dark
            // classification used to split themes in the picker. Populated from [palette].
            std::array<juce::Colour, 16> palette{};
            bool isDark{true};
        };

        class ThemeManager final
        {
        public:
            ThemeManager() = default;
            ~ThemeManager() = default;
            
            void initialize(const std::filesystem::path &themesFolderPath, const std::string& currentThemeName);

            /// @brief Releases the shared LookAndFeel before JUCE tears down its MessageManager/LeakDetector.
            void shutdown();

            /// @brief Returns the single application-wide JucyLookAndFeel instance (created lazily).
            JucyLookAndFeel &getLookAndFeel();

            // Where the themes shipped with the app are: inside the bundle on macOS, next to the executable elsewhere.
            static std::filesystem::path bundledThemesDirectory();

            void applyCurrentTheme()
            {
                applyTheme(m_currentThemeIndex);
            }

            bool isCurrentIndex(size_t index) const
            {
                return index == m_currentThemeIndex;
            }

            size_t getCurrentThemeIndex() const
            {
                return m_currentThemeIndex;
            }

            /// @brief Applies @p themeIndex to the single shared JucyLookAndFeel, installs it as JUCE's global
            ///        default, and notifies every open desktop window/dialog so themes and fonts update live (#252).
            std::string applyTheme(size_t themeIndex);

            const auto& getAvailableThemes() const
            {
                return m_availableThemes;
            }

        private:
            std::optional<JucyTheme> loadThemeFromFile(const std::filesystem::path &path);

            std::string getNameOfTheme(size_t themeIndex) const
            {
                if (themeIndex < m_availableThemes.size())
                {
                    return m_availableThemes[themeIndex].name;
                }
                return {};
            }

            size_t getThemeIndexByName(const std::string &themeName) const
            {
                for (size_t i = 0; i < m_availableThemes.size(); ++i)
                {
                    if (m_availableThemes[i].name == themeName)
                    {
                        return i;
                    }
                }
                return 0; // Not found => revert to default theme
            }

            std::vector<JucyTheme> m_availableThemes;
            const size_t INVALID_THEME_INDEX = static_cast<size_t>(-1); // Sentinel value for invalid index
            size_t m_currentThemeIndex{INVALID_THEME_INDEX}; // Index of the currently applied theme (initial: not registered at all)
            std::unique_ptr<JucyLookAndFeel> m_lookAndFeel;
        };

        extern ThemeManager theThemeManager;
    } // namespace ui
} // namespace jucyaudio