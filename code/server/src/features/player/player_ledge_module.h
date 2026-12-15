#pragma once

#include "shared/features/player/player_entity.h"
#include "shared/features/player/player_ledge.h"

#include <mafianet/types.h>

#include <cstddef>
#include <cstdint>

namespace KCDC::Features::Player {
    /** Relay for one player's vault, stamped with who went over. */
    class Ledge final {
      public:
        // Asks for the climber's streaming peers, which takes a handle on it: call with no handle held.
        static std::size_t Relay(const KCDC::Shared::RPC::PlayerLedgeGrab &grab, std::uint64_t actorNetworkId, MafiaNet::PeerGuid actorOwner);
    };
} // namespace KCDC::Features::Player
