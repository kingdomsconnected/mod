#pragma once

#include "shared/features/npc/npc_entity.h"
#include "shared/features/player/player_entity.h"

#include <core_modules.h>
#include <networking/replication/network_entity.h>
#include <networking/replication/replication_manager.h>
#include <networking/replication/world.h>

#include <glm/glm.hpp>

#include <cstdint>
#include <utility>

namespace KCDC::Features::Player {
    /**
     * One side of a blow or a shot: a player's body or a server NPC's, asked
     * the same questions. An NPC's life is its `spawnEpoch` and it can act
     * while alive; a player's is its soul's incarnation and state.
     */
    //
    // A Combatant holds its body: it is a world handle, so it lives in the
    // tightest scope that works, and while one is alive this thread may ask
    // the world for nothing else. Two bodies are taken together with
    // `FindPair`, never with two `Find` calls.
    struct Combatant {
        Framework::Networking::Replication::Ref<Shared::Entities::HumanEntity> humanRef;
        Framework::Networking::Replication::Ref<Shared::Entities::NpcEntity> npcRef;
        Shared::Entities::HumanEntity *human                      = nullptr;
        Shared::Entities::NpcEntity *npc                          = nullptr;
        Framework::Networking::Replication::NetworkEntity *entity = nullptr;

        explicit operator bool() const {
            return entity != nullptr;
        }

        std::uint64_t Id() const {
            return entity != nullptr ? entity->GetNetworkID() : 0;
        }

        std::uint32_t Incarnation() const {
            return npc != nullptr ? npc->spawnEpoch : human->soul.incarnation;
        }

        /** Whether the body is in a life at all: a living NPC, or a player's valid soul. */
        bool Valid() const {
            return npc != nullptr ? npc->alive : human->soul.valid;
        }

        /** Whether the body can still act on a blow: a living NPC, or a player whose soul can. */
        bool CanAct() const {
            return npc != nullptr ? npc->alive : human->soul.CanAct();
        }

        bool Ready() const {
            return npc != nullptr ? npc->transformReady : human->transformReady;
        }

        glm::vec3 Position() const {
            return npc != nullptr ? npc->position : human->position;
        }

        /** Lets go of the body; the Combatant is empty afterwards. */
        void Reset() {
            humanRef.Reset();
            npcRef.Reset();
            human  = nullptr;
            npc    = nullptr;
            entity = nullptr;
        }

        static Combatant Of(Framework::Networking::Replication::Ref<Shared::Entities::HumanEntity> &&ref) {
            Combatant combatant;
            if (ref) {
                combatant.human    = &*ref;
                combatant.entity   = combatant.human;
                combatant.humanRef = std::move(ref);
            }
            return combatant;
        }

        static Combatant Of(Framework::Networking::Replication::Ref<Shared::Entities::NpcEntity> &&ref) {
            Combatant combatant;
            if (ref) {
                combatant.npc    = &*ref;
                combatant.entity = combatant.npc;
                combatant.npcRef = std::move(ref);
            }
            return combatant;
        }

        /** Takes one body. No handle may be held by this thread. */
        static Combatant Find(std::uint64_t networkId) {
            auto *replication = Framework::CoreModules::GetReplication();
            if (replication == nullptr || networkId == 0) {
                return {};
            }
            auto &world = replication->GetWorld();
            if (world.Is<Shared::Entities::NpcEntity>(networkId)) {
                return Of(world.Write<Shared::Entities::NpcEntity>(networkId));
            }
            if (world.Is<Shared::Entities::HumanEntity>(networkId)) {
                return Of(world.Write<Shared::Entities::HumanEntity>(networkId));
            }
            return {};
        }

        /** Takes two bodies in one acquire. No handle may be held by this thread. The same id twice gives the body once, in `first`. */
        static std::pair<Combatant, Combatant> FindPair(std::uint64_t firstId, std::uint64_t secondId) {
            auto *replication = Framework::CoreModules::GetReplication();
            if (replication == nullptr) {
                return {};
            }
            if (firstId == 0 || secondId == 0 || firstId == secondId) {
                Combatant first = Find(firstId != 0 ? firstId : secondId);
                if (firstId == 0) {
                    return {Combatant {}, std::move(first)};
                }
                return {std::move(first), Combatant {}};
            }
            auto &world            = replication->GetWorld();
            const bool firstNpc    = world.Is<Shared::Entities::NpcEntity>(firstId);
            const bool secondNpc   = world.Is<Shared::Entities::NpcEntity>(secondId);
            const bool firstHuman  = !firstNpc && world.Is<Shared::Entities::HumanEntity>(firstId);
            const bool secondHuman = !secondNpc && world.Is<Shared::Entities::HumanEntity>(secondId);
            if (firstNpc && secondNpc) {
                auto [a, b] = world.Write<Shared::Entities::NpcEntity, Shared::Entities::NpcEntity>(firstId, secondId);
                return {Of(std::move(a)), Of(std::move(b))};
            }
            if (firstNpc && secondHuman) {
                auto [a, b] = world.Write<Shared::Entities::NpcEntity, Shared::Entities::HumanEntity>(firstId, secondId);
                return {Of(std::move(a)), Of(std::move(b))};
            }
            if (firstHuman && secondNpc) {
                auto [a, b] = world.Write<Shared::Entities::HumanEntity, Shared::Entities::NpcEntity>(firstId, secondId);
                return {Of(std::move(a)), Of(std::move(b))};
            }
            if (firstHuman && secondHuman) {
                auto [a, b] = world.Write<Shared::Entities::HumanEntity, Shared::Entities::HumanEntity>(firstId, secondId);
                return {Of(std::move(a)), Of(std::move(b))};
            }
            if (firstNpc || firstHuman) {
                return {Find(firstId), Combatant {}};
            }
            if (secondNpc || secondHuman) {
                return {Combatant {}, Find(secondId)};
            }
            return {};
        }

        /**
         * The id of the body a connection may speak for: the NPC it names
         * (whose simulator must still be checked against `guid` once it is
         * held, with `SpeaksFor`), otherwise the connection's own player.
         * Takes no handle.
         */
        static std::uint64_t SenderId(std::uint64_t networkId, MafiaNet::PeerGuid guid) {
            auto *replication = Framework::CoreModules::GetReplication();
            if (replication == nullptr) {
                return 0;
            }
            if (networkId != 0 && replication->GetWorld().Is<Shared::Entities::NpcEntity>(networkId)) {
                return networkId;
            }
            const std::uint64_t viewer = replication->GetViewerId(guid);
            return viewer != 0 && replication->GetWorld().Is<Shared::Entities::HumanEntity>(viewer) ? viewer : 0;
        }

        /** For a body found through `SenderId`: whether `guid` speaks for it. An NPC only by its simulator. */
        bool SpeaksFor(MafiaNet::PeerGuid guid) const {
            return entity != nullptr && (npc == nullptr || npc->ownerGUID == guid);
        }

        /** The body a connection speaks for, held: `SenderId` then `Find`. No handle may be held by this thread. */
        static Combatant Sender(std::uint64_t networkId, MafiaNet::PeerGuid guid) {
            Combatant body = Find(SenderId(networkId, guid));
            if (!body.SpeaksFor(guid)) {
                return {};
            }
            return body;
        }
    };
} // namespace KCDC::Features::Player
