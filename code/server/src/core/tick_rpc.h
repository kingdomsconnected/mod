#pragma once

#include <core_modules.h>
#include <logging/logger.h>
#include <networking/network_server.h>
#include <networking/sender.h>
#include <networking/replication/replication_manager.h>
#include <networking/replication/world.h>
#include <utils/task_scheduler.h>

#include <function2/function2.hpp>

#include <cstdint>

namespace KCDC::Core {
    /**
     * Registers a server RPC whose handler runs on the tick thread.
     *
     * Since Framework 42 the server decodes every RPC on a packet thread of
     * its own. KCDC's services keep their state in plain members that the
     * tick (PostUpdate) and the script thread already hand to each other
     * through the Framework's world lock; the packet thread takes no part in
     * that handoff. Rather than put every service behind a lock of its own,
     * the packet thread only decodes: the payload and the sender are copied
     * and posted to the tick thread, which runs the handler at the top of its
     * next tick, inside the world lock, in the order the packets arrived. So
     * a handler may touch any service as PostUpdate does, and reaches
     * entities through `Framework::CoreModules::GetReplication()->GetWorld()`
     * handles like every other server code.
     *
     * A handler runs up to one tick after its packet arrived -- what it did
     * before Framework 42, when the tick drained packets itself. The sender's
     * avatar is looked up when the handler asks (`sender.Avatar()`), so a
     * connection that left in between answers 0.
     *
     * Call from `Server::PostInit` or `PostScriptInit` only: the packet thread
     * reads the handler table without a lock once it has started.
     */
    template <typename T>
    void RegisterTickRPC(fu2::function<void(const T &payload, Framework::Networking::Sender sender) const> handler) {
        auto *net = static_cast<Framework::Networking::NetworkServer *>(Framework::CoreModules::GetNetworkPeer());
        if (net == nullptr) {
            Framework::Logging::GetLogger("KCDCServer")->critical("An RPC handler was registered before the network server exists");
            return;
        }
        auto shared = std::make_shared<fu2::function<void(const T &, Framework::Networking::Sender) const>>(std::move(handler));
        net->template RegisterRPC<T>([shared](const T &payload, Framework::Networking::Sender sender, Framework::Networking::Replication::World &) {
            auto *scheduler = Framework::CoreModules::GetTaskScheduler();
            if (scheduler == nullptr) {
                return;
            }
            scheduler->PostToOwner([shared, payload, sender] {
                (*shared)(payload, sender);
            });
        });
    }

    /** The server's replicated world: every entity and registered state is taken from it by handle. */
    inline Framework::Networking::Replication::World &EntityWorld() {
        return Framework::CoreModules::GetReplication()->GetWorld();
    }

    /**
     * The network id of an entity reached through a read handle. MafiaNet's NetworkIDObject::GetNetworkID is not
     * const, though it changes nothing once the id is set, so a `ConstRef` cannot call it; `handle.Id()` is the
     * same answer where the handle itself is in scope.
     */
    inline std::uint64_t NetworkIdOf(const Framework::Networking::Replication::NetworkEntity &entity) {
        return const_cast<Framework::Networking::Replication::NetworkEntity &>(entity).GetNetworkID();
    }

    /** The network server, for sends; nullptr before the networking engine exists. */
    inline Framework::Networking::NetworkServer *GetNetworkServer() {
        return static_cast<Framework::Networking::NetworkServer *>(Framework::CoreModules::GetNetworkPeer());
    }
} // namespace KCDC::Core
