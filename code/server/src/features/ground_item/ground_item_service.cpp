#include "ground_item_service.h"

#include "core/server.h"
#include "core/tick_rpc.h"
#include "features/ground_item/ground_item_scripting.h"
#include "features/ground_item/ground_item_verbs.h"
#include "features/ground_item/ground_stock.h"
#include "features/player/player_roster.h"

#include "shared/features/ground_item/ground_item_entity.h"
#include "shared/features/ground_item/ground_item_inventory_message.h"
#include "shared/features/ground_item/ground_item_rpc.h"
#include "shared/features/player/player_entity.h"
#include "shared/pose_math.h"

#include <core_modules.h>
#include <logging/logger.h>
#include <networking/network_peer.h>
#include <networking/replication/replication_manager.h>

#include <mafianet/get_time.h>

#include <cmath>
#include <cstddef>
#include <string>
#include <tuple>
#include <vector>

namespace KCDC::Features::GroundItem {
    namespace {
        constexpr const char *kLogger                  = "GroundItem";
        constexpr MafiaNet::Time kReservationTimeoutMs = 15000;
        // A stack whose simulator never reports it resting is settled where it is after this.
        constexpr MafiaNet::Time kFallTimeoutMs = 10000;

        bool IsWorldPose(const glm::vec3 &position, const glm::quat &rotation) {
            if (!Shared::RPC::Detail::IsFinitePose(position, rotation)) {
                return false;
            }
            const auto inside = [](float value) {
                return value >= Shared::Entities::HumanEntity::kWorldMin && value <= Shared::Entities::HumanEntity::kWorldMax;
            };
            const float lengthSquared = glm::dot(rotation, rotation);
            return inside(position.x) && inside(position.y) && inside(position.z) && lengthSquared > 0.25F && lengthSquared < 4.0F;
        }
    } // namespace

    void GroundItemService::Install() {
        KCDC::Core::RegisterTickRPC<Shared::RPC::GroundItemDropRequest>([this](const Shared::RPC::GroundItemDropRequest &request, Framework::Networking::Sender sender) {
            OnDropRequest(request, sender);
        });
        KCDC::Core::RegisterTickRPC<Shared::RPC::GroundItemPickupStarted>([this](const Shared::RPC::GroundItemPickupStarted &pickup, Framework::Networking::Sender sender) {
            OnPickupStarted(pickup, sender);
        });
        KCDC::Core::RegisterTickRPC<Shared::RPC::GroundItemPickupCompleted>([this](const Shared::RPC::GroundItemPickupCompleted &pickup, Framework::Networking::Sender sender) {
            OnPickupCompleted(pickup, sender);
        });
    }

    void GroundItemService::OnDropRequest(const Shared::RPC::GroundItemDropRequest &request, const Framework::Networking::Sender &sender) {
        const std::uint64_t sourceId = request.valid ? Features::Player::Players::Find(sender.Avatar()) : 0;
        if (sourceId == 0) {
            return;
        }
        {
            const Framework::Networking::Replication::ConstRef<Shared::Entities::HumanEntity> source = KCDC::Core::EntityWorld().Read<Shared::Entities::HumanEntity>(sourceId);
            if (!source || !IsWorldPose(source->position, source->rotation)) {
                return;
            }
        }
        auto &inventories = Server::Get()->GetInventory();
        auto *inventory   = inventories.Find(sourceId);
        std::vector<Shared::Inventory::DropUnit> units;
        // A prior action may still be awaiting acknowledgement. Exact rows
        // and amounts validate this entire selection against current stock.
        if (inventory == nullptr || !inventories.IsInitialized(sourceId) || !inventories.Admit(sourceId) || !GroundStock::ReadDropRequest(request.body, units)) {
            return;
        }
        // Count the physical stacks after splitting non-stackable rows, before
        // any inventory mutation. One row of fourteen torches needs fourteen.
        const auto occupied = _counts.Count(sourceId);
        const auto available = GroundStockCounts::kMaximumPerPlayer - std::min(occupied, GroundStockCounts::kMaximumPerPlayer);
        const auto drop = GroundStock::Drop(*inventory, units, available);
        if (!drop.result.ok) {
            Framework::Logging::GetLogger(kLogger)->debug("Player {} drop refused: {}", sourceId, drop.result.code);
            return;
        }
        // Scripts hear of the removal before the stacks it put down.
        inventories.DispatchChanges();
        for (const auto &stack : drop.stacks) {
            const std::uint64_t groundItemId = GroundItems::Drop(stack.item, sourceId, stack.retiresHeldItem, false);
            if (groundItemId == 0) {
                // The units already left the inventory; what could not be put
                // down goes straight back rather than vanishing.
                GroundStock::Pickup(*inventory, stack.item, "dropRefund", false);
                continue;
            }
            _counts.Add(groundItemId, sourceId);
            // A groundItemSpawn handler may already have taken it; Update forgets a fall whose stack is gone.
            if (const Framework::Networking::Replication::ConstRef<Shared::Entities::GroundItemEntity> groundItem = KCDC::Core::EntityWorld().Read<Shared::Entities::GroundItemEntity>(groundItemId)) {
                _falls[groundItemId] = Fall {groundItem->position, static_cast<std::uint64_t>(MafiaNet::GetTime() + kFallTimeoutMs)};
            }
        }
        inventories.DispatchChanges();
    }

    void GroundItemService::OnPickupStarted(const Shared::RPC::GroundItemPickupStarted &pickup, const Framework::Networking::Sender &sender) {
        if (!pickup.IsSane()) {
            return;
        }

        auto *replication             = Framework::CoreModules::GetReplication();
        const MafiaNet::PeerGuid guid = sender.Guid();
        bool refused                  = true;
        if (replication != nullptr) {
            auto [entity, claimant] = KCDC::Core::EntityWorld().Read<Shared::Entities::GroundItemEntity, Shared::Entities::HumanEntity>(pickup.groundItemNetworkId, sender.Avatar());
            // A carryable prop is taken up in the arms, never into an inventory,
            // and one a carry already holds is nobody else's.
            refused = !entity || !claimant || claimant->GetVirtualWorld() != entity->GetVirtualWorld() || entity->carryable || _carryClaims.IsHeld(entity.Id(), MafiaNet::GetTime());
        }
        if (refused) {
            SendPickupResult(guid, pickup.groundItemNetworkId, pickup.pickupToken, Shared::RPC::GroundItemPickupDisposition::Lost);
            return;
        }

        const MafiaNet::Time now = MafiaNet::GetTime();
        auto [it, inserted]      = _reservations.try_emplace(pickup.groundItemNetworkId, Reservation {guid, pickup.pickupToken, static_cast<std::uint64_t>(now + kReservationTimeoutMs)});
        if (!inserted && it->second.expiresAt <= now) {
            it->second = Reservation {guid, pickup.pickupToken, static_cast<std::uint64_t>(now + kReservationTimeoutMs)};
        }

        const bool ownsReservation = it->second.claimant == guid && it->second.pickupToken == pickup.pickupToken;
        SendPickupResult(guid, pickup.groundItemNetworkId, pickup.pickupToken, ownsReservation ? Shared::RPC::GroundItemPickupDisposition::Reserved : Shared::RPC::GroundItemPickupDisposition::Lost);
    }

    void GroundItemService::OnPickupCompleted(const Shared::RPC::GroundItemPickupCompleted &pickup, const Framework::Networking::Sender &sender) {
        if (!pickup.IsSane()) {
            return;
        }

        const MafiaNet::PeerGuid guid = sender.Guid();
        auto reservation              = _reservations.find(pickup.groundItemNetworkId);
        if (reservation == _reservations.end() || reservation->second.claimant != guid || reservation->second.pickupToken != pickup.pickupToken) {
            SendPickupResult(guid, pickup.groundItemNetworkId, pickup.pickupToken, Shared::RPC::GroundItemPickupDisposition::Lost);
            return;
        }

        if (reservation->second.expiresAt <= MafiaNet::GetTime()) {
            _reservations.erase(reservation);
            SendPickupResult(guid, pickup.groundItemNetworkId, pickup.pickupToken, Shared::RPC::GroundItemPickupDisposition::Released);
            return;
        }

        // What the pickup is judged on, read under one handle and let go
        // before the inventory, the scripts and the despawn are reached.
        auto *replication            = Framework::CoreModules::GetReplication();
        const std::uint64_t entityId = pickup.groundItemNetworkId;
        std::uint64_t claimantId     = 0;
        std::string refusal          = "unavailable";
        Shared::RPC::InventoryItem stackItem;
        {
            Framework::Networking::Replication::ConstRef<Shared::Entities::GroundItemEntity> entity;
            Framework::Networking::Replication::ConstRef<Shared::Entities::HumanEntity> claimant;
            if (replication != nullptr) {
                std::tie(entity, claimant) = KCDC::Core::EntityWorld().Read<Shared::Entities::GroundItemEntity, Shared::Entities::HumanEntity>(entityId, sender.Avatar());
            }
            if (!entity) {
                claimant.Reset();
                _reservations.erase(reservation);
                SendPickupResult(guid, pickup.groundItemNetworkId, pickup.pickupToken, Shared::RPC::GroundItemPickupDisposition::Lost);
                return;
            }
            stackItem = entity->item;
            if (claimant) {
                claimantId = claimant.Id();
                refusal    = GroundStock::PickupRefusal(claimant->position, claimant->GetVirtualWorld(), claimant->soul.CanAct(), entity->restPosition, entity->GetVirtualWorld(), entity->resting && !_falls.contains(entityId));
            }
        }

        // The server gives the stack itself; what the claimant's game did
        // with its native copy is reconciled by the inventory sync.
        auto &inventories = Server::Get()->GetInventory();
        auto *inventory   = claimantId != 0 && inventories.IsReady(claimantId) ? inventories.Find(claimantId) : nullptr;
        _reservations.erase(reservation);
        if (!pickup.succeeded || inventory == nullptr || !refusal.empty()) {
            SendPickupResult(guid, pickup.groundItemNetworkId, pickup.pickupToken, Shared::RPC::GroundItemPickupDisposition::Released);
            return;
        }
        const auto granted = GroundStock::Pickup(*inventory, stackItem);
        if (!granted.ok) {
            SendPickupResult(guid, pickup.groundItemNetworkId, pickup.pickupToken, Shared::RPC::GroundItemPickupDisposition::Released);
            return;
        }
        SendPickupResult(guid, pickup.groundItemNetworkId, pickup.pickupToken, Shared::RPC::GroundItemPickupDisposition::Won);
        inventories.DispatchChanges();

        // Raised while the stack is still here, so a handler can read what was
        // taken and by whom. The despawn that follows raises groundItemDestroy
        // of its own, as every other way of removing one does.
        Scripting::Events::GroundItemPickedUp(entityId, claimantId);
        GroundItems::Destroy(entityId);
    }

    void GroundItemService::SendPickupResult(MafiaNet::PeerGuid guid, std::uint64_t groundItemNetworkId, std::uint64_t pickupToken, Shared::RPC::GroundItemPickupDisposition disposition) const {
        auto *net = Framework::CoreModules::GetNetworkPeer();
        if (net == nullptr) {
            return;
        }
        Shared::RPC::GroundItemPickupResult result;
        result.groundItemNetworkId = groundItemNetworkId;
        result.pickupToken         = pickupToken;
        result.disposition         = disposition;
        net->SendRPC(result, MafiaNet::ToGuid(guid));
    }

    void GroundItemService::Update() {
        const MafiaNet::Time now = MafiaNet::GetTime();
        std::vector<std::uint64_t> expired;
        for (const auto &[networkId, reservation] : _reservations) {
            if (reservation.expiresAt <= now) {
                SendPickupResult(reservation.claimant, networkId, reservation.pickupToken, Shared::RPC::GroundItemPickupDisposition::Released);
                expired.push_back(networkId);
            }
        }
        for (const std::uint64_t networkId : expired) {
            _reservations.erase(networkId);
        }

        // Falls end when the simulator reports the stack resting, or when it
        // takes too long; either way the server keeps the pose from then on.
        auto *replication = Framework::CoreModules::GetReplication();
        for (auto fall = _falls.begin(); fall != _falls.end();) {
            Framework::Networking::Replication::Ref<Shared::Entities::GroundItemEntity> groundItem;
            if (replication != nullptr) {
                groundItem = KCDC::Core::EntityWorld().Write<Shared::Entities::GroundItemEntity>(fall->first);
            }
            if (!groundItem) {
                fall = _falls.erase(fall);
                continue;
            }
            if (!groundItem->resting && fall->second.deadline > now) {
                ++fall;
                continue;
            }
            Settle(*groundItem, fall->second);
            fall = _falls.erase(fall);
        }

        // Taken up by a carry and seen into everybody's arms by now.
        for (const std::uint64_t networkId : _carryClaims.TakeDue(now)) {
            if (replication != nullptr) {
                GroundItems::Destroy(networkId);
            }
        }
    }

    const char *GroundItemService::CarryRefusal(Shared::Entities::GroundItemEntity &groundItem, Shared::Entities::HumanEntity &carrier) const {
        if (groundItem.item.amount != 1) {
            return "a stack is not carried in the arms";
        }
        // The game's pick-up reaches for the item, so it has to be within an
        // arm's length of where the server keeps the stack.
        if (!GroundStock::PickupRefusal(carrier.position, carrier.GetVirtualWorld(), true, groundItem.restPosition, groundItem.GetVirtualWorld(), groundItem.resting).empty()) {
            return "it is not resting within their reach";
        }
        if (_reservations.contains(groundItem.GetNetworkID()) || !_carryClaims.IsClaimable(groundItem.GetNetworkID(), carrier.GetNetworkID(), MafiaNet::GetTime())) {
            return "somebody else is taking it";
        }
        return nullptr;
    }

    bool GroundItemService::ClaimForCarry(std::uint64_t groundItemNetworkId, std::uint64_t carrierNetworkId) {
        return !_reservations.contains(groundItemNetworkId) && _carryClaims.Claim(groundItemNetworkId, carrierNetworkId, MafiaNet::GetTime());
    }

    bool GroundItemService::HoldsCarryClaim(std::uint64_t groundItemNetworkId, std::uint64_t carrierNetworkId) const {
        return _carryClaims.Holds(groundItemNetworkId, carrierNetworkId, MafiaNet::GetTime());
    }

    void GroundItemService::ReleaseCarryClaim(std::uint64_t groundItemNetworkId) {
        _carryClaims.Release(groundItemNetworkId);
    }

    void GroundItemService::RetireCarried(std::uint64_t groundItemNetworkId) {
        _carryClaims.Retire(groundItemNetworkId, MafiaNet::GetTime());
    }

    std::uint64_t GroundItemService::PutDownCarried(std::uint64_t sourceNetworkId, const Shared::RPC::ItemClassId &itemClass, const glm::vec3 *dropPosition, const glm::quat *dropRotation) {
        // A server-authored stack: its identity is ours to mint, and a stack
        // without one is no stack `CanPlace` lets down.
        Shared::RPC::InventoryItem item;
        item.inventoryItemId = NextServerItemId();
        item.itemClass       = itemClass;
        item.amount          = 1;
        if (!_counts.CanAdd(sourceNetworkId, 1)) {
            return 0;
        }
        glm::vec3 sourcePosition {};
        {
            const Framework::Networking::Replication::ConstRef<Shared::Entities::HumanEntity> source = KCDC::Core::EntityWorld().Read<Shared::Entities::HumanEntity>(sourceNetworkId);
            if (!source) {
                return 0;
            }
            sourcePosition = source->position;
        }
        const std::uint64_t groundItemId = GroundItems::Drop(item, sourceNetworkId, false, true);
        if (groundItemId == 0) {
            return 0;
        }
        _counts.Add(groundItemId, sourceNetworkId);
        const Framework::Networking::Replication::Ref<Shared::Entities::GroundItemEntity> groundItem = KCDC::Core::EntityWorld().Write<Shared::Entities::GroundItemEntity>(groundItemId);
        if (!groundItem) {
            return groundItemId;
        }
        // The item already lies where the carrier's hands let it go; the prop
        // starts there, within a fall of the carrier, so nobody's copy of it
        // is moved to the server's guess first.
        if (dropPosition != nullptr && dropRotation != nullptr && Shared::Game::IsWorldPosition(*dropPosition) && Shared::Game::IsUsableRotation(*dropRotation) && glm::distance(*dropPosition, sourcePosition) <= GroundStock::kMaximumFallDistance) {
            groundItem->position = *dropPosition;
            groundItem->rotation = glm::normalize(*dropRotation);
        }
        _falls[groundItemId] = Fall {groundItem->position, static_cast<std::uint64_t>(MafiaNet::GetTime() + kFallTimeoutMs)};
        return groundItemId;
    }

    void GroundItemService::Settle(Shared::Entities::GroundItemEntity &groundItem, const Fall &fall) const {
        const glm::vec3 reported = groundItem.resting ? groundItem.restPosition : groundItem.position;
        const glm::quat rotation = groundItem.resting ? groundItem.restRotation : groundItem.rotation;
        groundItem.restPosition  = GroundStock::SettledPosition(fall.origin, reported);
        groundItem.restRotation  = Shared::Game::IsUsableRotation(rotation) ? glm::normalize(rotation) : glm::identity<glm::quat>();
        groundItem.position      = groundItem.restPosition;
        groundItem.rotation      = groundItem.restRotation;
        groundItem.velocity      = glm::vec3(0.0F);
        groundItem.resting       = true;
        // The simulator is told the pose the server settled on before it
        // loses the stack; unowned, it replicates to every client and no
        // delegation pass hands it out again, as a resting stack has no
        // delegation policy.
        groundItem.ForceState();
        groundItem.SetOwner(MafiaNet::UNASSIGNED_PEER_GUID);
    }

    bool GroundItemService::CanPlaceFor(std::uint64_t source, Shared::RPC::InventoryItem item) const {
        GroundStock::ApplyClassDefaults(item);
        return _counts.CanAdd(source, 1) && GroundStock::CanPlace(item);
    }

    std::uint64_t GroundItemService::PlaceFor(std::uint64_t source, Shared::RPC::InventoryItem item, const glm::vec3 &position, const glm::quat &rotation, std::uint32_t virtualWorld, std::uint64_t recoveredItemWuid) {
        if (!CanPlaceFor(source, item)) {
            return 0;
        }
        const std::uint64_t groundItemId = GroundItems::Spawn(std::move(item), position, rotation, virtualWorld, false);
        if (groundItemId == 0) {
            return 0;
        }
        {
            const Framework::Networking::Replication::Ref<Shared::Entities::GroundItemEntity> groundItem = KCDC::Core::EntityWorld().Write<Shared::Entities::GroundItemEntity>(groundItemId);
            if (!groundItem) {
                return 0;
            }
            groundItem->sourcePlayerNetworkId = source;
            groundItem->recoveredItemWuid     = recoveredItemWuid;
        }
        _counts.Add(groundItemId, source);
        return groundItemId;
    }

    void GroundItemService::Forget(std::uint64_t groundItemNetworkId) {
        _counts.Remove(groundItemNetworkId);
        _falls.erase(groundItemNetworkId);
        _reservations.erase(groundItemNetworkId);
        _carryClaims.Forget(groundItemNetworkId);
    }

    void GroundItemService::OnPlayerDisconnect(MafiaNet::PeerGuid guid) {
        auto *replication = Framework::CoreModules::GetReplication();
        if (replication == nullptr) {
            return;
        }

        // A stack its simulator was still dropping is settled where it was
        // last reported, rather than waiting out its timeout.
        for (auto fall = _falls.begin(); fall != _falls.end();) {
            const Framework::Networking::Replication::Ref<Shared::Entities::GroundItemEntity> groundItem = KCDC::Core::EntityWorld().Write<Shared::Entities::GroundItemEntity>(fall->first);
            if (!groundItem || groundItem->ownerGUID != guid) {
                ++fall;
                continue;
            }
            Settle(*groundItem, fall->second);
            fall = _falls.erase(fall);
        }

        std::vector<std::uint64_t> claimed;
        for (const auto &[networkId, reservation] : _reservations) {
            if (reservation.claimant == guid) {
                claimed.push_back(networkId);
            }
        }
        for (const std::uint64_t networkId : claimed) {
            _reservations.erase(networkId);
        }
    }
} // namespace KCDC::Features::GroundItem
