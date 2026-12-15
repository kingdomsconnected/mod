#include "horse_service.h"

#include "features/horse/horse_scripting.h"
#include "features/horse/horse_verbs.h"
#include "features/player/player_roster.h"

#include "shared/features/horse/horse_damage.h"
#include "shared/features/horse/horse_entity.h"
#include "shared/features/horse/horse_gear.h"
#include "shared/features/horse/horse_mount.h"
#include "shared/features/horse/horse_stats.h"
#include "shared/features/player/player_entity.h"

#include "core/tick_rpc.h"

#include <core_modules.h>
#include <logging/logger.h>
#include <networking/network_peer.h>
#include <networking/replication/replication_manager.h>
#include <networking/replication/world.h>
#include <networking/sender.h>

#include <glm/glm.hpp>

#include <cmath>
#include <cstdint>

namespace KCDC::Features::Horse {
    namespace {
        constexpr const char *kLogger = "Horse";

        // Matches the client's own comparison: two peers can differ in the last
        // bit and trade reports forever over a difference nothing can see.
        constexpr float kCapacityEpsilon = 0.01F;

        // How far from a horse a claimed hit may come from. A bow's reach with
        // room to spare: past it the claim is not about the horse this server
        // has, whatever the attacker's copy says.
        constexpr float kMaxHitDistance = 250.0F;
    } // namespace

    void HorseService::Install() {
        if (KCDC::Core::GetNetworkServer() == nullptr) {
            return;
        }

        // Only the simulator's copy counts: it is the one whose soul runs the horse's stats, and the one dressed longest. Any other copy may be one that has just streamed in and not yet put the saddle on, whose bare-animal answer would overwrite the saddlebags'.
        KCDC::Core::RegisterTickRPC<Shared::RPC::HorseStats>([](const Shared::RPC::HorseStats &msg, Framework::Networking::Sender sender) {
            Framework::Networking::Replication::Ref<Shared::Entities::HorseEntity> horse = KCDC::Core::EntityWorld().Write<Shared::Entities::HorseEntity>(msg.horseNetworkId);
            if (!horse || horse->ownerGUID != sender.Guid() || !std::isfinite(msg.inventoryCapacity) || msg.inventoryCapacity < 0.0F) {
                return;
            }

            if (std::fabs(horse->inventoryCapacity - msg.inventoryCapacity) < kCapacityEpsilon) {
                return;
            }

            horse->inventoryCapacity = msg.inventoryCapacity;
            Framework::Logging::GetLogger(kLogger)->info("Horse {} carries {:.2f}", horse->GetNetworkID(), horse->inventoryCapacity);

            // Deliberately not forced back to the owner. It has nothing to
            // learn here: the owner is the peer that read this capacity off
            // the animal's own soul in the first place.
        });

        KCDC::Core::RegisterTickRPC<Shared::RPC::HorseMount>([](const Shared::RPC::HorseMount &msg, Framework::Networking::Sender sender) {
            const std::uint64_t riderNetworkId = sender.Avatar();
            if (riderNetworkId == 0 || !KCDC::Core::EntityWorld().Is<Shared::Entities::HumanEntity>(riderNetworkId) || !KCDC::Core::EntityWorld().Is<Shared::Entities::HorseEntity>(msg.horseNetworkId)) {
                return;
            }

            if (msg.mounted) {
                // Stepping straight from one saddle to another: the client
                // reports both edges, but a lost dismount would otherwise
                // leave the first horse owned by a rider who is not on it.
                const std::uint64_t previous = Horses::UnseatPlayer(riderNetworkId);
                if (previous != 0 && previous != msg.horseNetworkId) {
                    Scripting::Events::HorseDismounted(previous, riderNetworkId);
                }

                // Three refusals, one answer: the player's own game has
                // already seated them, so each tells that client to get back
                // off. Somebody else's saddle is not free -- two players
                // mounting inside one tick both succeed locally. A corpse
                // carries nobody. And a script may refuse the ride.
                const char *refusal = nullptr;
                {
                    Framework::Networking::Replication::ConstRef<Shared::Entities::HorseEntity> horse = KCDC::Core::EntityWorld().Read<Shared::Entities::HorseEntity>(msg.horseNetworkId);
                    if (!horse) {
                        return;
                    }
                    if (horse->riderNetworkId != 0 && horse->riderNetworkId != riderNetworkId) {
                        refusal = "somebody else is riding it";
                    }
                    else if (!horse->alive) {
                        refusal = "it is dead";
                    }
                }
                // Asked with nothing held: the handlers run synchronously and may read the horse.
                if (refusal == nullptr && !Scripting::Events::HorseMounting(msg.horseNetworkId, riderNetworkId)) {
                    refusal = "a horseMounting handler refused it";
                }

                auto [rider, horse] = KCDC::Core::EntityWorld().Write<Shared::Entities::HumanEntity, Shared::Entities::HorseEntity>(riderNetworkId, msg.horseNetworkId);
                if (!rider || !horse) {
                    return;
                }
                // The saddle or the horse's life may have changed while the handlers ran.
                if (refusal == nullptr && horse->riderNetworkId != 0 && horse->riderNetworkId != riderNetworkId) {
                    refusal = "somebody else is riding it";
                }
                else if (refusal == nullptr && !horse->alive) {
                    refusal = "it is dead";
                }

                if (refusal != nullptr) {
                    Framework::Logging::GetLogger(kLogger)->info("Player '{}' may not ride horse {}: {}", rider->nickname, horse->GetNetworkID(), refusal);
                    Horses::OrderOff(&*horse, riderNetworkId);
                    return;
                }

                Horses::SetRider(&*horse, riderNetworkId, sender.Guid(), msg.instant, 0);
                Framework::Logging::GetLogger(kLogger)->info("Player '{}' mounted horse {}", rider->nickname, horse->GetNetworkID());
                Scripting::Events::HorseMounted(horse->GetNetworkID(), riderNetworkId);
                return;
            }

            auto [rider, horse] = KCDC::Core::EntityWorld().Write<Shared::Entities::HumanEntity, Shared::Entities::HorseEntity>(riderNetworkId, msg.horseNetworkId);
            // Only the rider may report their own dismount.
            if (!rider || !horse || horse->riderNetworkId != riderNetworkId) {
                return;
            }

            Horses::SetRider(&*horse, 0, MafiaNet::UNASSIGNED_PEER_GUID, false, msg.dismountSide);
            Framework::Logging::GetLogger(kLogger)->info("Player '{}' dismounted horse {}", rider->nickname, horse->GetNetworkID());
            Scripting::Events::HorseDismounted(horse->GetNetworkID(), riderNetworkId);
        });

        // An attacker's own game hit its copy of a horse. The attacker is the
        // sending connection, never the message; the claim is checked against
        // where this server has both of them before it goes anywhere.
        KCDC::Core::RegisterTickRPC<Shared::RPC::HorseHit>([](const Shared::RPC::HorseHit &msg, Framework::Networking::Sender sender) {
            if (!msg.IsSane()) {
                return;
            }
            auto [attacker, horse] = KCDC::Core::EntityWorld().Write<Shared::Entities::HumanEntity, Shared::Entities::HorseEntity>(sender.Avatar(), msg.horseNetworkId);
            if (!attacker || !horse || !horse->alive) {
                return;
            }
            if (!MafiaNet::VirtualWorldsCanSee(horse->GetVirtualWorld(), attacker->GetVirtualWorld()) || glm::distance(horse->position, attacker->position) > kMaxHitDistance) {
                return;
            }
            // The simulator's own player hits its own copy, which is the one
            // that counts; a report from there is a client out of step.
            if (horse->ownerGUID == sender.Guid()) {
                return;
            }

            Horses::Hit(&*horse, attacker->GetNetworkID(), msg.amount, Shared::Game::ToDamageReason(msg.reason));
        });

        // What the simulator's soul took. Only the simulator may say, and the
        // attacker it names has to be a player this server knows.
        KCDC::Core::RegisterTickRPC<Shared::RPC::HorseDamaged>([](const Shared::RPC::HorseDamaged &msg, Framework::Networking::Sender sender) {
            if (!msg.IsSane()) {
                return;
            }
            Framework::Networking::Replication::ConstRef<Shared::Entities::HorseEntity> horse = KCDC::Core::EntityWorld().Read<Shared::Entities::HorseEntity>(msg.horseNetworkId);
            if (!horse || horse->ownerGUID != sender.Guid()) {
                return;
            }

            const std::uint64_t attackerNetworkId = KCDC::Features::Player::Players::Find(msg.attackerNetworkId) != 0 ? msg.attackerNetworkId : 0;
            Scripting::Events::HorseDamaged(horse.Id(), attackerNetworkId, msg.amount, Shared::Game::ToDamageReason(msg.reason));
        });

        // What the rider's copy of the horse now wears. The rider is the one player the game lets at a horse's inventory; anybody else's copy only ever differs because its engine did something, and a word from it would strip the horse everywhere. Checked by the seat rather than by who simulates: the report can beat the pin that makes the rider the simulator by a round trip.
        KCDC::Core::RegisterTickRPC<Shared::RPC::HorseGearReport>([](const Shared::RPC::HorseGearReport &msg, Framework::Networking::Sender sender) {
            const std::uint64_t reporterNetworkId = sender.Avatar();
            if (!msg.IsSane() || reporterNetworkId == 0 || KCDC::Features::Player::Players::Find(reporterNetworkId) == 0) {
                return;
            }
            {
                Framework::Networking::Replication::ConstRef<Shared::Entities::HorseEntity> horse = KCDC::Core::EntityWorld().Read<Shared::Entities::HorseEntity>(msg.horseNetworkId);
                if (!horse || horse->riderNetworkId == 0 || horse->riderNetworkId != reporterNetworkId) {
                    return;
                }
            }

            // Takes the horse itself, after a `horseGearChanging` asked with nothing held.
            Horses::ReportGear(msg.horseNetworkId, reporterNetworkId, msg.gear, msg.basedOnRevision);
        });

        // The simulator's soul died. The same rule as its damage: only the
        // simulator may say, and only a known player may be named.
        KCDC::Core::RegisterTickRPC<Shared::RPC::HorseDied>([](const Shared::RPC::HorseDied &msg, Framework::Networking::Sender sender) {
            if (!msg.IsSane()) {
                return;
            }
            Framework::Networking::Replication::Ref<Shared::Entities::HorseEntity> horse = KCDC::Core::EntityWorld().Write<Shared::Entities::HorseEntity>(msg.horseNetworkId);
            if (!horse || horse->ownerGUID != sender.Guid()) {
                return;
            }
            const std::uint64_t killerNetworkId = KCDC::Features::Player::Players::Find(msg.killerNetworkId) != 0 ? msg.killerNetworkId : 0;
            Horses::AnnounceDeath(&*horse, killerNetworkId, Shared::Game::ToDamageReason(msg.reason));
        });
    }
} // namespace KCDC::Features::Horse
