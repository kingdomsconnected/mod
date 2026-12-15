#pragma once

#include "shared/features/quest/quest_entity.h"
#include "shared/features/quest/quest_progress.h"
#include "shared/features/quest/quest_rpc.h"

#include <cstddef>
#include <cstdint>
#include <mafianet/types.h>
#include <optional>
#include <string>
#include <vector>

namespace KCDC::Features::Quest {
    /**
     * What the server can do with quests, in one place, so a script and a
     * command write the same journal entry.
     *
     * A quest is state: it exists until it is removed, and a client that
     * arrives late finds it in their journal. The toast that says something
     * changed is the opposite -- an event, raised by `Announce` on whoever is
     * there at the time. The client is a renderer; every transition is decided
     * here.
     */
    class Quests {
      public:
        /** Registers the one message this feature listens for. Called once at startup. */
        static void Install();

        /** The network ids of every replicated quest, optionally narrowed to one virtual world. Walks every quest: call with no handle held. */
        static std::vector<std::uint64_t> Collect(std::optional<MafiaNet::VirtualWorldId> virtualWorld);

        /** The network id of the quest with that key, or 0. A key is unique per owner, so `owner` names one player's copy and without it the first match answers. Walks every quest: call with no handle held. */
        static std::uint64_t Find(const std::string &questKey, std::optional<MafiaNet::VirtualWorldId> virtualWorld, std::optional<MafiaNet::PeerGuid> owner = std::nullopt);

        /** The connection a quest was written for, or none when it went to the whole world. */
        static std::optional<MafiaNet::PeerGuid> OwnerOf(const Shared::Entities::QuestEntity *quest);

        /** Raises the game's own quest toast on whoever can see this quest. An event, so a client that was not there never hears it. Reads the quest, then walks the players: call with no handle held. */
        static void Announce(std::uint64_t questNetworkId, Shared::RPC::QuestAnnounceKind kind, const std::string &detail = std::string());

        /**
         * Writes a quest into everyone's journal in `virtualWorld`, or one
         * player's when `owner` names one. Returns its network id; 0 when the key is malformed or
         * taken: two rows with one identity leave the objective tracker
         * resolving a name to either of them.
         */
        static std::uint64_t Give(const std::string &questKey, const std::string &title, const std::string &description, Shared::Entities::QuestType questType, const std::vector<Shared::Entities::QuestObjective> &objectives,
            std::optional<MafiaNet::PeerGuid> owner, std::uint32_t virtualWorld);

        /** Retitles a live quest. Silent: nothing about a correction is worth a toast. */
        static void SetText(Shared::Entities::QuestEntity *quest, const std::string &title, const std::string &description);

        /** Moves a quest's state on. `announce` sends the matching toast alongside the state. Takes the quest, then announces with it let go: call with no handle held. */
        static void SetProgress(std::uint64_t questNetworkId, Shared::Entities::QuestProgress progress, bool announce);

        /** Rewrites one objective in place. Out-of-range indices are refused rather than grown into. Call with no handle held. */
        static void SetObjective(std::uint64_t questNetworkId, std::size_t index, const Shared::Entities::QuestObjective &objective, bool announce);

        /** Replaces the whole objective list. Anything past `QuestEntity::kMaxObjectives` is dropped. Call with no handle held. */
        static void SetObjectives(std::uint64_t questNetworkId, const std::vector<Shared::Entities::QuestObjective> &objectives, bool announce);

        /**
         * Starts or stops `player`'s client following a quest, as the journal's
         * track button would. Without a player it goes to everyone who can see
         * the quest: its owner, or every player in its world. Answers how many
         * clients were told, and none for a player the quest is not theirs to see.
         *
         * Following is the player's afterwards: this is an instruction, and
         * the outcome comes back through `questTrackingChanged` like any other.
         * Reads the quest, then the players: call with no handle held.
         */
        static std::size_t Track(std::uint64_t questNetworkId, bool tracked, std::optional<std::uint64_t> playerNetworkId = std::nullopt);

        /** Destroys the quest; asks the world for nothing else, so a caller may hold the quest's handle. */
        static void Remove(Shared::Entities::QuestEntity *quest);
        static std::size_t RemoveAll(std::optional<MafiaNet::VirtualWorldId> virtualWorld);
    };
} // namespace KCDC::Features::Quest
