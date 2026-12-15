#include "vfx_verbs.h"

#include "features/vfx/vfx_scripting.h"

#include "shared/entity_filter.h"
#include "shared/features/player/player_entity.h"
#include "shared/features/vfx/vfx_rpc.h"
#include "shared/pose_math.h"

#include <algorithm>
#include <cmath>
#include <core_modules.h>
#include <logging/logger.h>
#include <networking/network_peer.h>
#include <networking/replication/replication_manager.h>
#include <networking/replication/world.h>

namespace KCDC::Features::Vfx {
    namespace {
        constexpr const char *kLogger = "Vfx";

        /** Sends one burst to every player who could see it happen. */
        std::size_t Relay(Shared::RPC::VfxBurst &burst, const glm::vec3 &anchor, MafiaNet::VirtualWorldId virtualWorld, float radius) {
            auto *replication = Framework::CoreModules::GetReplication();
            auto *net         = Framework::CoreModules::GetNetworkPeer();
            if (replication == nullptr || net == nullptr) {
                return 0;
            }

            const float radiusSquared = radius * radius;
            std::size_t recipients    = 0;
            replication->GetWorld().ForEachRead<Shared::Entities::HumanEntity>([&](Framework::Networking::Replication::ConstRef<Shared::Entities::HumanEntity> &viewer) {
                if (viewer->GetVirtualWorld() != virtualWorld || !viewer->transformReady) {
                    return;
                }

                const glm::vec3 separation = viewer->position - anchor;
                if (glm::dot(separation, separation) > radiusSquared) {
                    return;
                }

                // Reliable but unordered: it has to arrive, but it stands for
                // nothing else, so nothing need hold it back.
                net->SendRPC(burst, MafiaNet::ToGuid(viewer->ownerGUID), MafiaNet::Priority::Medium, MafiaNet::Reliability::Reliable);
                ++recipients;
            });
            return recipients;
        }
    } // namespace

    float Effects::BurstRadiusFor(const Shared::Game::VfxEffectEntry &effect) {
        return std::clamp(effect.viewDistance, kMinBurstRadius, kMaxBurstRadius);
    }

    std::vector<std::uint64_t> Effects::Collect(std::optional<MafiaNet::VirtualWorldId> virtualWorld) {
        std::vector<std::uint64_t> effects;
        if (auto *replication = Framework::CoreModules::GetReplication()) {
            replication->GetWorld().ForEachRead<Shared::Entities::VfxEntity>([&](Framework::Networking::Replication::ConstRef<Shared::Entities::VfxEntity> &effect) {
                if (Shared::Entities::InWorld(&*effect, virtualWorld)) {
                    effects.push_back(effect.Id());
                }
            });
        }
        return effects;
    }

    std::uint64_t Effects::Spawn(const Shared::Game::VfxEffectRef &effectRef, const glm::vec3 &position, const glm::quat &rotation, const Shared::Game::VfxTuning &tuning, std::uint32_t virtualWorld) {
        const std::optional<Shared::Game::VfxEffectEntry> entry = effectRef.Entry();
        if (!entry || !Shared::Game::IsFinite(position) || !Shared::Game::IsUsableRotation(rotation) || !tuning.IsSane()) {
            return 0;
        }

        auto *replication = Framework::CoreModules::GetReplication();
        if (replication == nullptr) {
            return 0;
        }

        std::uint64_t networkId = 0;
        {
            Framework::Networking::Replication::Ref<Shared::Entities::VfxEntity> effect = replication->GetWorld().Create<Shared::Entities::VfxEntity>();
            if (!effect) {
                return 0;
            }

            // All of it before the entity replicates, so it rides the construction
            // snapshot rather than arriving a tick after the emitter was built from
            // the defaults -- which for an effect is a visible pop.
            effect->effect          = effectRef;
            effect->tuning          = tuning;
            effect->position        = position;
            effect->rotation        = glm::normalize(rotation);
            effect->streaming.range = Shared::Entities::VfxEntity::StreamRangeFor(*entry);
            effect->SetVirtualWorld(virtualWorld);
            networkId = effect.Id();
        }

        Framework::Logging::GetLogger(kLogger)->info("Spawned effect {} (\"{}\") in world {} at {:.2f}, {:.2f}, {:.2f}", networkId, entry->name, virtualWorld, position.x, position.y, position.z);

        // Raised with the effect let go: a handler runs before this returns on the script thread.
        Scripting::Events::VfxSpawned(networkId);
        // A spawn handler may immediately destroy the entity.
        return replication->GetWorld().Is<Shared::Entities::VfxEntity>(networkId) ? networkId : 0;
    }

    void Effects::SetTuning(Shared::Entities::VfxEntity *effect, const Shared::Game::VfxTuning &tuning) {
        if (effect == nullptr || !tuning.IsSane() || effect->tuning == tuning) {
            return;
        }
        effect->tuning = tuning;
    }

    void Effects::Destroy(std::uint64_t effectNetworkId) {
        auto *replication = Framework::CoreModules::GetReplication();
        if (replication == nullptr || !replication->GetWorld().Is<Shared::Entities::VfxEntity>(effectNetworkId)) {
            return;
        }

        // While the entity is still here, so a handler can read it.
        Scripting::Events::VfxDestroyed(effectNetworkId);
        replication->GetWorld().Destroy(effectNetworkId);
    }

    std::size_t Effects::DestroyAll(std::optional<MafiaNet::VirtualWorldId> virtualWorld) {
        const std::vector<std::uint64_t> doomed = Collect(virtualWorld);
        for (const std::uint64_t effectNetworkId : doomed) {
            Destroy(effectNetworkId);
        }
        return doomed.size();
    }

    std::size_t Effects::Burst(const Shared::Game::VfxEffectRef &effectRef, const glm::vec3 &position, const glm::quat &rotation, const Shared::Game::VfxTuning &tuning, std::uint32_t durationMs, MafiaNet::VirtualWorldId virtualWorld) {
        const std::optional<Shared::Game::VfxEffectEntry> entry = effectRef.Entry();
        if (!entry) {
            return 0;
        }

        Shared::RPC::VfxBurst burst;
        burst.effect      = effectRef;
        burst.position    = position;
        burst.rotation    = Shared::Game::IsUsableRotation(rotation) ? glm::normalize(rotation) : glm::quat(1.0F, 0.0F, 0.0F, 0.0F);
        burst.tuning      = tuning;
        burst.durationMs  = durationMs;
        if (!burst.IsSane()) {
            return 0;
        }

        return Relay(burst, position, virtualWorld, BurstRadiusFor(*entry));
    }

    std::size_t Effects::BurstOnEntity(const Shared::Game::VfxEffectRef &effectRef, std::uint64_t subjectNetworkId, const glm::vec3 &offset, const glm::quat &rotation, const Shared::Game::VfxTuning &tuning, std::uint32_t durationMs) {
        const std::optional<Shared::Game::VfxEffectEntry> entry = effectRef.Entry();
        auto *replication                                       = Framework::CoreModules::GetReplication();
        if (!entry || replication == nullptr) {
            return 0;
        }

        // Where it is and which world it is in, read and let go before the players are walked.
        glm::vec3 anchor {0.0F};
        MafiaNet::VirtualWorldId virtualWorld = MafiaNet::VIRTUAL_WORLD_GLOBAL;
        {
            Framework::Networking::Replication::ConstRef<Framework::Networking::Replication::NetworkEntity> subject = replication->GetWorld().Read<Framework::Networking::Replication::NetworkEntity>(subjectNetworkId);
            if (!subject) {
                return 0;
            }
            anchor       = subject->position;
            virtualWorld = subject->GetVirtualWorld();
        }

        Shared::RPC::VfxBurst burst;
        burst.effect          = effectRef;
        burst.attachNetworkId = subjectNetworkId;
        burst.position        = offset;
        burst.rotation        = Shared::Game::IsUsableRotation(rotation) ? glm::normalize(rotation) : glm::quat(1.0F, 0.0F, 0.0F, 0.0F);
        burst.tuning          = tuning;
        burst.durationMs      = durationMs;
        if (!burst.IsSane()) {
            return 0;
        }

        return Relay(burst, anchor, virtualWorld, BurstRadiusFor(*entry));
    }
} // namespace KCDC::Features::Vfx
