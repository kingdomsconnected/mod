#include "quest_verbs.h"

#include "shared/entity_filter.h"
#include "shared/features/player/player_entity.h"
#include "shared/features/quest/quest_rpc.h"

#include "core/tick_rpc.h"
#include "features/quest/quest_scripting.h"

#include <algorithm>
#include <core_modules.h>
#include <logging/logger.h>
#include <networking/network_peer.h>
#include <networking/replication/replication_manager.h>
#include <networking/replication/world.h>

namespace KCDC::Features::Quest {
    namespace {
        constexpr const char *kLogger = "Quest";

        /** Trimmed rather than refused: a title one character over length is not worth losing the quest over. */
        std::string Bounded(const std::string &text) {
            return text.size() <= Shared::Entities::QuestEntity::kMaxTextLength ? text : text.substr(0, Shared::Entities::QuestEntity::kMaxTextLength);
        }

        void WriteObjectives(Shared::Entities::QuestEntity *quest, const std::vector<Shared::Entities::QuestObjective> &objectives) {
            const std::size_t count = std::min(objectives.size(), Shared::Entities::QuestEntity::kMaxObjectives);

            for (std::size_t index = 0; index < Shared::Entities::QuestEntity::kMaxObjectives; ++index) {
                if (index < count) {
                    quest->objectiveText[index]        = Bounded(objectives[index].text);
                    quest->objectiveProgress[index]    = static_cast<std::uint8_t>(objectives[index].progress);
                    quest->objectiveOptional[index]    = objectives[index].optional;
                    quest->objectiveHasPosition[index] = objectives[index].hasPosition;
                    quest->objectivePosition[index]    = objectives[index].hasPosition ? objectives[index].position : glm::vec3(0.0F);
                }
                else {
                    // Cleared rather than left behind: every slot goes over the
                    // wire on every write, so a stale one would keep arriving.
                    quest->objectiveText[index].clear();
                    quest->objectiveProgress[index]    = static_cast<std::uint8_t>(Shared::Entities::QuestProgress::None);
                    quest->objectiveOptional[index]    = false;
                    quest->objectiveHasPosition[index] = false;
                    quest->objectivePosition[index]    = glm::vec3(0.0F);
                }
            }

            quest->objectiveCount = static_cast<std::uint8_t>(count);
        }
    } // namespace

    std::vector<std::uint64_t> Quests::Collect(std::optional<MafiaNet::VirtualWorldId> virtualWorld) {
        std::vector<std::uint64_t> quests;
        if (auto *replication = Framework::CoreModules::GetReplication()) {
            replication->GetWorld().ForEachRead<Shared::Entities::QuestEntity>([&](Framework::Networking::Replication::ConstRef<Shared::Entities::QuestEntity> &quest) {
                if (Shared::Entities::InWorld(&*quest, virtualWorld)) {
                    quests.push_back(quest.Id());
                }
            });
        }
        return quests;
    }

    void Quests::Install() {
        if (KCDC::Core::GetNetworkServer() == nullptr) {
            Framework::Logging::GetLogger(kLogger)->error("Quest RPC installation has no network peer");
            return;
        }

        // The one thing a client tells the server about a quest, and a report
        // rather than a request: nothing here refuses it or writes back.
        KCDC::Core::RegisterTickRPC<Shared::RPC::QuestTrackChanged>([](const Shared::RPC::QuestTrackChanged &change, Framework::Networking::Sender sender) {
            if (!change.IsSane() || Framework::CoreModules::GetReplication() == nullptr) {
                return;
            }

            const MafiaNet::PeerGuid guid          = sender.Guid();
            const std::uint64_t playerNetworkId    = sender.Avatar();
            MafiaNet::VirtualWorldId playerWorld   = MafiaNet::VIRTUAL_WORLD_GLOBAL;
            {
                Framework::Networking::Replication::ConstRef<Shared::Entities::HumanEntity> player = KCDC::Core::EntityWorld().Read<Shared::Entities::HumanEntity>(playerNetworkId);
                if (!player) {
                    return;
                }
                playerWorld = player->GetVirtualWorld();
            }

            // Resolved against the sender, so a client can only speak for a
            // quest it was given: its own copy first, then a world-wide one.
            std::uint64_t questNetworkId = Find(change.questKey, playerWorld, guid);
            if (questNetworkId == 0) {
                questNetworkId = Find(change.questKey, playerWorld);
                if (questNetworkId != 0) {
                    bool owned = false;
                    if (Framework::Networking::Replication::ConstRef<Shared::Entities::QuestEntity> quest = KCDC::Core::EntityWorld().Read<Shared::Entities::QuestEntity>(questNetworkId)) {
                        owned = OwnerOf(&*quest).has_value();
                    }
                    if (owned) {
                        return;
                    }
                }
            }
            if (questNetworkId == 0) {
                return;
            }

            Scripting::Events::QuestTrackingChanged(questNetworkId, playerNetworkId, change.tracked);
        });
    }

    std::optional<MafiaNet::PeerGuid> Quests::OwnerOf(const Shared::Entities::QuestEntity *quest) {
        if (quest == nullptr || quest->streaming.targetGUID == MafiaNet::UNASSIGNED_PEER_GUID) {
            return std::nullopt;
        }
        return quest->streaming.targetGUID;
    }

    std::uint64_t Quests::Find(const std::string &questKey, std::optional<MafiaNet::VirtualWorldId> virtualWorld, std::optional<MafiaNet::PeerGuid> owner) {
        std::uint64_t found = 0;
        if (auto *replication = Framework::CoreModules::GetReplication()) {
            replication->GetWorld().ForEachRead<Shared::Entities::QuestEntity>([&](Framework::Networking::Replication::ConstRef<Shared::Entities::QuestEntity> &quest) {
                if (!Shared::Entities::InWorld(&*quest, virtualWorld) || quest->questKey != questKey) {
                    return Framework::Networking::Replication::Walk::Continue;
                }
                if (owner.has_value() && OwnerOf(&*quest) != owner) {
                    return Framework::Networking::Replication::Walk::Continue;
                }
                found = quest.Id();
                return Framework::Networking::Replication::Walk::Stop;
            });
        }
        return found;
    }

    void Quests::Announce(std::uint64_t questNetworkId, Shared::RPC::QuestAnnounceKind kind, const std::string &detail) {
        auto *net         = KCDC::Core::GetNetworkServer();
        auto *replication = Framework::CoreModules::GetReplication();
        if (net == nullptr || replication == nullptr) {
            return;
        }

        Shared::RPC::QuestAnnounced announced;
        std::optional<MafiaNet::PeerGuid> owner;
        MafiaNet::VirtualWorldId virtualWorld = MafiaNet::VIRTUAL_WORLD_GLOBAL;
        {
            Framework::Networking::Replication::ConstRef<Shared::Entities::QuestEntity> quest = replication->GetWorld().Read<Shared::Entities::QuestEntity>(questNetworkId);
            if (!quest) {
                return;
            }
            announced.questKey  = quest->questKey;
            announced.title     = quest->title;
            announced.questType = quest->questType;
            owner               = OwnerOf(&*quest);
            virtualWorld        = quest->GetVirtualWorld();
        }
        announced.detail = Bounded(detail);
        announced.kind   = static_cast<std::uint8_t>(kind);

        if (!announced.IsSane()) {
            return;
        }

        if (owner.has_value()) {
            net->SendRPC(announced, MafiaNet::ToGuid(*owner), MafiaNet::Priority::Medium, MafiaNet::Reliability::Reliable);
            return;
        }

        // Nobody owns it, so everyone in its world hears it. A player in
        // another world cannot see the quest and has nothing to be told.
        replication->GetWorld().ForEachRead<Shared::Entities::HumanEntity>([&](Framework::Networking::Replication::ConstRef<Shared::Entities::HumanEntity> &player) {
            if (player->GetVirtualWorld() == virtualWorld) {
                net->SendRPC(announced, MafiaNet::ToGuid(player->ownerGUID), MafiaNet::Priority::Medium, MafiaNet::Reliability::Reliable);
            }
        });
    }

    std::uint64_t Quests::Give(const std::string &questKey, const std::string &title, const std::string &description, Shared::Entities::QuestType questType, const std::vector<Shared::Entities::QuestObjective> &objectives, std::optional<MafiaNet::PeerGuid> owner,
        std::uint32_t virtualWorld) {
        if (!Shared::Entities::QuestEntity::IsSaneKey(questKey)) {
            Framework::Logging::GetLogger(kLogger)->warn("Refusing quest key \"{}\": a key is up to 64 letters, digits, underscores or dashes", questKey);
            return 0;
        }

        // Per owner, not per world: two players in one world each holding
        // "errand" is the ordinary case, and each client only ever receives
        // the copy addressed to it.
        if (Find(questKey, virtualWorld, owner) != 0) {
            Framework::Logging::GetLogger(kLogger)->warn("Refusing quest \"{}\": that recipient already has one under that key in world {}", questKey, virtualWorld);
            return 0;
        }

        auto *replication = Framework::CoreModules::GetReplication();
        if (replication == nullptr) {
            return 0;
        }

        Framework::Networking::Replication::Ref<Shared::Entities::QuestEntity> quest = replication->GetWorld().Create<Shared::Entities::QuestEntity>();
        if (!quest) {
            return 0;
        }

        // Before the entity replicates, so all of it rides the construction
        // snapshot rather than arriving a tick after an empty journal row.
        quest->questKey    = questKey;
        quest->title       = Bounded(title);
        quest->description = Bounded(description);
        quest->questType   = static_cast<std::uint8_t>(questType);
        quest->progress    = static_cast<std::uint8_t>(Shared::Entities::QuestProgress::Active);
        WriteObjectives(&*quest, objectives);

        // A quest is not anywhere, so range culling has nothing to measure.
        quest->streaming.alwaysVisible = true;
        if (owner.has_value()) {
            quest->streaming.targetGUID = *owner;
        }
        quest->SetVirtualWorld(virtualWorld);

        Framework::Logging::GetLogger(kLogger)->info("Gave quest {} (\"{}\") in world {} with {} objectives", quest.Id(), questKey, virtualWorld, quest->objectiveCount);
        return quest.Id();
    }

    void Quests::SetText(Shared::Entities::QuestEntity *quest, const std::string &title, const std::string &description) {
        if (quest == nullptr) {
            return;
        }

        quest->title       = Bounded(title);
        quest->description = Bounded(description);
    }

    void Quests::SetProgress(std::uint64_t questNetworkId, Shared::Entities::QuestProgress progress, bool announce) {
        auto *replication = Framework::CoreModules::GetReplication();
        if (replication == nullptr) {
            return;
        }
        {
            Framework::Networking::Replication::Ref<Shared::Entities::QuestEntity> quest = replication->GetWorld().Write<Shared::Entities::QuestEntity>(questNetworkId);
            if (!quest) {
                return;
            }

            // None would drop the quest out of the journal while leaving the entity
            // replicated, which reads to a player as the quest having silently
            // vanished. Removing one is destroying it.
            if (progress == Shared::Entities::QuestProgress::None) {
                Framework::Logging::GetLogger(kLogger)->warn("Refusing to move quest \"{}\" to None; destroy it instead", quest->questKey);
                return;
            }

            if (quest->progress == static_cast<std::uint8_t>(progress)) {
                return;
            }

            quest->progress = static_cast<std::uint8_t>(progress);
        }
        // With the quest let go: the toast walks the players.
        if (announce) {
            Announce(questNetworkId, progress == Shared::Entities::QuestProgress::Done ? Shared::RPC::QuestAnnounceKind::Completed : progress == Shared::Entities::QuestProgress::Failed ? Shared::RPC::QuestAnnounceKind::Failed : Shared::RPC::QuestAnnounceKind::Started);
        }
    }

    void Quests::SetObjective(std::uint64_t questNetworkId, std::size_t index, const Shared::Entities::QuestObjective &objective, bool announce) {
        auto *replication = Framework::CoreModules::GetReplication();
        if (replication == nullptr) {
            return;
        }
        std::string text;
        {
            Framework::Networking::Replication::Ref<Shared::Entities::QuestEntity> quest = replication->GetWorld().Write<Shared::Entities::QuestEntity>(questNetworkId);
            if (!quest || index >= quest->objectiveCount) {
                return;
            }

            quest->objectiveText[index]        = Bounded(objective.text);
            quest->objectiveProgress[index]    = static_cast<std::uint8_t>(objective.progress);
            quest->objectiveOptional[index]    = objective.optional;
            quest->objectiveHasPosition[index] = objective.hasPosition;
            quest->objectivePosition[index]    = objective.hasPosition ? objective.position : glm::vec3(0.0F);
            text                               = quest->objectiveText[index];
        }

        if (announce) {
            Announce(questNetworkId, objective.progress == Shared::Entities::QuestProgress::Done ? Shared::RPC::QuestAnnounceKind::ObjectiveCompleted : objective.progress == Shared::Entities::QuestProgress::Failed ? Shared::RPC::QuestAnnounceKind::ObjectiveFailed : Shared::RPC::QuestAnnounceKind::ObjectiveChanged, text);
        }
    }

    void Quests::SetObjectives(std::uint64_t questNetworkId, const std::vector<Shared::Entities::QuestObjective> &objectives, bool announce) {
        auto *replication = Framework::CoreModules::GetReplication();
        if (replication == nullptr) {
            return;
        }
        std::optional<std::string> line;
        {
            Framework::Networking::Replication::Ref<Shared::Entities::QuestEntity> quest = replication->GetWorld().Write<Shared::Entities::QuestEntity>(questNetworkId);
            if (!quest) {
                return;
            }

            WriteObjectives(&*quest, objectives);
            if (!announce) {
                return;
            }

            // The line worth saying out loud is the one still to do.
            for (std::size_t index = 0; index < quest->objectiveCount; ++index) {
                if (quest->objectiveProgress[index] == static_cast<std::uint8_t>(Shared::Entities::QuestProgress::Active) && !quest->objectiveText[index].empty()) {
                    line = quest->objectiveText[index];
                    break;
                }
            }
        }
        if (line.has_value()) {
            Announce(questNetworkId, Shared::RPC::QuestAnnounceKind::ObjectiveChanged, *line);
        }
    }

    std::size_t Quests::Track(std::uint64_t questNetworkId, bool tracked, std::optional<std::uint64_t> playerNetworkId) {
        auto *net         = KCDC::Core::GetNetworkServer();
        auto *replication = Framework::CoreModules::GetReplication();
        if (net == nullptr || replication == nullptr) {
            return 0;
        }
        Framework::Networking::Replication::World &world = replication->GetWorld();

        Shared::RPC::QuestTrackRequest request;
        std::optional<MafiaNet::PeerGuid> owner;
        MafiaNet::VirtualWorldId virtualWorld = MafiaNet::VIRTUAL_WORLD_GLOBAL;
        {
            Framework::Networking::Replication::ConstRef<Shared::Entities::QuestEntity> quest = world.Read<Shared::Entities::QuestEntity>(questNetworkId);
            if (!quest) {
                return 0;
            }
            request.questKey = quest->questKey;
            owner            = OwnerOf(&*quest);
            virtualWorld     = quest->GetVirtualWorld();
        }
        request.tracked = tracked;
        if (!request.IsSane()) {
            return 0;
        }

        // Only a client that has the quest can follow it: the owner of one
        // written for a single player, or anyone in the world of a shared one.
        const auto canSee = [&](const Shared::Entities::HumanEntity &player) {
            return owner.has_value() ? player.ownerGUID == *owner : player.GetVirtualWorld() == virtualWorld;
        };

        if (playerNetworkId.has_value()) {
            Framework::Networking::Replication::ConstRef<Shared::Entities::HumanEntity> player = world.Read<Shared::Entities::HumanEntity>(*playerNetworkId);
            if (!player || !canSee(*player)) {
                return 0;
            }

            net->SendRPC(request, MafiaNet::ToGuid(player->ownerGUID), MafiaNet::Priority::Medium, MafiaNet::Reliability::ReliableOrdered);
            return 1;
        }

        std::size_t told = 0;
        world.ForEachRead<Shared::Entities::HumanEntity>([&](Framework::Networking::Replication::ConstRef<Shared::Entities::HumanEntity> &player) {
            if (canSee(*player)) {
                net->SendRPC(request, MafiaNet::ToGuid(player->ownerGUID), MafiaNet::Priority::Medium, MafiaNet::Reliability::ReliableOrdered);
                ++told;
            }
        });
        return told;
    }

    void Quests::Remove(Shared::Entities::QuestEntity *quest) {
        if (quest == nullptr) {
            return;
        }

        if (auto *replication = Framework::CoreModules::GetReplication()) {
            Framework::Logging::GetLogger(kLogger)->info("Removed quest {} (\"{}\")", quest->GetNetworkID(), quest->questKey);
            // Allowed with the quest's own handle held: it goes once the handle is let go.
            replication->GetWorld().Destroy(quest->GetNetworkID());
        }
    }

    std::size_t Quests::RemoveAll(std::optional<MafiaNet::VirtualWorldId> virtualWorld) {
        const std::vector<std::uint64_t> quests = Collect(virtualWorld);
        auto *replication                       = Framework::CoreModules::GetReplication();
        for (const std::uint64_t questNetworkId : quests) {
            if (Framework::Networking::Replication::Ref<Shared::Entities::QuestEntity> quest = replication->GetWorld().Write<Shared::Entities::QuestEntity>(questNetworkId)) {
                Remove(&*quest);
            }
        }
        return quests.size();
    }
} // namespace KCDC::Features::Quest
