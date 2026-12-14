#pragma once

namespace jucyaudio
{
    namespace config
    {
        /// Narrow read-only accessors used by Database/ so database translation units
        /// do not depend on UI/Settings.h (#254). Implemented in UI/Settings.cpp.
        bool showOfflineTracks();
        bool useSmartAutomix();
        bool linkEnvelopePointsToAttachPoints();
        int smartAutomixMaxSearchSeconds();
    } // namespace config
} // namespace jucyaudio
