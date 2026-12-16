#pragma once

#include <voice/voice_config.h>

#include <array>
#include <cstddef>
#include <cstdint>

namespace KCDC::Features::Social {
    // Game thread only. One probe per publication at most, rotating through
    // audible slots so a low frame rate cannot starve the last talker.
    class VoiceOcclusion final {
      public:
        static constexpr std::size_t kSlots = Framework::Voice::kMaxAudibleTalkers;

        std::size_t Select(const std::array<std::uint64_t, kSlots> &avatars, std::uint64_t now) {
            std::size_t selected = kSlots;
            for (std::size_t offset = 0; offset < kSlots; ++offset) {
                const std::size_t index = (_cursor + offset) % kSlots;
                Slot &slot              = _slots[index];
                if (slot.avatar != avatars[index]) {
                    slot = Slot {avatars[index]};
                }
                if (selected == kSlots && slot.avatar != 0 && now >= slot.nextCheck) {
                    selected       = index;
                    slot.nextCheck = now + kIntervalMs;
                    slot.blocked   = false;
                }
            }
            if (selected != kSlots) {
                _cursor = (selected + 1) % kSlots;
            }
            return selected;
        }

        void SetBlocked(std::size_t index, bool blocked) {
            _slots[index].blocked = blocked;
        }

        bool IsBlocked(std::size_t index) const {
            return _slots[index].blocked;
        }

      private:
        static constexpr std::uint64_t kIntervalMs = 100;

        struct Slot {
            std::uint64_t avatar    = 0;
            std::uint64_t nextCheck = 0;
            bool blocked            = false;
        };

        std::array<Slot, kSlots> _slots {};
        std::size_t _cursor = 0;
    };
} // namespace KCDC::Features::Social
