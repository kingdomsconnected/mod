#pragma once

// Server entities for KCDC's tests, made and reached through the world as the
// server's own code does since Framework 42.
//
// A test drives the server step by step on one thread and looks at an entity
// between two steps, so it keeps the pointer a handle gave it once the handle
// is gone. That is the Framework's own test convention
// (code/tests/replication_test_world.h); nothing but a test may do it. Every
// helper here lets go of its handle before it returns, so a test never holds
// one while it calls into a service that asks the world for an entity.
//
// FW_TESTING is defined for KCDCTests only: it makes TestAccess a friend of
// the ReplicationManager, which changes nothing of the class's layout.

#include <networking/replication/replication_manager.h>
#include <core_modules.h>
#include <networking/replication/world.h>

#include <mafianet/replica_manager3.h>

#include <cstdint>
#include <vector>

#ifndef FW_TESTING
#error "KCDCTests must define FW_TESTING to reach the replication manager's test door"
#endif

// The manager as the ReplicaManager3 it is, which is private to it: tests push
// connections and reference replicas by hand, with no network behind them.
struct Framework::Networking::Replication::TestAccess {
    static MafiaNet::ReplicaManager3 *Base(Framework::Networking::Replication::ReplicationManager *manager) {
        return manager;
    }
    static const Framework::Networking::Replication::InterestGrid &Interest(const Framework::Networking::Replication::ReplicationManager &manager) {
        return manager.Interest();
    }
    static Framework::Networking::Replication::InterestGrid::Scratch &MainScratch(Framework::Networking::Replication::ReplicationManager &manager) {
        return manager.MainScratch();
    }
    static MafiaNet::Connection_RM3 *AllocConnection(const Framework::Networking::Replication::ReplicationManager &manager, const MafiaNet::SystemAddress &address, MafiaNet::RakNetGUID guid) {
        return manager.AllocConnection(address, guid);
    }
    static void DeallocConnection(const Framework::Networking::Replication::ReplicationManager &manager, MafiaNet::Connection_RM3 *connection) {
        manager.DeallocConnection(connection);
    }
};

namespace KCDC::Tests::TestWorld {
    /** Creates a T in `manager`'s world and returns it unheld; nullptr if the type is not registered. */
    template <typename T>
    T *Make(Framework::Networking::Replication::ReplicationManager *manager) {
        Framework::Networking::Replication::Ref<T> created = manager->GetWorld().template Create<T>();
        return created ? &*created : nullptr;
    }

    /** The T with `id`, unheld; nullptr if the id does not resolve to exactly a T. */
    template <typename T>
    T *Find(Framework::Networking::Replication::ReplicationManager *manager, std::uint64_t id) {
        Framework::Networking::Replication::Ref<T> found = manager->GetWorld().template Write<T>(id);
        return found ? &*found : nullptr;
    }

    /** Every T that exists now, unheld, by ascending id. */
    template <typename T>
    std::vector<T *> All(Framework::Networking::Replication::ReplicationManager *manager) {
        std::vector<T *> all;
        for (const std::uint64_t id : manager->GetWorld().template IdsOf<T>()) {
            if (T *entity = Find<T>(manager, id)) {
                all.push_back(entity);
            }
        }
        return all;
    }

    /** Destroys `entity` with no handle held, so it goes at once. */
    inline bool Destroy(Framework::Networking::Replication::ReplicationManager *manager, Framework::Networking::Replication::NetworkEntity *entity) {
        return entity != nullptr && manager->GetWorld().Destroy(entity->GetNetworkID());
    }
} // namespace KCDC::Tests::TestWorld
