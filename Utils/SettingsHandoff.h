#pragma once

#include <atomic>
#include <optional>
#include <thread>
#include <type_traits>

namespace jucyaudio
{
    namespace util
    {
        struct SettingsHandoffTestAccess;

        /// @brief Hands a settings value from the message thread to the audio thread without the audio
        /// thread ever waiting, allocating, freeing or releasing a lock.
        ///
        /// Guarded by an atomic_flag, not a mutex. The audio thread tries it once (tryTake): if the
        /// message thread is mid-write, it gives up and the value stays pending for the next block. A
        /// mutex would not do even with try_lock, because unlocking one that another thread is blocked
        /// on goes through the kernel to wake it - the same reason PluginChain's fault buffer uses a
        /// flag. Only the message thread retries, and it waits at most for one copy of T.
        ///
        /// T must be trivially copyable (checked below), since the audio thread copies it.
        template <typename T> class SettingsHandoff final
        {
            friend struct SettingsHandoffTestAccess;

            static_assert(std::is_trivially_copyable_v<T>, "the audio thread copies T, so copying it must not allocate");

        public:
            /// @brief Publishes a new value. Not for the audio thread: waits for its copy to finish.
            void publish(const T &value) noexcept
            {
                lock();
                m_value = value;
                m_pending = true;
                m_guard.clear(std::memory_order_release);
            }

            /// @brief Takes the pending value, if any. Not for the audio thread: waits for the guard.
            std::optional<T> takeWaiting() noexcept
            {
                lock();
                return takeAndUnlock();
            }

            /// @brief Takes the pending value if the guard is free. For the audio thread; never waits.
            ///
            /// Returns nothing when nothing new was published, or when the message thread is writing;
            /// in that case the value stays pending and the next call takes it.
            std::optional<T> tryTake() noexcept
            {
                if (m_guard.test_and_set(std::memory_order_acquire))
                {
                    return std::nullopt;
                }
                return takeAndUnlock();
            }

        private:
            void lock() noexcept
            {
                // ponytail: a yield loop, bounded by the audio thread copying one T.
                while (m_guard.test_and_set(std::memory_order_acquire))
                {
                    std::this_thread::yield();
                }
            }

            std::optional<T> takeAndUnlock() noexcept
            {
                std::optional<T> taken;
                if (m_pending)
                {
                    taken = m_value;
                    m_pending = false;
                }
                m_guard.clear(std::memory_order_release);
                return taken;
            }

            std::atomic_flag m_guard = ATOMIC_FLAG_INIT;
            T m_value{};
            bool m_pending{false};
        };
    } // namespace util
} // namespace jucyaudio
