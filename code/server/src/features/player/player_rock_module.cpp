#include "features/player/player_rock_module.h"

#include "core/peer_relay.h"
#include "core/tick_rpc.h"
#include "shared/features/player/player_entity.h"

#include <core_modules.h>
#include <mafianet/get_time.h>
#include <networking/network_peer.h>
#include <networking/replication/replication_manager.h>

namespace KCDC::Features::Player {
    void Rock::Install() {
        KCDC::Core::RegisterTickRPC<KCDC::Shared::RPC::RockLaunched>([this](const KCDC::Shared::RPC::RockLaunched &message, Framework::Networking::Sender sender) { OnLaunched(message, sender); });
    }

    void Rock::OnLaunched(const KCDC::Shared::RPC::RockLaunched &message, const Framework::Networking::Sender &sender) {
        if (!message.IsSane()) {
            return;
        }
        auto relay                      = message;
        MafiaNet::PeerGuid throwerOwner = MafiaNet::UNASSIGNED_PEER_GUID;
        {
            auto thrower = KCDC::Core::EntityWorld().Write<KCDC::Shared::Entities::HumanEntity>(sender.Avatar());
            if (!thrower || !thrower->transformReady || !thrower->soul.CanAct() || thrower->soul.incarnation != message.incarnation || thrower->stateEpoch != message.epoch) {
                return;
            }
            if (!_players[thrower->GetNetworkID()].Accept(message, thrower->position, MafiaNet::GetTime())) {
                return;
            }
            relay.throwerNetworkId = thrower->GetNetworkID();
            throwerOwner           = thrower->ownerGUID;
        }
        // Relayed with the thrower let go: the relay asks for the body itself.
        KCDC::RelayToStreamingPeers(relay, relay.throwerNetworkId, throwerOwner);
    }

    void Rock::Update() {
        auto &world = KCDC::Core::EntityWorld();
        std::erase_if(_players, [&world](const auto &entry) { return !world.Is<KCDC::Shared::Entities::HumanEntity>(entry.first); });
    }
} // namespace KCDC::Features::Player
