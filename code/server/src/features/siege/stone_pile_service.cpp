#include "stone_pile_service.h"

#include "core/server_clock.h"
#include "core/tick_rpc.h"
#include "features/player/player_roster.h"
#include "features/siege/siege_common.h"
#include "features/siege/stone_pile_scripting.h"

#include "shared/features/player/player_entity.h"
#include "shared/pose_math.h"

#include <core_modules.h>
#include <logging/logger.h>
#include <networking/network_peer.h>
#include <networking/replication/replication_manager.h>
#include <networking/replication/world.h>

namespace KCDC::Features::Siege {
    namespace {
        constexpr const char *kLogger = "StonePile";

        /**
         * A stone's report is taken this long after its grab: the grab and
         * the throw run about six seconds, and a stone rolls down a slope for
         * a while after it lands.
         */
        constexpr std::uint64_t kReportWindowMs = 15000;

        /** How far from its pile a stone may come down, in metres: heaved over a wall, it drops and rolls. */
        constexpr float kReportReach = 30.0F;

        /** How far from where its thrower stood at the grab a stone may come down, in metres: the same heave and roll, measured from the hand. */
        constexpr float kThrowReach = 30.0F;

        /** The least time between two grabs by one player: the grab and the throw run about six seconds, so a faster one is forged. */
        constexpr std::uint64_t kGrabIntervalMs = 2000;

        /** Who is told of a grab, and of an impact: anyone near enough to see it. */
        constexpr float kRelayRadius = Shared::Entities::StonePileEntity::kStreamRange;
    } // namespace

    StonePileService &StonePileService::Get() {
        static StonePileService instance;
        return instance;
    }

    void StonePileService::Install() {
        KCDC::Core::RegisterTickRPC<Shared::RPC::StonePileUse>([this](const Shared::RPC::StonePileUse &use, Framework::Networking::Sender sender) {
            OnUse(use, sender);
        });
        KCDC::Core::RegisterTickRPC<Shared::RPC::StoneImpactReport>([this](const Shared::RPC::StoneImpactReport &report, Framework::Networking::Sender sender) {
            OnImpactReport(report, sender);
        });
    }

    void StonePileService::OnPlayerDisconnect(std::uint64_t playerNetworkId) {
        _pending.erase(playerNetworkId);
    }

    void StonePileService::PruneExpired(std::uint64_t now) {
        std::erase_if(_pending, [now](const auto &pending) {
            return now - pending.second.grabbedAtMs > kReportWindowMs;
        });
    }

    std::uint64_t StonePileService::Spawn(const glm::vec3 &position, const glm::quat &rotation, MafiaNet::VirtualWorldId virtualWorld) {
        if (!Shared::Game::IsFinite(position) || !Shared::Game::IsUsableRotation(rotation)) {
            return 0;
        }
        if (Framework::CoreModules::GetReplication() == nullptr) {
            Framework::Logging::GetLogger(kLogger)->error("Could not create a stone pile; is '{}' registered?", Shared::Entities::StonePileEntity::kTypeName);
            return 0;
        }
        std::uint64_t pileNetworkId = 0;
        {
            Framework::Networking::Replication::Ref<Shared::Entities::StonePileEntity> pile = KCDC::Core::EntityWorld().Create<Shared::Entities::StonePileEntity>();
            if (!pile) {
                Framework::Logging::GetLogger(kLogger)->error("Could not create a stone pile; is '{}' registered?", Shared::Entities::StonePileEntity::kTypeName);
                return 0;
            }
            pile->position        = position;
            pile->rotation        = glm::normalize(rotation);
            pile->streaming.range = Shared::Entities::StonePileEntity::kStreamRange;
            pile->SetVirtualWorld(virtualWorld);
            pileNetworkId = pile.Id();
        }

        Framework::Logging::GetLogger(kLogger)->info("Spawned stone pile {} in world {} at {:.2f}, {:.2f}, {:.2f}", pileNetworkId, virtualWorld, position.x, position.y, position.z);
        Scripting::Events::StonePileSpawned(pileNetworkId);
        return pileNetworkId;
    }

    void StonePileService::Destroy(std::uint64_t pileNetworkId) {
        if (Framework::CoreModules::GetReplication() == nullptr || Find(pileNetworkId) == 0) {
            return;
        }
        Scripting::Events::StonePileDestroyed(pileNetworkId);
        // A stone already thrown still lands; only the grabs that have not are dropped.
        std::erase_if(_pending, [pileNetworkId](const auto &pending) {
            return pending.second.pileNetworkId == pileNetworkId;
        });
        KCDC::Core::EntityWorld().Destroy(pileNetworkId);
    }

    std::size_t StonePileService::DestroyAll(std::optional<MafiaNet::VirtualWorldId> virtualWorld) {
        const std::vector<std::uint64_t> doomed = Collect(virtualWorld);
        for (const std::uint64_t pileNetworkId : doomed) {
            Destroy(pileNetworkId);
        }
        return doomed.size();
    }

    std::vector<std::uint64_t> StonePileService::Collect(std::optional<MafiaNet::VirtualWorldId> virtualWorld) {
        return CollectSiegeEntities<Shared::Entities::StonePileEntity>(virtualWorld);
    }

    std::uint64_t StonePileService::Find(std::uint64_t networkId) {
        return FindSiegeEntity<Shared::Entities::StonePileEntity>(networkId);
    }

    template <typename Message>
    void StonePileService::Relay(Message message, MafiaNet::VirtualWorldId virtualWorld, const glm::vec3 &point, float radius, std::uint64_t exceptNetworkId) {
        auto *replication = Framework::CoreModules::GetReplication();
        auto *net         = KCDC::Core::GetNetworkServer();
        if (replication == nullptr || net == nullptr) {
            return;
        }
        replication->GetWorld().ForEachRead<Shared::Entities::HumanEntity>([&](Framework::Networking::Replication::ConstRef<Shared::Entities::HumanEntity> &viewer) {
            if (viewer.Id() == exceptNetworkId || viewer->GetVirtualWorld() != virtualWorld || !viewer->transformReady || glm::distance(viewer->position, point) > radius) {
                return;
            }
            net->SendRPC(message, MafiaNet::ToGuid(viewer->ownerGUID), MafiaNet::Priority::High, MafiaNet::Reliability::Reliable);
        });
    }

    void StonePileService::OnUse(const Shared::RPC::StonePileUse &use, const Framework::Networking::Sender &sender) {
        if (!use.IsSane()) {
            return;
        }
        const std::uint64_t playerNetworkId = sender.Avatar();
        Shared::RPC::StonePileUsed used;
        used.playerNetworkId = playerNetworkId;
        used.action          = use.action;

        // Decided with the player and the pile held; relayed and announced once both are let go.
        MafiaNet::VirtualWorldId virtualWorld = MafiaNet::VIRTUAL_WORLD_GLOBAL;
        glm::vec3 pilePosition {0.0F};
        bool grabbedNow   = false;
        std::int32_t left = 0;
        {
            auto [player, pile] = KCDC::Core::EntityWorld().Write<Shared::Entities::HumanEntity, Shared::Entities::StonePileEntity>(playerNetworkId, use.pileNetworkId);
            if (!player || !pile || player->GetVirtualWorld() != pile->GetVirtualWorld()) {
                return;
            }
            used.pileNetworkId = pile.Id();
            virtualWorld       = pile->GetVirtualWorld();
            pilePosition       = pile->position;

            const std::uint64_t now = KCDC::ServerClock::NowMs();
            const auto pending      = _pending.find(playerNetworkId);

            // Only the end of a grab this player made at this pile, or of one
            // made where they could have: anything else ends nothing.
            if (use.action == Shared::RPC::StonePileAction::Leave) {
                const bool grabbed = pending != _pending.end() && pending->second.pileNetworkId == pile.Id() && !pending->second.left;
                if (!grabbed && !(player->transformReady && glm::distance(player->position, pile->position) <= Shared::Entities::StonePileEntity::kGrabReach)) {
                    return;
                }
                if (grabbed) {
                    pending->second.left = true;
                }
            }
            // The throw of the stone this player's grab put in their hands, and
            // nothing else. The impact window runs from the throw.
            else if (use.action == Shared::RPC::StonePileAction::Throw) {
                if (pending == _pending.end() || pending->second.pileNetworkId != pile.Id() || pending->second.left || pending->second.thrown) {
                    return;
                }
                pending->second.thrown      = true;
                pending->second.grabbedAtMs = now;
            }
            else {
                if (pending != _pending.end() && now - pending->second.grabbedAtMs < kGrabIntervalMs) {
                    return;
                }

                // The game offers the grab only while the pile shows a stone, which it
                // does only while this count allows; a grab from afar or from an
                // empty pile is a stale or forged one.
                if (!pile->usable || !pile->HasStones() || !player->transformReady || glm::distance(player->position, pile->position) > Shared::Entities::StonePileEntity::kGrabReach) {
                    return;
                }
                if (pile->stones > 0) {
                    --pile->stones;
                }
                // Cheap here: grabs are rare, and this is what keeps unreported throws from piling up.
                PruneExpired(now);
                _pending[playerNetworkId] = PendingThrow {pile.Id(), now, player->position};
                grabbedNow                = true;
                left                      = pile->stones;
            }
        }

        Relay(used, virtualWorld, pilePosition, kRelayRadius, playerNetworkId);
        if (grabbedNow) {
            Framework::Logging::GetLogger(kLogger)->info("Player {} threw a stone from pile {}, {} left", playerNetworkId, used.pileNetworkId, left);
            Scripting::Events::StonePileThrow(playerNetworkId, used.pileNetworkId);
        }
    }

    void StonePileService::OnImpactReport(const Shared::RPC::StoneImpactReport &report, const Framework::Networking::Sender &sender) {
        if (!report.IsSane()) {
            return;
        }
        // Only the thrower's id is wanted: the player itself is never taken.
        const std::uint64_t playerNetworkId = Player::Players::Find(sender.Avatar());
        if (playerNetworkId == 0) {
            return;
        }
        const auto pending = _pending.find(playerNetworkId);
        if (pending == _pending.end() || pending->second.pileNetworkId != report.pileNetworkId || pending->second.reported || KCDC::ServerClock::NowMs() - pending->second.grabbedAtMs > kReportWindowMs) {
            return;
        }
        // One report per grab, whatever it says. The entry itself stays for
        // the grab's leave and its interval, and goes with its window.
        pending->second.reported = true;

        Shared::RPC::StoneImpact impact;
        impact.attackerNetworkId              = playerNetworkId;
        impact.point                          = report.point;
        MafiaNet::VirtualWorldId virtualWorld = MafiaNet::VIRTUAL_WORLD_GLOBAL;
        {
            Framework::Networking::Replication::ConstRef<Shared::Entities::StonePileEntity> pile = KCDC::Core::EntityWorld().Read<Shared::Entities::StonePileEntity>(report.pileNetworkId);
            if (!pile || glm::distance(pile->position, report.point) > kReportReach || glm::distance(pending->second.grabbedFrom, report.point) > kThrowReach) {
                return;
            }
            impact.damage       = pile->damage;
            impact.damageRadius = pile->damageRadius;
            virtualWorld        = pile->GetVirtualWorld();
        }

        // Never the thrower: the stone leaves their hands forward and away.
        Relay(impact, virtualWorld, report.point, kRelayRadius, playerNetworkId);

        HarmNpcsInBlast(virtualWorld, report.point, impact.damage, impact.damageRadius, playerNetworkId);

        Framework::Logging::GetLogger(kLogger)->info("A stone from pile {} came down at {:.1f}, {:.1f}, {:.1f}, as player {} saw it", report.pileNetworkId, report.point.x, report.point.y, report.point.z, playerNetworkId);
        Scripting::Events::StoneImpact(report.pileNetworkId, playerNetworkId, report.point);
    }
} // namespace KCDC::Features::Siege
