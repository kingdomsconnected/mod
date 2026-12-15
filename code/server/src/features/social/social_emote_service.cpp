#include "social_emote_service.h"

#include "core/tick_rpc.h"

#include "shared/features/player/player_entity.h"
#include <core_modules.h>
#include <mafianet/get_time.h>
#include <networking/network_peer.h>
#include <networking/replication/replication_manager.h>

namespace KCDC::Features::Social {
    void EmoteService::Install() {
        if (KCDC::Core::GetNetworkServer() == nullptr) {
            return;
        }
        KCDC::Core::RegisterTickRPC<Shared::RPC::Emote>([this](const Shared::RPC::Emote &event, Framework::Networking::Sender sender) {
            auto *peer = KCDC::Core::GetNetworkServer();
            if (!event.IsSane() || peer == nullptr) {
                return;
            }
            const MafiaNet::PeerGuid guid = sender.Guid();
            const std::uint64_t actorId   = sender.Avatar();
            if (actorId == 0 || !KCDC::Core::EntityWorld().Is<Shared::Entities::HumanEntity>(actorId) || !_senders[guid].Accept(event, MafiaNet::GetTime(), true)) {
                return;
            }
            // Resolve sender identity from the connection.
            auto relay           = event;
            relay.actorNetworkId = actorId;
            peer->BroadcastRPC(relay);
        });
    }

    void EmoteService::OnPlayerDisconnect(MafiaNet::PeerGuid guid) {
        _senders.erase(guid);
    }
} // namespace KCDC::Features::Social
