#pragma once

#include <core_modules.h>
#include <networking/network_peer.h>
#include <networking/replication/replication_manager.h>

#include <cstddef>
#include <cstdint>

namespace KCDC {
    /**
     * Sends `message` to every peer streaming the entity `actorNetworkId`,
     * except `actorOwner`, the actor's own owner, who produced it. Returns how
     * many peers it reached.
     *
     * Asks the replication manager for the entity's streaming peers, which
     * takes a handle on it: call with no handle held (read the owner first,
     * let go, then relay).
     */
    template <typename Message> std::size_t RelayToStreamingPeers(Message &message, std::uint64_t actorNetworkId, MafiaNet::PeerGuid actorOwner, Framework::Networking::Channel channel = Framework::Networking::Channel::Events) {
        auto *replication = Framework::CoreModules::GetReplication();
        auto *net         = Framework::CoreModules::GetNetworkPeer();
        if (replication == nullptr || net == nullptr || actorNetworkId == 0) {
            return 0;
        }
        std::size_t recipients = 0;
        for (const MafiaNet::PeerGuid peer : replication->StreamingPeers(actorNetworkId)) {
            if (peer != actorOwner) {
                net->SendRPC(message, MafiaNet::ToGuid(peer), MafiaNet::Priority::High, MafiaNet::Reliability::ReliableOrdered, channel);
                ++recipients;
            }
        }
        return recipients;
    }
} // namespace KCDC
