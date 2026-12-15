#include "siege_ladder_service.h"

#include "core/server_clock.h"
#include "core/tick_rpc.h"
#include "features/animation/animation_verbs.h"
#include "features/player/player_roster.h"
#include "features/siege/siege_ladder_scripting.h"

#include "shared/features/player/player_entity.h"
#include "shared/pose_math.h"

#include <core_modules.h>
#include <logging/logger.h>
#include <networking/network_peer.h>
#include <networking/replication/replication_manager.h>
#include <networking/replication/world.h>

#include <cmath>

namespace KCDC::Features::Siege {
    namespace {
        constexpr const char *kLogger = "SiegeLadder";

        /** How far above or below the end a player may stand and still reach it, in metres. */
        constexpr float kReachHeight = 2.5F;

        bool Reaches(const Shared::Entities::HumanEntity &player, const glm::vec3 &point, float reach) {
            return player.transformReady && glm::length(glm::vec2(player.position - point)) <= reach && std::abs(player.position.z - point.z) <= kReachHeight;
        }

        Shared::Game::AnimationPlayback Fragment(const char *fragment, const char *tags) {
            Shared::Game::AnimationPlayback playback;
            playback.fragment         = fragment;
            playback.tags             = tags;
            playback.lockMovement     = true;
            playback.endsWithFragment = true;
            return playback;
        }
    } // namespace

    SiegeLadderService &SiegeLadderService::Get() {
        static SiegeLadderService instance;
        return instance;
    }

    void SiegeLadderService::Install() {
        KCDC::Core::RegisterTickRPC<Shared::RPC::SiegeLadderUse>([this](const Shared::RPC::SiegeLadderUse &use, Framework::Networking::Sender sender) {
            OnUse(use, sender);
        });
    }

    std::uint64_t SiegeLadderService::Spawn(std::size_t assetIndex, const glm::vec3 &position, const glm::quat &rotation, MafiaNet::VirtualWorldId virtualWorld) {
        const Shared::Game::SiegeLadderAsset *asset = Shared::Game::SiegeLadderAssetAt(assetIndex);
        if (asset == nullptr || !Shared::Game::IsFinite(position) || !Shared::Game::IsUsableRotation(rotation)) {
            return 0;
        }
        if (Framework::CoreModules::GetReplication() == nullptr) {
            Framework::Logging::GetLogger(kLogger)->error("Could not create a siege ladder; is '{}' registered?", Shared::Entities::SiegeLadderEntity::kTypeName);
            return 0;
        }
        std::uint64_t ladderNetworkId = 0;
        {
            Framework::Networking::Replication::Ref<Shared::Entities::SiegeLadderEntity> ladder = KCDC::Core::EntityWorld().Create<Shared::Entities::SiegeLadderEntity>();
            if (!ladder) {
                Framework::Logging::GetLogger(kLogger)->error("Could not create a siege ladder; is '{}' registered?", Shared::Entities::SiegeLadderEntity::kTypeName);
                return 0;
            }

            // All of it before the entity replicates, so it rides the construction snapshot.
            ladder->assetIndex      = static_cast<std::uint8_t>(assetIndex);
            ladder->position        = position;
            ladder->rotation        = glm::normalize(rotation);
            ladder->streaming.range = Shared::Entities::SiegeLadderEntity::kStreamRange;
            ladder->SetVirtualWorld(virtualWorld);
            ladderNetworkId = ladder.Id();
        }

        Framework::Logging::GetLogger(kLogger)->info("Spawned {} ladder {} in world {} at {:.2f}, {:.2f}, {:.2f}", asset->name, ladderNetworkId, virtualWorld, position.x, position.y, position.z);
        Scripting::Events::SiegeLadderSpawned(ladderNetworkId);
        return ladderNetworkId;
    }

    void SiegeLadderService::Destroy(std::uint64_t ladderNetworkId) {
        if (Framework::CoreModules::GetReplication() == nullptr || Find(ladderNetworkId) == 0) {
            return;
        }
        // While the entity is still here, so a handler can read it.
        Scripting::Events::SiegeLadderDestroyed(ladderNetworkId);
        KCDC::Core::EntityWorld().Destroy(ladderNetworkId);
    }

    std::size_t SiegeLadderService::DestroyAll(std::optional<MafiaNet::VirtualWorldId> virtualWorld) {
        const std::vector<std::uint64_t> doomed = Collect(virtualWorld);
        for (const std::uint64_t ladderNetworkId : doomed) {
            Destroy(ladderNetworkId);
        }
        return doomed.size();
    }

    std::vector<std::uint64_t> SiegeLadderService::Collect(std::optional<MafiaNet::VirtualWorldId> virtualWorld) {
        return CollectSiegeEntities<Shared::Entities::SiegeLadderEntity>(virtualWorld);
    }

    std::uint64_t SiegeLadderService::Find(std::uint64_t networkId) {
        return FindSiegeEntity<Shared::Entities::SiegeLadderEntity>(networkId);
    }

    SiegeResult SiegeLadderService::Push(std::uint64_t ladderNetworkId, std::uint64_t pusherNetworkId) {
        const char *pushTags = nullptr;
        {
            Framework::Networking::Replication::Ref<Shared::Entities::SiegeLadderEntity> ladder = KCDC::Core::EntityWorld().Write<Shared::Entities::SiegeLadderEntity>(ladderNetworkId);
            if (!ladder) {
                return SiegeResult {false, "is no longer on the server", 0.0F};
            }
            if (ladder->state != Shared::Entities::SiegeLadderState::Standing) {
                return SiegeResult {false, "is not standing against a wall", 0.0F};
            }
            ladder->state           = Shared::Entities::SiegeLadderState::Pushed;
            ladder->stepStartMs     = KCDC::ServerClock::NowMs();
            ladder->pusherNetworkId = pusherNetworkId;
            pushTags                = ladder->Asset().pushTags;
        }
        // The ladder is let go first: the pusher is another entity.
        if (Framework::Networking::Replication::Ref<Shared::Entities::HumanEntity> pusher = KCDC::Core::EntityWorld().Write<Shared::Entities::HumanEntity>(Player::Players::Find(pusherNetworkId))) {
            Animation::Animations::Play(&*pusher, Fragment("GuardHlbrdPushAway_Player", pushTags));
        }
        Framework::Logging::GetLogger(kLogger)->info("Ladder {} pushed by player {}", ladderNetworkId, pusherNetworkId);
        return SiegeResult {true, "", static_cast<float>(Shared::Entities::SiegeLadderEntity::kPushLandMs) / 1000.0F};
    }

    SiegeResult SiegeLadderService::Raise(std::uint64_t ladderNetworkId, std::uint64_t raiserNetworkId) {
        {
            Framework::Networking::Replication::Ref<Shared::Entities::SiegeLadderEntity> ladder = KCDC::Core::EntityWorld().Write<Shared::Entities::SiegeLadderEntity>(ladderNetworkId);
            if (!ladder) {
                return SiegeResult {false, "is no longer on the server", 0.0F};
            }
            if (ladder->state == Shared::Entities::SiegeLadderState::Broken) {
                return SiegeResult {false, "is broken", 0.0F};
            }
            if (ladder->state != Shared::Entities::SiegeLadderState::Down) {
                return SiegeResult {false, "is not lying on the ground", 0.0F};
            }
            ladder->state       = Shared::Entities::SiegeLadderState::Raising;
            ladder->stepStartMs = KCDC::ServerClock::NowMs();
        }
        if (Framework::Networking::Replication::Ref<Shared::Entities::HumanEntity> raiser = KCDC::Core::EntityWorld().Write<Shared::Entities::HumanEntity>(Player::Players::Find(raiserNetworkId))) {
            Animation::Animations::Play(&*raiser, Fragment("LayLadder", "layFromIdle"));
        }
        Framework::Logging::GetLogger(kLogger)->info("Ladder {} raised by player {}", ladderNetworkId, raiserNetworkId);
        return SiegeResult {true, "", static_cast<float>(Shared::Entities::SiegeLadderEntity::kRaiseMs) / 1000.0F};
    }

    void SiegeLadderService::Break(Shared::Entities::SiegeLadderEntity &ladder) {
        ladder.state           = Shared::Entities::SiegeLadderState::Broken;
        ladder.stepStartMs     = 0;
        ladder.pusherNetworkId = 0;
        Framework::Logging::GetLogger(kLogger)->info("Ladder {} is broken", ladder.GetNetworkID());
    }

    void SiegeLadderService::Repair(Shared::Entities::SiegeLadderEntity &ladder) {
        ladder.state           = Shared::Entities::SiegeLadderState::Standing;
        ladder.stepStartMs     = 0;
        ladder.pusherNetworkId = 0;
        Framework::Logging::GetLogger(kLogger)->info("Ladder {} is repaired", ladder.GetNetworkID());
    }

    void SiegeLadderService::OnUse(const Shared::RPC::SiegeLadderUse &use, const Framework::Networking::Sender &sender) {
        if (!use.IsSane()) {
            return;
        }
        const std::uint64_t playerNetworkId = sender.Avatar();
        const bool push                     = use.action == Shared::RPC::SiegeLadderAction::Push;
        std::uint64_t ladderNetworkId       = 0;
        {
            auto [player, ladder] = KCDC::Core::EntityWorld().Read<Shared::Entities::HumanEntity, Shared::Entities::SiegeLadderEntity>(playerNetworkId, use.ladderNetworkId);
            if (!player || !ladder || !ladder->usable || player->GetVirtualWorld() != ladder->GetVirtualWorld()) {
                return;
            }

            // A push is done from the walk at the ladder's top, a raise from
            // beside its foot; a request from anywhere else is somebody's stale
            // prompt.
            if (push ? !Reaches(*player, ladder->PushFrom(), Shared::Entities::SiegeLadderEntity::kPushReach) : !Reaches(*player, ladder->position, Shared::Entities::SiegeLadderEntity::kRaiseReach)) {
                return;
            }
            if (push ? ladder->state != Shared::Entities::SiegeLadderState::Standing : ladder->state != Shared::Entities::SiegeLadderState::Down) {
                return;
            }
            ladderNetworkId = ladder.Id();
        }

        // Asked with nothing held: the handlers run before this returns.
        if (!Scripting::Events::SiegeLadderUse(playerNetworkId, ladderNetworkId, push ? "push" : "raise")) {
            return;
        }
        // A handler may have moved, pushed or destroyed it; Push and Raise take it again.
        if (push) {
            Push(ladderNetworkId, playerNetworkId);
        }
        else {
            Raise(ladderNetworkId, playerNetworkId);
        }
    }

    void SiegeLadderService::Settle(Shared::Entities::SiegeLadderEntity &ladder) {
        const std::uint64_t ladderNetworkId = ladder.GetNetworkID();
        if (ladder.state == Shared::Entities::SiegeLadderState::Pushed) {
            ladder.state       = Shared::Entities::SiegeLadderState::Down;
            ladder.stepStartMs = 0;
            Scripting::Events::SiegeLadderFell(ladderNetworkId, ladder.pusherNetworkId);
        }
        else if (ladder.state == Shared::Entities::SiegeLadderState::Raising) {
            ladder.state       = Shared::Entities::SiegeLadderState::Standing;
            ladder.stepStartMs = 0;
            Scripting::Events::SiegeLadderRaised(ladderNetworkId);
        }
    }

    void SiegeLadderService::Update() {
        if (Framework::CoreModules::GetReplication() == nullptr) {
            return;
        }
        Framework::Networking::Replication::World &world = KCDC::Core::EntityWorld();
        const std::uint64_t now                          = KCDC::ServerClock::NowMs();
        // Collected first: a handler of the events this raises may destroy a ladder.
        _due.clear();
        world.ForEachRead<Shared::Entities::SiegeLadderEntity>([this, now](Framework::Networking::Replication::ConstRef<Shared::Entities::SiegeLadderEntity> &ladder) {
            const std::uint32_t duration = ladder->StepDurationMs();
            if (duration != 0 && ladder->stepStartMs != 0 && now >= ladder->stepStartMs && now - ladder->stepStartMs >= duration) {
                _due.push_back(ladder.Id());
            }
        });
        for (const std::uint64_t networkId : _due) {
            // On the tick: the events Settle raises are queued, so they may be raised with the ladder held.
            if (Framework::Networking::Replication::Ref<Shared::Entities::SiegeLadderEntity> ladder = world.Write<Shared::Entities::SiegeLadderEntity>(networkId)) {
                Settle(*ladder);
            }
        }
    }
} // namespace KCDC::Features::Siege
