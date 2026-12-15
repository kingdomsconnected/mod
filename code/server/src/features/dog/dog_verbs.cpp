#include "dog_verbs.h"

#include "features/dog/dog_scripting.h"

#include "shared/features/player/player_entity.h"

#include "core/tick_rpc.h"

#include <core_modules.h>
#include <logging/logger.h>
#include <networking/replication/replication_manager.h>

#include <utility>
#include <vector>

namespace KCDC::Features::Dog {
    namespace {
        constexpr const char *kLogger = "KCDCServer";

        // The peer that plays this body, or the unassigned guid when the id names nothing live. Takes a handle on the player: call it with nothing held.
        MafiaNet::PeerGuid PeerOf(std::uint64_t playerNetworkId) {
            if (Framework::CoreModules::GetReplication() == nullptr || playerNetworkId == 0) {
                return MafiaNet::UNASSIGNED_PEER_GUID;
            }

            auto human = KCDC::Core::EntityWorld().Read<Shared::Entities::HumanEntity>(playerNetworkId);
            return human ? human->ownerGUID : MafiaNet::UNASSIGNED_PEER_GUID;
        }
    } // namespace

    std::uint64_t Dogs::Spawn(const std::string &soulGuid, std::uint64_t ownerNetworkId, const glm::vec3 &position, const glm::quat &rotation, const std::string &name) {
        if (Framework::CoreModules::GetReplication() == nullptr) {
            return 0;
        }

        // Resolved before the dog is created: World::Create may not be called with the owner held.
        const MafiaNet::PeerGuid owner = PeerOf(ownerNetworkId);

        std::uint64_t dogNetworkId = 0;
        {
            auto dog = KCDC::Core::EntityWorld().Create<Shared::Entities::DogEntity>();
            if (!dog) {
                return 0;
            }

            dog->soulGuid = soulGuid.empty() ? Shared::Entities::DogEntity::kDefaultSoulGuid : soulGuid;

            // Before the entity replicates, so the name and the master ride the construction snapshot rather than arriving a tick after the body. A dog that spawned masterless for one tick would be a stray on every client for that tick, and the world is authored to notice one.
            dog->name           = name;
            dog->ownerNetworkId = ownerNetworkId;
            dog->position       = position;
            dog->rotation       = rotation;
            dog->SetVirtualWorld(MafiaNet::VIRTUAL_WORLD_GLOBAL);

            Framework::Logging::GetLogger(kLogger)->info("Spawned dog {} (soul '{}', name '{}', owner {}) at {:.2f}, {:.2f}, {:.2f}", dog->GetNetworkID(), dog->soulGuid, dog->name, ownerNetworkId, position.x, position.y, position.z);

            // Authority last: SetOwner tells the new owner directly, and it has nothing to be told about until the fields above are settled.
            if (owner != MafiaNet::UNASSIGNED_PEER_GUID) {
                dog->SetOwner(owner);
            }
            dogNetworkId = dog->GetNetworkID();
        }

        Scripting::Events::DogSpawned(dogNetworkId);
        return dogNetworkId;
    }

    void Dogs::Destroy(std::uint64_t dogNetworkId) {
        if (dogNetworkId == 0 || !KCDC::Core::EntityWorld().Is<Shared::Entities::DogEntity>(dogNetworkId)) {
            return;
        }

        // While the entity is still here, so a handler can still read its owner and its name.
        Scripting::Events::DogDestroyed(dogNetworkId);

        if (Framework::CoreModules::GetReplication() != nullptr) {
            KCDC::Core::EntityWorld().Destroy(dogNetworkId);
        }
    }

    void Dogs::Rename(Shared::Entities::DogEntity *dog, const std::string &name) {
        if (dog == nullptr || dog->name == name) {
            return;
        }

        dog->name = name;

        // Nothing else to do: the key on the animal's soul is built from its NetworkID, so it is already right, and the localization hook reads this field back every time the engine resolves that key.
        Framework::Logging::GetLogger(kLogger)->info("Dog {} renamed to '{}'", dog->GetNetworkID(), name);
    }

    bool Dogs::SetOwner(std::uint64_t dogNetworkId, std::uint64_t playerNetworkId) {
        // The player's peer is read before the dog is taken: one handle at a time.
        const MafiaNet::PeerGuid owner = PeerOf(playerNetworkId);
        if (playerNetworkId != 0 && owner == MafiaNet::UNASSIGNED_PEER_GUID) {
            return false;
        }

        std::uint64_t previous = 0;
        {
            auto dog = KCDC::Core::EntityWorld().Write<Shared::Entities::DogEntity>(dogNetworkId);
            if (!dog) {
                return false;
            }
            if (dog->ownerNetworkId == playerNetworkId) {
                return true;
            }

            previous            = dog->ownerNetworkId;
            dog->ownerNetworkId = playerNetworkId;

            if (owner == MafiaNet::UNASSIGNED_PEER_GUID) {
                // Back to the server, which then places the animal for everyone from its own last known pose. Every client releases the possession from the replicated field on its next frame.
                dog->SetOwner(MafiaNet::UNASSIGNED_PEER_GUID);
            }
            else {
                // Authority first, then the push: ForceState only speaks to an owner, and it is what fences the new owner's in-flight updates -- which still carry the previous master -- from clearing what was just set.
                dog->SetOwner(owner);
                dog->ForceState();
            }
        }

        Framework::Logging::GetLogger(kLogger)->info("Dog {} handed from player {} to player {}", dogNetworkId, previous, playerNetworkId);
        Scripting::Events::DogOwnerChanged(dogNetworkId, playerNetworkId);
        return true;
    }

    void Dogs::SetMode(std::uint64_t dogNetworkId, std::uint8_t mode) {
        {
            auto dog = KCDC::Core::EntityWorld().Write<Shared::Entities::DogEntity>(dogNetworkId);
            if (!dog || dog->mode == mode) {
                return;
            }

            dog->mode = mode;

            // Forced as well as replicated: the field channel is withheld from the dog's own owner, which is the one peer that has to act on a mode change.
            dog->ForceState();
        }

        Framework::Logging::GetLogger(kLogger)->info("Dog {} switched to mode {}", dogNetworkId, mode);
        Scripting::Events::DogModeChanged(dogNetworkId, mode);
    }

    std::uint64_t Dogs::OwnedBy(std::uint64_t playerNetworkId) {
        if (Framework::CoreModules::GetReplication() == nullptr || playerNetworkId == 0) {
            return 0;
        }

        std::uint64_t owned = 0;
        KCDC::Core::EntityWorld().ForEachRead<Shared::Entities::DogEntity>([&owned, playerNetworkId](Framework::Networking::Replication::ConstRef<Shared::Entities::DogEntity> &dog) {
            if (dog->ownerNetworkId == playerNetworkId) {
                owned = dog.Id();
            }
        });
        return owned;
    }

    void Dogs::OwnerLeft(std::uint64_t playerNetworkId) {
        if (Framework::CoreModules::GetReplication() == nullptr || playerNetworkId == 0) {
            return;
        }

        // Every one of them, not just `OwnedBy`'s: nothing stops a script giving a player a second dog. Collected first, since the walk holds each dog and the verbs below take it again.
        std::vector<std::pair<std::uint64_t, bool>> owned;
        KCDC::Core::EntityWorld().ForEachRead<Shared::Entities::DogEntity>([&owned, playerNetworkId](Framework::Networking::Replication::ConstRef<Shared::Entities::DogEntity> &dog) {
            if (dog->ownerNetworkId == playerNetworkId) {
                owned.emplace_back(dog.Id(), dog->destroyWithOwner);
            }
        });

        for (const std::pair<std::uint64_t, bool> &dog : owned) {
            if (dog.second) {
                Destroy(dog.first);
            }
            else {
                // Back to the server, which has no brain to run it: the body stays where the owner's game last put it until a script hands it to somebody.
                SetOwner(dog.first, 0);
            }
        }
    }
} // namespace KCDC::Features::Dog
