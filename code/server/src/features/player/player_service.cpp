#include "features/player/player_service.h"

#include "core/server.h"
#include "core/tick_rpc.h"
#include "features/ground_item/ground_item_scripting.h"
#include "features/ground_item/ground_item_service.h"
#include "features/ground_item/ground_stock.h"
#include "features/horse/horse_verbs.h"
#include "features/inventory/consumption_scripting.h"
#include "features/player/player_combatant.h"
#include "features/player/player_roster.h"
#include "features/player/player_scripting.h"
#include "shared/features/horse/horse_entity.h"
#include "shared/features/npc/npc_entity.h"
#include "shared/features/player/player_death.h"
#include "shared/features/player/player_ready.h"
#include "shared/game/animation_catalog.h"
#include "shared/game/body_part_catalog.h"
#include "shared/game/item_classes.h"

#include <core_modules.h>
#include <logging/logger.h>
#include <networking/network_peer.h>
#include <networking/replication/replication_manager.h>

#include <fmt/format.h>
#include <mafianet/get_time.h>

#include <cmath>
#include <utility>

namespace KCDC::Features::Player {
    void PlayerService::UpdateStats() {
        struct Change {
            std::uint64_t player;
            std::uint32_t incarnation;
            nlohmann::json values;
        };
        std::vector<Change> pending;
        KCDC::Core::EntityWorld().ForEachRead<Shared::Entities::HumanEntity>([&](Framework::Networking::Replication::ConstRef<Shared::Entities::HumanEntity> &player) {
            const auto id = KCDC::Core::NetworkIdOf(*player);
            if (!player->soul.valid) {
                _statSnapshots.erase(id);
                return;
            }
            StatSnapshot current;
            current.incarnation = player->soul.incarnation;
            for (std::size_t i = 0; i < Shared::Game::kPlayerStats.size(); ++i) {
                current.values[i] = player->soul.resources[i].current;
            }
            for (std::size_t i = 0; i < Shared::Game::kDerivedPlayerStats.size(); ++i) {
                current.values[Shared::Game::kPlayerStats.size() + i] = i < Shared::Game::kPlayerConditionCount ? player->soul.conditions[i] : player->statReadings.values[i - Shared::Game::kPlayerConditionCount];
            }
            const auto previous    = _statSnapshots.find(id);
            nlohmann::json changes = nlohmann::json::array();
            if (previous != _statSnapshots.end() && previous->second.incarnation == current.incarnation) {
                for (std::size_t i = 0; i < current.values.size(); ++i) {
                    if (current.values[i] != previous->second.values[i]) {
                        const auto name = i < Shared::Game::kPlayerStats.size() ? Shared::Game::kPlayerStats[i].value : Shared::Game::kDerivedPlayerStats[i - Shared::Game::kPlayerStats.size()].value;
                        changes.push_back({{"stat", name}, {"previous", previous->second.values[i]}, {"current", current.values[i]}});
                    }
                }
            }
            _statSnapshots.insert_or_assign(id, current);
            if (!changes.empty()) {
                pending.push_back({id, current.incarnation, std::move(changes)});
            }
        });
        // Handlers may disconnect players; never emit while iterating replicas, nor with a player held.
        for (const auto &change : pending) {
            bool current = false;
            if (const auto player = KCDC::Core::EntityWorld().Read<Shared::Entities::HumanEntity>(change.player)) {
                current = player->soul.valid && player->soul.incarnation == change.incarnation;
            }
            if (current) {
                KCDC::Scripting::PlayerStatsChanged(change.player, change.values);
            }
        }
    }

    namespace {
        constexpr const char *kLogger = "Player";

        constexpr float kWorldLimit = 100000.0F;

        // How far apart a carrier and the body they picked up may be, as
        // their owners last reported them. The grab itself is an arm's
        // length; this allows for a corpse that ragdolled a little further
        // on its own machine than on the carrier's.
        constexpr float kMaxCarryDistance = 10.0F;

        // How long an ordered item carry waits for its client to report it.
        constexpr MafiaNet::Time kItemCarryOrderTimeoutMs = 5000;

        bool IsInWorld(const glm::vec3 &value) {
            return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z) && std::abs(value.x) < kWorldLimit && std::abs(value.y) < kWorldLimit && std::abs(value.z) < kWorldLimit;
        }

        glm::quat NormalizedOrIdentity(const glm::quat &rotation) {
            const float lengthSquared = rotation.w * rotation.w + rotation.x * rotation.x + rotation.y * rotation.y + rotation.z * rotation.z;
            if (!std::isfinite(lengthSquared) || lengthSquared < 1e-6F) {
                return glm::quat(1.0F, 0.0F, 0.0F, 0.0F);
            }
            return glm::normalize(rotation);
        }

        /**
         * A player a victim's client named as the one who hurt it, or 0.
         *
         * The claim is the victim's own and is kept only as far as it names a
         * connected player who is not the victim: a client can blame somebody
         * for its own injuries, but not invent a body or blame itself.
         */
        std::uint64_t VerifiedAttacker(std::uint64_t claimedNetworkId, std::uint64_t victimNetworkId) {
            if (claimedNetworkId == 0 || claimedNetworkId == victimNetworkId) {
                return 0;
            }
            // Whether the claim names a body needs no handle on it.
            auto &world = KCDC::Core::EntityWorld();
            return world.Is<KCDC::Shared::Entities::NpcEntity>(claimedNetworkId) || world.Is<KCDC::Shared::Entities::HumanEntity>(claimedNetworkId) ? claimedNetworkId : 0;
        }

        bool Send(MafiaNet::PeerGuid owner, const KCDC::Shared::RPC::SpawnPlayer &spawn) {
            auto *net = Framework::CoreModules::GetNetworkPeer();
            if (net == nullptr) {
                return false;
            }
            // The receiver drops anything failing its own check.
            if (!spawn.IsSane()) {
                return false;
            }
            KCDC::Shared::RPC::SpawnPlayer payload = spawn;
            net->SendRPC(payload, MafiaNet::ToGuid(owner), MafiaNet::Priority::High, MafiaNet::Reliability::ReliableOrdered);
            return true;
        }

        /** The id of the player a connection owns, or 0. Takes no handle. */
        std::uint64_t ViewerOf(MafiaNet::PeerGuid owner) {
            return KCDC::Features::Player::Players::Find(Framework::CoreModules::GetReplication()->GetViewerId(owner));
        }
    } // namespace

    void PlayerService::Install() {
        auto *net = Framework::CoreModules::GetNetworkPeer();

        if (net == nullptr) {
            return;
        }

        KCDC::Core::RegisterTickRPC<KCDC::Shared::RPC::PlayerDied>([](const KCDC::Shared::RPC::PlayerDied &report, Framework::Networking::Sender sender) {
            auto *server = KCDC::Server::Get();
            if (report.IsSane() && server != nullptr) {
                server->GetPlayers().ReportDeath(report, sender.Guid());
            }
        });

        KCDC::Core::RegisterTickRPC<KCDC::Shared::RPC::PlayerDamaged>([](const KCDC::Shared::RPC::PlayerDamaged &report, Framework::Networking::Sender sender) {
            auto *server = KCDC::Server::Get();
            if (report.IsSane() && server != nullptr) {
                server->GetPlayers().ReportDamage(report, sender.Guid());
            }
        });

        KCDC::Core::RegisterTickRPC<KCDC::Shared::RPC::RequestSpawn>([](const KCDC::Shared::RPC::RequestSpawn &request, Framework::Networking::Sender sender) {
            auto *server = KCDC::Server::Get();
            if (request.IsSane() && server != nullptr) {
                server->GetPlayers().ResolveSpawn(request, sender.Guid());
            }
        });

        KCDC::Core::RegisterTickRPC<KCDC::Shared::RPC::PlayerCarry>([](const KCDC::Shared::RPC::PlayerCarry &report, Framework::Networking::Sender sender) {
            auto *server = KCDC::Server::Get();
            if (report.IsSane() && server != nullptr) {
                server->GetPlayers().ReportCarry(report, sender.Guid());
            }
        });

        KCDC::Core::RegisterTickRPC<KCDC::Shared::RPC::PlayerCarryItem>([](const KCDC::Shared::RPC::PlayerCarryItem &report, Framework::Networking::Sender sender) {
            auto *server = KCDC::Server::Get();
            if (report.IsSane() && server != nullptr) {
                server->GetPlayers().ReportItemCarry(report, sender.Guid());
            }
        });

        KCDC::Core::RegisterTickRPC<KCDC::Shared::RPC::RequestCarryGroundItem>([](const KCDC::Shared::RPC::RequestCarryGroundItem &request, Framework::Networking::Sender sender) {
            auto *server = KCDC::Server::Get();
            if (request.IsSane() && server != nullptr) {
                server->GetPlayers().RequestGroundItemCarry(request, sender.Guid());
            }
        });

        KCDC::Core::RegisterTickRPC<KCDC::Shared::RPC::PlayerReady>([](const KCDC::Shared::RPC::PlayerReady &, Framework::Networking::Sender sender) {
            auto *server = KCDC::Server::Get();
            if (server != nullptr) {
                server->GetPlayers().ReportReady(sender.Guid());
            }
        });
    }

    void PlayerService::OnPlayerSpawned(MafiaNet::PeerGuid owner) {
        _awaitingReady.insert(owner);
    }

    void PlayerService::ReportReady(MafiaNet::PeerGuid owner) {
        const std::uint64_t humanId = ViewerOf(owner);
        if (_awaitingReady.erase(owner) == 0 || humanId == 0) {
            Framework::Logging::GetLogger(kLogger)->warn("Ignoring a ready report from peer {}", static_cast<std::uint64_t>(owner));
            return;
        }
        KCDC::Scripting::Events::PlayerReady(humanId);
    }

    void PlayerService::ReportDeath(const KCDC::Shared::RPC::PlayerDied &report, MafiaNet::PeerGuid owner) {
        const std::uint64_t humanId = ViewerOf(owner);
        {
            const auto human = KCDC::Core::EntityWorld().Read<KCDC::Shared::Entities::HumanEntity>(humanId);
            if (!human || KCDC::Core::NetworkIdOf(*human) != report.networkId || human->stateEpoch != report.epoch) {
                return;
            }
        }
        auto &death = _deaths[owner];
        if (!KCDC::Shared::Game::AcceptsDeathReport(report, death.permission)) {
            return;
        }
        death.permission      = report;
        death.reviveRequested = false;

        // Nothing native throws a dead rider. Their own client has already
        // ended the ride from the soul's death edge, so it is not ordered off
        // again; this makes the server's record agree before any handler runs,
        // so a respawn never drags the horse along with the body. The horse is
        // looked up with nothing held, then taken.
        const std::uint64_t horseId = KCDC::Features::Horse::Horses::RiddenBy(report.networkId);
        if (auto horse = KCDC::Core::EntityWorld().Write<KCDC::Shared::Entities::HorseEntity>(horseId)) {
            KCDC::Features::Horse::Horses::TakeRiderOff(&*horse, false);
        }
        KCDC::Scripting::Events::PlayerDied(report.networkId, VerifiedAttacker(report.killerNetworkId, humanId), KCDC::Shared::Game::ToDamageReason(report.reason));
    }

    void PlayerService::ReportDamage(const KCDC::Shared::RPC::PlayerDamaged &report, MafiaNet::PeerGuid owner) {
        const std::uint64_t humanId = ViewerOf(owner);
        if (humanId == 0) {
            return;
        }
        // Only a limb a script can name; an animal's part never reaches a player.
        const std::uint8_t bodyPart = KCDC::Shared::Game::FindHumanLimb(report.bodyPart) != nullptr ? report.bodyPart : KCDC::Shared::Game::kNoBodyPart;
        KCDC::Scripting::Events::PlayerDamaged(humanId, VerifiedAttacker(report.attackerNetworkId, humanId), report.amount, bodyPart, KCDC::Shared::Game::ToDamageReason(report.reason));
    }

    bool PlayerService::Revive(std::uint64_t humanNetworkId) {
        MafiaNet::PeerGuid owner = MafiaNet::UNASSIGNED_PEER_GUID;
        std::uint8_t epoch       = 0;
        {
            const auto human = KCDC::Core::EntityWorld().Read<KCDC::Shared::Entities::HumanEntity>(humanNetworkId);
            if (!human) {
                return false;
            }
            owner = human->ownerGUID;
            epoch = human->stateEpoch;
        }
        const auto it = _deaths.find(owner);
        if (it == _deaths.end() || it->second.reviveRequested || it->second.permission.networkId != humanNetworkId || it->second.permission.epoch != epoch) {
            return false;
        }
        it->second.reviveRequested = true;

        // Nobody carries the living. Every client lets go of this body as it
        // revives it; the carrier's is told as well, so the put-down is the
        // server's rather than a report racing the revival.
        EndCarry(Players::CarrierOf(humanNetworkId), true);

        Framework::CoreModules::GetNetworkPeer()->SendRPC(it->second.permission, MafiaNet::ToGuid(owner), MafiaNet::Priority::High, MafiaNet::Reliability::ReliableOrdered);
        return true;
    }

    bool PlayerService::Place(KCDC::Shared::Entities::HumanEntity *player, const glm::vec3 &position, const glm::quat &rotation) {
        if (player == nullptr || !IsInWorld(position)) {
            return false;
        }

        const glm::quat facing = NormalizedOrIdentity(rotation);

        // Inside this player's own playerSpawning: name the answer rather
        // than race it with a second placement.
        if (_resolvingActive && _resolving == player->ownerGUID) {
            _choice.position = position;
            _choice.rotation = facing;
            _choice.chosen   = true;
            return true;
        }

        KCDC::Shared::RPC::SpawnPlayer spawn;
        spawn.x         = position.x;
        spawn.y         = position.y;
        spawn.z         = position.z;
        spawn.rotationX = facing.x;
        spawn.rotationY = facing.y;
        spawn.rotationZ = facing.z;
        spawn.rotationW = facing.w;
        spawn.placed    = true;
        return Send(player->ownerGUID, spawn);
    }

    void PlayerService::ResolveSpawn(const KCDC::Shared::RPC::RequestSpawn &request, MafiaNet::PeerGuid owner) {
        // A peer asking about a body that is not the one it owns.
        if (ViewerOf(owner) != request.networkId || request.networkId == 0) {
            Framework::Logging::GetLogger(kLogger)->warn("Ignoring a spawn request from peer {} for body {}", static_cast<std::uint64_t>(owner), request.networkId);
            return;
        }

        // Resource code can throw, and the flag below is what tells Place()
        // an ask is being answered: left standing it would hang every join.
        // No handle is held while the handlers run.
        {
            struct DispatchScope final {
                PlayerService &owner;
                ~DispatchScope() {
                    owner._resolvingActive = false;
                    owner._resolving       = MafiaNet::UNASSIGNED_PEER_GUID;
                }
            } scope {*this};

            _resolving       = owner;
            _choice          = {};
            _resolvingActive = true;
            KCDC::Scripting::Events::PlayerSpawning(request.networkId);
        }

        // A handler may have kicked the player it was asked about.
        if (ViewerOf(owner) != request.networkId) {
            Framework::Logging::GetLogger(kLogger)->debug("Body {} was gone by the time its spawn was decided", request.networkId);
            return;
        }

        KCDC::Shared::RPC::SpawnPlayer spawn;
        if (_choice.chosen) {
            spawn.x         = _choice.position.x;
            spawn.y         = _choice.position.y;
            spawn.z         = _choice.position.z;
            spawn.rotationX = _choice.rotation.x;
            spawn.rotationY = _choice.rotation.y;
            spawn.rotationZ = _choice.rotation.z;
            spawn.rotationW = _choice.rotation.w;
            spawn.placed    = true;
        }

        // The viewer of `owner` is owned by `owner`: no need to take the body to address it.
        if (!Send(owner, spawn)) {
            Framework::Logging::GetLogger(kLogger)->warn("Could not answer the spawn request from body {}", request.networkId);
            return;
        }

        if (spawn.placed) {
            Framework::Logging::GetLogger(kLogger)->info("Body {} spawns at ({:.1f}, {:.1f}, {:.1f})", request.networkId, spawn.x, spawn.y, spawn.z);
        }
        else {
            Framework::Logging::GetLogger(kLogger)->debug("Body {} has no spawn point; it keeps the level's own start point", request.networkId);
        }
    }

    void PlayerService::ReportCarry(const KCDC::Shared::RPC::PlayerCarry &report, MafiaNet::PeerGuid owner) {
        const std::uint64_t carrierId = ViewerOf(owner);
        std::uint64_t recorded        = 0;
        {
            const auto carrier = KCDC::Core::EntityWorld().Read<KCDC::Shared::Entities::HumanEntity>(carrierId);
            if (!carrier) {
                return;
            }
            recorded = carrier->carriedNetworkId;
        }

        if (!report.carrying) {
            // Only the body on record: a put-down for a carry the server
            // already ended, or never accepted, is the tail of that one.
            if (recorded == report.carriedNetworkId) {
                EndCarry(carrierId, false);
            }
            return;
        }

        // A grab while the record still holds another body: that put-down was
        // lost or is still in flight, and a shoulder holds one body.
        if (recorded != 0 && recorded != report.carriedNetworkId) {
            EndCarry(carrierId, false);
            recorded = 0;
        }
        if (recorded == report.carriedNetworkId) {
            return;
        }

        // The carrier's game has already picked the body up, so every refusal
        // is the same answer: tell that client to put it down again. The grab
        // prompt is the game's own and gated there on the body being down;
        // what is checked here is what one client cannot know about the rest.
        // Who else carries them walks every player, so it is asked first, with nothing held.
        const std::uint64_t carriedId      = Players::Find(report.carriedNetworkId);
        const std::uint64_t otherCarrierId = carriedId != 0 ? Players::CarrierOf(carriedId) : 0;
        const char *refusal                = nullptr;
        if (carriedId == 0 || carriedId == carrierId) {
            refusal = "there is no such player";
        }
        else if (otherCarrierId != 0) {
            refusal = "somebody else is carrying them";
        }
        else {
            const auto [carrier, carried] = KCDC::Core::EntityWorld().Read<KCDC::Shared::Entities::HumanEntity, KCDC::Shared::Entities::HumanEntity>(carrierId, carriedId);
            if (!carrier || !carried) {
                refusal = "there is no such player";
            }
            else if (carried->carriedNetworkId != 0) {
                refusal = "they are carrying somebody";
            }
            else if (!MafiaNet::VirtualWorldsCanSee(carried->GetVirtualWorld(), carrier->GetVirtualWorld()) || glm::distance(carried->position, carrier->position) > kMaxCarryDistance) {
                refusal = "they are not within reach";
            }
        }
        // The veto is synchronous: asked with both bodies let go.
        if (refusal == nullptr && !KCDC::Scripting::Events::PlayerCarrying(carrierId, carriedId)) {
            refusal = "a playerCarrying handler refused it";
        }

        if (refusal != nullptr) {
            if (auto carrier = KCDC::Core::EntityWorld().Write<KCDC::Shared::Entities::HumanEntity>(carrierId)) {
                Framework::Logging::GetLogger(kLogger)->info("Player '{}' may not carry {}: {}", carrier->nickname, report.carriedNetworkId, refusal);
                Players::PutDown(&*carrier, true);
            }
            return;
        }

        {
            auto [carrier, carried] = KCDC::Core::EntityWorld().Write<KCDC::Shared::Entities::HumanEntity, KCDC::Shared::Entities::HumanEntity>(carrierId, carriedId);
            if (!carrier || !carried) {
                return;
            }
            carrier->carriedNetworkId = carriedId;
            Framework::Logging::GetLogger(kLogger)->info("Player '{}' picked up '{}'", carrier->nickname, carried->nickname);
        }
        KCDC::Scripting::Events::PlayerCarried(carrierId, carriedId);
    }

    void PlayerService::EndCarry(std::uint64_t carrierNetworkId, bool orderClient) {
        std::uint64_t carriedNetworkId = 0;
        {
            auto carrier = KCDC::Core::EntityWorld().Write<KCDC::Shared::Entities::HumanEntity>(carrierNetworkId);
            if (!carrier || carrier->carriedNetworkId == 0) {
                return;
            }
            if (orderClient) {
                Players::PutDown(&*carrier, true);
            }
            carriedNetworkId = std::exchange(carrier->carriedNetworkId, 0);
            Framework::Logging::GetLogger(kLogger)->info("Player '{}' put down {}", carrier->nickname, carriedNetworkId);
        }
        KCDC::Scripting::Events::PlayerPutDown(carrierNetworkId, carriedNetworkId);
    }

    KCDC::Shared::Game::ItemCarryState PlayerService::CarryStateOf(const KCDC::Shared::Entities::HumanEntity &player, bool mounted) {
        KCDC::Shared::Game::ItemCarryState state;
        state.canAct       = player.soul.CanAct();
        state.mounted      = mounted;
        state.carryingBody = player.carriedNetworkId != 0;
        state.carryingItem = player.carriedItemClass.IsValid();
        return state;
    }

    bool PlayerService::OrderItemCarry(std::uint64_t playerNetworkId, const KCDC::Shared::RPC::ItemClassId &itemClass, std::uint64_t groundItemNetworkId) {
        if (playerNetworkId == 0 || !itemClass.IsValid()) {
            return false;
        }

        // Whether they ride walks the horses: asked before anything is held.
        const bool mounted = KCDC::Features::Horse::Horses::RiddenBy(playerNetworkId) != 0;
        auto &groundItems  = KCDC::Server::Get()->GetGroundItems();
        if (groundItemNetworkId != 0) {
            auto [player, groundItem] = KCDC::Core::EntityWorld().Write<KCDC::Shared::Entities::HumanEntity, KCDC::Shared::Entities::GroundItemEntity>(playerNetworkId, groundItemNetworkId);
            if (!player || !groundItem || KCDC::Shared::Game::ItemCarryRefusal(CarryStateOf(*player, mounted)) != nullptr) {
                return false;
            }
            if (groundItems.CarryRefusal(*groundItem, *player) != nullptr || !groundItems.ClaimForCarry(groundItemNetworkId, playerNetworkId)) {
                return false;
            }
            if (!Players::CarryItem(&*player, itemClass, groundItemNetworkId)) {
                groundItems.ReleaseCarryClaim(groundItemNetworkId);
                return false;
            }
        }
        else {
            auto player = KCDC::Core::EntityWorld().Write<KCDC::Shared::Entities::HumanEntity>(playerNetworkId);
            if (!player || KCDC::Shared::Game::ItemCarryRefusal(CarryStateOf(*player, mounted)) != nullptr) {
                return false;
            }
            if (!Players::CarryItem(&*player, itemClass, 0)) {
                return false;
            }
        }

        const MafiaNet::Time now = MafiaNet::GetTime();
        std::erase_if(_itemCarryOrders, [now](const auto &order) { return order.second.expiresAt <= now; });
        _itemCarryOrders[playerNetworkId] = ItemCarryOrder {itemClass, groundItemNetworkId, static_cast<std::uint64_t>(now + kItemCarryOrderTimeoutMs)};
        return true;
    }

    void PlayerService::RequestGroundItemCarry(const KCDC::Shared::RPC::RequestCarryGroundItem &request, MafiaNet::PeerGuid owner) {
        const std::uint64_t playerId = ViewerOf(owner);
        if (playerId == 0) {
            return;
        }
        const bool mounted = KCDC::Features::Horse::Horses::RiddenBy(playerId) != 0;

        // What the server would refuse anyway is refused before the gamemode
        // is asked, so a handler only ever weighs a carry that can happen.
        const char *refusal = nullptr;
        KCDC::Shared::RPC::ItemClassId itemClass;
        std::string nickname;
        {
            auto [player, groundItem] = KCDC::Core::EntityWorld().Write<KCDC::Shared::Entities::HumanEntity, KCDC::Shared::Entities::GroundItemEntity>(playerId, request.groundItemNetworkId);
            if (!player || !groundItem || !groundItem->carryable) {
                return;
            }
            refusal = KCDC::Shared::Game::ItemCarryRefusal(CarryStateOf(*player, mounted));
            if (refusal == nullptr) {
                refusal = KCDC::Server::Get()->GetGroundItems().CarryRefusal(*groundItem, *player);
            }
            itemClass = groundItem->item.itemClass;
            nickname  = player->nickname;
        }
        // The veto is synchronous: asked with both let go.
        if (refusal == nullptr && !KCDC::Scripting::Events::PlayerCarryingItem(playerId, itemClass, request.groundItemNetworkId)) {
            refusal = "a playerCarryingItem handler refused it";
        }
        if (refusal != nullptr) {
            Framework::Logging::GetLogger(kLogger)->info("Player '{}' may not carry ground item {}: {}", nickname, request.groundItemNetworkId, refusal);
            return;
        }
        OrderItemCarry(playerId, itemClass, request.groundItemNetworkId);
    }

    void PlayerService::RefuseItemCarry(KCDC::Shared::Entities::HumanEntity *carrier, std::uint64_t groundItemNetworkId) {
        if (groundItemNetworkId != 0) {
            KCDC::Server::Get()->GetGroundItems().ReleaseCarryClaim(groundItemNetworkId);
        }
        Players::PutDownItem(carrier, true, true);
    }

    void PlayerService::ReportItemCarry(const KCDC::Shared::RPC::PlayerCarryItem &report, MafiaNet::PeerGuid owner) {
        const std::uint64_t carrierId = ViewerOf(owner);
        KCDC::Shared::RPC::ItemClassId held;
        {
            auto carrier = KCDC::Core::EntityWorld().Write<KCDC::Shared::Entities::HumanEntity>(carrierId);
            if (!carrier) {
                return;
            }
            held = carrier->carriedItemClass;

            // The put-down clip started; the item leaves the arms when it ends.
            if (report.carrying && report.puttingDown) {
                if (held == report.itemClass) {
                    carrier->carriedItemPuttingDown = true;
                }
                return;
            }
        }

        if (!report.carrying) {
            // Only the item on record: a put-down for a carry the server
            // already ended, or never accepted, is the tail of that one.
            if (held == report.itemClass) {
                EndItemCarry(carrierId, report.dropped, &report);
            }
            return;
        }

        // A pick-up while the record still holds another item: that put-down
        // was lost or is still in flight, and a pair of arms holds one item.
        if (held.IsValid() && held != report.itemClass) {
            EndItemCarry(carrierId, true, nullptr);
            held = KCDC::Shared::RPC::ItemClassId {};
        }
        if (held == report.itemClass) {
            return;
        }

        // The order this carry answers, if the server gave one.
        const auto order   = _itemCarryOrders.find(carrierId);
        const bool ordered = order != _itemCarryOrders.end() && order->second.expiresAt > MafiaNet::GetTime() && order->second.itemClass == report.itemClass && order->second.groundItemNetworkId == report.groundItemNetworkId;
        if (order != _itemCarryOrders.end()) {
            _itemCarryOrders.erase(order);
        }

        auto &groundItems = KCDC::Server::Get()->GetGroundItems();

        KCDC::Shared::Game::ItemCarryReport judged;
        judged.classKnown          = KCDC::Shared::Game::FindItemClass(report.itemClass) != nullptr;
        judged.walkBodies          = KCDC::Shared::Game::CarryWalkBodies(report.itemClass);
        judged.ordered             = ordered;
        judged.groundItemNetworkId = report.groundItemNetworkId;
        bool groundFound           = false;
        if (report.groundItemNetworkId != 0) {
            auto [carrier, groundItem] = KCDC::Core::EntityWorld().Write<KCDC::Shared::Entities::HumanEntity, KCDC::Shared::Entities::GroundItemEntity>(carrierId, report.groundItemNetworkId);
            if (!carrier) {
                return;
            }
            groundFound            = static_cast<bool>(groundItem);
            judged.groundClaimed   = groundFound && groundItems.HoldsCarryClaim(report.groundItemNetworkId, carrierId);
            judged.groundClaimable = groundFound && groundItem->item.itemClass == report.itemClass && groundItems.CarryRefusal(*groundItem, *carrier) == nullptr;
        }
        const char *refusal                          = nullptr;
        KCDC::Shared::Game::ItemCarryVerdict verdict = KCDC::Shared::Game::JudgeItemCarryReport(judged, refusal);
        // The veto is synchronous: asked with nothing held.
        if (verdict == KCDC::Shared::Game::ItemCarryVerdict::AskGamemode && !KCDC::Scripting::Events::PlayerCarryingItem(carrierId, report.itemClass, groundFound ? report.groundItemNetworkId : 0)) {
            verdict = KCDC::Shared::Game::ItemCarryVerdict::Refuse;
            refusal = "a playerCarryingItem handler refused it";
        }
        if (verdict == KCDC::Shared::Game::ItemCarryVerdict::Refuse) {
            if (auto carrier = KCDC::Core::EntityWorld().Write<KCDC::Shared::Entities::HumanEntity>(carrierId)) {
                Framework::Logging::GetLogger(kLogger)->info("Player '{}' may not carry item {:016x}{:016x}: {}", carrier->nickname, report.itemClass.low, report.itemClass.high, refusal);
                RefuseItemCarry(&*carrier, judged.groundClaimed ? report.groundItemNetworkId : 0);
            }
            return;
        }

        {
            auto carrier = KCDC::Core::EntityWorld().Write<KCDC::Shared::Entities::HumanEntity>(carrierId);
            if (!carrier) {
                return;
            }
            carrier->carriedItemClass           = report.itemClass;
            carrier->carriedGroundItemNetworkId = report.groundItemNetworkId;
            carrier->carriedItemPuttingDown     = false;
            Framework::Logging::GetLogger(kLogger)->info("Player '{}' carries item {:016x}{:016x}", carrier->nickname, report.itemClass.low, report.itemClass.high);
        }
        if (groundFound) {
            // Raised while the stack can still be read, as an inventory pickup
            // is; it leaves the ground once every client has taken it up.
            KCDC::Scripting::Events::GroundItemPickedUp(report.groundItemNetworkId, carrierId);
            groundItems.RetireCarried(report.groundItemNetworkId);
        }
        KCDC::Scripting::Events::PlayerCarriedItem(carrierId, report.itemClass, report.groundItemNetworkId);
    }

    void PlayerService::EndItemCarry(std::uint64_t carrierNetworkId, bool dropped, const KCDC::Shared::RPC::PlayerCarryItem *report) {
        KCDC::Shared::RPC::ItemClassId itemClass;
        std::string nickname;
        {
            auto carrier = KCDC::Core::EntityWorld().Write<KCDC::Shared::Entities::HumanEntity>(carrierNetworkId);
            if (!carrier || !carrier->carriedItemClass.IsValid()) {
                return;
            }
            itemClass                           = std::exchange(carrier->carriedItemClass, KCDC::Shared::RPC::ItemClassId {});
            carrier->carriedGroundItemNetworkId = 0;
            carrier->carriedItemPuttingDown     = false;
            nickname                            = carrier->nickname;
        }

        // What went to the ground stays there, as a prop anybody can take up
        // again; one a pile took in is the pile's. It starts where the
        // carrier's game let it go, when that was reported. It creates the
        // stack, so the carrier is let go first.
        const bool poseKnown       = report != nullptr && report->dropPoseKnown;
        const std::uint64_t propId = dropped ? KCDC::Server::Get()->GetGroundItems().PutDownCarried(carrierNetworkId, itemClass, poseKnown ? &report->dropPosition : nullptr, poseKnown ? &report->dropRotation : nullptr) : 0;
        Framework::Logging::GetLogger(kLogger)->info("Player '{}' put down item {:016x}{:016x}{}", nickname, itemClass.low, itemClass.high, propId != 0 ? fmt::format(" as ground item {}", propId) : std::string());
        KCDC::Scripting::Events::PlayerPutDownItem(carrierNetworkId, itemClass, propId);
    }

    void PlayerService::OnPlayerDisconnect(MafiaNet::PeerGuid owner) {
        // A carry ends with either of its bodies. Whoever stays is told
        // nothing: their game lets go of the body as its puppet is destroyed.
        // Called with no handle held; each step takes what it needs.
        if (const std::uint64_t leavingId = ViewerOf(owner); leavingId != 0) {
            _statSnapshots.erase(leavingId);
            EndCarry(Players::CarrierOf(leavingId), false);
            EndCarry(leavingId, false);
            // Their arms go with them; what they carried is left where they
            // stood, for somebody else to take up.
            EndItemCarry(leavingId, true, nullptr);
            _itemCarryOrders.erase(leavingId);
        }

        _deaths.erase(owner);
        _awaitingReady.erase(owner);
        // Do not let the choice reach whoever takes this slot next.
        if (_resolvingActive && _resolving == owner) {
            _choice = {};
        }
    }
} // namespace KCDC::Features::Player
